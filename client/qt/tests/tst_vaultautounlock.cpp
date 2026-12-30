#include <QtTest>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QList>
#include <QStandardPaths>
#include <QStringList>
#include <QUuid>

#include "account/AccountService.hpp"

using pulse::client::AccountService;

namespace
{

QFileDevice::Permissions ownerReadWrite()
{
    return QFileDevice::ReadOwner | QFileDevice::WriteOwner;
}

bool writePasswordFile(const QString& path, const QByteArray& content,
                       QFileDevice::Permissions permissions = ownerReadWrite())
{
    QFile file(path);

    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        return false;
    }

    if (!file.setPermissions(permissions))
    {
        return false;
    }

    const bool written = (file.write(content) == content.size());
    file.close();
    return written;
}

void resetVaultDirectory(const QString& directory)
{
    QDir(directory).removeRecursively();
    QDir().mkpath(directory);
    QFile::setPermissions(directory,
                          QFile::ReadOwner | QFile::WriteOwner
                              | QFile::ExeOwner);
}

QString passwordFilePathIn(const QString& directory)
{
    return directory + QStringLiteral("/vault.pass");
}

QString vaultFilePathIn(const QString& directory)
{
    return directory + QStringLiteral("/vault.bin");
}

/// Runtime-generated password: no credential literal is stored in the
/// repository and every run uses a fresh value.
QString randomPassword()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

/// Create a vault under the test-mode directory with a saved profile.
/// Returns false on the first failure so callers can report with QVERIFY2.
bool createVault(const QString& directory, const QString& password,
                 const QString& username)
{
    AccountService creator;

    if (creator.hasAccount())
    {
        return false;
    }

    creator.createAccount(username, password, password);

    if (!creator.unlocked())
    {
        return false;
    }

    if (!creator.saveProfile(QStringLiteral("mainnet"), QStringLiteral("cfd"),
                             QStringLiteral("key"), QStringLiteral("secret"),
                             QString(), QStringLiteral("XAUUSD")))
    {
        return false;
    }

    return QFileInfo::exists(vaultFilePathIn(directory));
}

/// A fresh service must stay locked without an operator-facing error when the
/// password file cannot auto-unlock.
bool autoUnlockStaysLocked()
{
    AccountService service;
    return service.hasAccount() && !service.unlocked()
        && service.lastError().isEmpty();
}

/// Installs a Qt message handler for its lifetime and collects every formatted
/// message. The previous handler is restored in the destructor so QTest output
/// keeps working even when an assertion returns early.
class MessageCapture
{
public:
    MessageCapture()
    {
        s_messages = &m_messages;
        m_previous = qInstallMessageHandler(&MessageCapture::handler);
    }

    ~MessageCapture()
    {
        qInstallMessageHandler(m_previous);
        s_messages = nullptr;
    }

    MessageCapture(const MessageCapture&) = delete;
    MessageCapture& operator=(const MessageCapture&) = delete;

    [[nodiscard]] const QStringList& messages() const { return m_messages; }

private:
    static void handler(QtMsgType type, const QMessageLogContext& context,
                        const QString& message)
    {
        Q_UNUSED(type)
        Q_UNUSED(context)
        if (s_messages)
        {
            s_messages->append(message);
        }
    }

    static QStringList* s_messages;

    QStringList m_messages;
    QtMessageHandler m_previous = nullptr;
};

QStringList* MessageCapture::s_messages = nullptr;

} // namespace

/// Vault auto-unlock regression (requirements #13, #35).
///
/// Exercises the real AccountService and SecretStore against a vault created
/// under the QStandardPaths test-mode directory. Passwords are generated at
/// runtime with QUuid, so no credential literal lives in the repository and the
/// operator's real ~/.config/pulseTrader vault is never touched. Covers the
/// owner-only guard (permissions, symlink, non-regular file), malformed and
/// missing files, first-line-only semantics, the constructor-only one-shot
/// behavior, manual login fallback, and log redaction.
class TestVaultAutoUnlock : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();
    void autoUnlockSucceedsWithRuntimePassword();
    void autoUnlockRejectsUnsafePermissions();
    void autoUnlockRejectsSymlink();
    void autoUnlockFallsBackWhenFileMissing();
    void autoUnlockRejectsMalformedFiles();
    void autoUnlockLogsNeverContainPassword();

private:
    QString m_vaultDirectory;
};

void TestVaultAutoUnlock::initTestCase()
{
    // Keep the test vault away from the operator's real ~/.config/pulseTrader.
    QStandardPaths::setTestModeEnabled(true);
    QCoreApplication::setOrganizationName(QStringLiteral("pulseTrader-tests"));
    QCoreApplication::setApplicationName(QStringLiteral("vaultautounlock"));

    // Never inherit an operator override that could point at a real password
    // file outside the test-mode directory.
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");

    m_vaultDirectory =
        QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    QVERIFY2(!m_vaultDirectory.isEmpty(), "no writable test config directory");
    QVERIFY2(!m_vaultDirectory.contains(QStringLiteral("/pulseTrader/")),
             "test vault path must not resolve to the operator config directory");
    resetVaultDirectory(m_vaultDirectory);
}

void TestVaultAutoUnlock::init()
{
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");
    resetVaultDirectory(m_vaultDirectory);
}

void TestVaultAutoUnlock::cleanup()
{
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");
    QDir(m_vaultDirectory).removeRecursively();
}

void TestVaultAutoUnlock::autoUnlockSucceedsWithRuntimePassword()
{
    const QString password = randomPassword();
    QVERIFY2(createVault(m_vaultDirectory, password, QStringLiteral("tester")),
             "failed to create test vault");

    // Owner-only password file, CRLF-terminated: only the terminator is
    // stripped, so the runtime password unlocks the vault.
    QVERIFY(writePasswordFile(passwordFilePathIn(m_vaultDirectory),
                              password.toUtf8() + "\r\n"));

    AccountService service;
    QVERIFY(service.hasAccount());
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    QCOMPARE(service.username(), QStringLiteral("tester"));
    QCOMPARE(service.profileMarket(), QStringLiteral("cfd"));
    QCOMPARE(service.profileSymbols(), QStringLiteral("XAUUSD"));

    // Constructor-only auto-unlock: signOut() stays locked even though the
    // password file is still on disk.
    service.signOut();
    QVERIFY(!service.unlocked());
    QVERIFY(service.username().isEmpty());
    QCoreApplication::processEvents();
    QVERIFY(!service.unlocked());
}

void TestVaultAutoUnlock::autoUnlockRejectsUnsafePermissions()
{
    const QString password = randomPassword();
    QVERIFY2(createVault(m_vaultDirectory, password, QStringLiteral("tester")),
             "failed to create test vault");

    const QString path = passwordFilePathIn(m_vaultDirectory);
    const QList<QFileDevice::Permissions> variants = {
        ownerReadWrite() | QFileDevice::ReadGroup,
        ownerReadWrite() | QFileDevice::ReadOther,
        ownerReadWrite() | QFileDevice::WriteGroup,
        ownerReadWrite() | QFileDevice::ExeOther,
    };

    for (const QFileDevice::Permissions permissions : variants)
    {
        QVERIFY(writePasswordFile(path, password.toUtf8() + "\n",
                                  permissions));
        QVERIFY2(autoUnlockStaysLocked(),
                 "auto-unlock must refuse a non-owner-only password file");
    }

    // Manual login stays fully functional with the correct password even while
    // an unsafe password file is present on disk.
    AccountService service;
    QVERIFY(service.hasAccount());
    QVERIFY(!service.unlocked());
    service.unlock(QStringLiteral("tester"), password);
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
}

void TestVaultAutoUnlock::autoUnlockRejectsSymlink()
{
    const QString password = randomPassword();
    QVERIFY2(createVault(m_vaultDirectory, password, QStringLiteral("tester")),
             "failed to create test vault");

    // A 0600 target holding the correct password must not be followed through
    // a symlinked vault.pass.
    const QString target = m_vaultDirectory + QStringLiteral("/real.pass");
    QVERIFY(writePasswordFile(target, password.toUtf8() + "\n"));
    const QString link = passwordFilePathIn(m_vaultDirectory);
    QVERIFY(QFile::link(target, link));
    QVERIFY(QFileInfo(link).isSymLink());

    QVERIFY2(autoUnlockStaysLocked(),
             "auto-unlock must refuse a symlinked password file");

    AccountService service;
    QVERIFY(service.hasAccount());
    QVERIFY(!service.unlocked());
    service.unlock(QStringLiteral("tester"), password);
    QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
}

void TestVaultAutoUnlock::autoUnlockFallsBackWhenFileMissing()
{
    const QString password = randomPassword();
    QVERIFY2(createVault(m_vaultDirectory, password, QStringLiteral("tester")),
             "failed to create test vault");
    QVERIFY(!QFileInfo::exists(passwordFilePathIn(m_vaultDirectory)));

    // 1. Default path: no password file means the vault stays locked and
    //    manual login works.
    {
        AccountService service;
        QVERIFY(service.hasAccount());
        QVERIFY(!service.unlocked());
        QVERIFY(service.lastError().isEmpty());
        service.unlock(QStringLiteral("tester"), password);
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    }

    // 2. An override pointing at a missing file behaves the same way.
    const QString missingOverride =
        m_vaultDirectory + QStringLiteral("/override-missing.pass");
    QVERIFY(qputenv("PULSE_VAULT_PASSWORD_FILE",
                    missingOverride.toLocal8Bit()));
    {
        AccountService service;
        QVERIFY(service.hasAccount());
        QVERIFY(!service.unlocked());
        QVERIFY(service.lastError().isEmpty());
        service.unlock(QStringLiteral("tester"), password);
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    }
    qunsetenv("PULSE_VAULT_PASSWORD_FILE");
}

void TestVaultAutoUnlock::autoUnlockRejectsMalformedFiles()
{
    const QString password = randomPassword();
    QVERIFY2(createVault(m_vaultDirectory, password, QStringLiteral("tester")),
             "failed to create test vault");
    const QString path = passwordFilePathIn(m_vaultDirectory);

    // 1. Empty file and terminator-only files are skipped.
    QVERIFY(writePasswordFile(path, QByteArray()));
    QVERIFY2(autoUnlockStaysLocked(), "empty password file must not unlock");
    QVERIFY(writePasswordFile(path, QByteArrayLiteral("\r\n")));
    QVERIFY2(autoUnlockStaysLocked(),
             "newline-only password file must not unlock");

    // 2. A wrong password fails the GCM tag check and leaves the vault locked.
    const QString wrongPassword = randomPassword();
    QVERIFY(writePasswordFile(path, wrongPassword.toUtf8() + "\n"));
    QVERIFY2(autoUnlockStaysLocked(), "wrong password must not unlock");

    // 3. A first line beyond the 4096-byte bound is rejected unread.
    QByteArray overlong(4097, 'x');
    overlong.append('\n');
    QVERIFY(writePasswordFile(path, overlong));
    QVERIFY2(autoUnlockStaysLocked(),
             "overlong password file must not unlock");

    // 4. A directory at the password-file path is not a regular file.
    QVERIFY(QFile::remove(path));
    QVERIFY(QDir().mkpath(path));
    QVERIFY(QFileInfo(path).isDir());
    QVERIFY2(autoUnlockStaysLocked(),
             "directory at password-file path must not unlock");
    QVERIFY(QDir(path).removeRecursively());

    // 5. Only the first line is read: trailing lines are ignored.
    QVERIFY(writePasswordFile(
        path, password.toUtf8() + "\nignored-second-line\n"));
    {
        AccountService service;
        QVERIFY(service.hasAccount());
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
        QCOMPARE(service.username(), QStringLiteral("tester"));
    }
}

void TestVaultAutoUnlock::autoUnlockLogsNeverContainPassword()
{
    const QString password = randomPassword();
    const QString wrongPassword = randomPassword();
    QVERIFY2(createVault(m_vaultDirectory, password, QStringLiteral("tester")),
             "failed to create test vault");
    const QString path = passwordFilePathIn(m_vaultDirectory);

    MessageCapture capture;

    // 1. Missing file logs a skip; nothing secret exists yet.
    {
        AccountService service;
        QVERIFY(service.hasAccount());
        QVERIFY(!service.unlocked());
    }

    // 2. Wrong password in an owner-only file: the warning must not echo the
    //    file content.
    QVERIFY(writePasswordFile(path, wrongPassword.toUtf8() + "\n"));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
    }

    // 3. Unsafe permissions with the real password: the warning must not leak
    //    the password.
    QVERIFY(writePasswordFile(path, password.toUtf8() + "\n",
                              ownerReadWrite() | QFileDevice::ReadGroup));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
    }

    // 4. Overlong first line containing the real password: warning only.
    QByteArray overlong(5000, 'x');
    overlong.append(password.toUtf8());
    overlong.append('\n');
    QVERIFY(writePasswordFile(path, overlong));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
    }

    // 5. Symlink to the real password: still no leak.
    QVERIFY(QFile::remove(path));
    const QString target = m_vaultDirectory + QStringLiteral("/real.pass");
    QVERIFY(writePasswordFile(target, password.toUtf8() + "\n"));
    QVERIFY(QFile::link(target, path));
    {
        AccountService service;
        QVERIFY(!service.unlocked());
    }
    QVERIFY(QFile::remove(path));

    // 6. A wrong manual unlock sets lastError without logging the attempt.
    {
        AccountService service;
        service.unlock(QStringLiteral("tester"), wrongPassword);
        QVERIFY(!service.unlocked());
        QVERIFY(!service.lastError().isEmpty());
    }

    // 7. A successful auto-unlock must also be quiet about the password.
    QVERIFY(writePasswordFile(path, password.toUtf8() + "\n"));
    {
        AccountService service;
        QVERIFY2(service.unlocked(), qPrintable(service.lastError()));
    }

    const QStringList messages = capture.messages();
    QVERIFY2(!messages.isEmpty(),
             "expected auto-unlock diagnostics to be captured");
    for (const QString& message : messages)
    {
        QVERIFY2(!message.contains(password),
                 "auto-unlock log leaked the vault password");
        QVERIFY2(!message.contains(wrongPassword),
                 "auto-unlock log leaked an attempted password");
        QVERIFY2(!message.contains(password.left(8)),
                 "auto-unlock log leaked a password prefix");
    }
}

QTEST_GUILESS_MAIN(TestVaultAutoUnlock)
#include "tst_vaultautounlock.moc"
