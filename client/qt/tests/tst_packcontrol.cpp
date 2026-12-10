// tst_packcontrol.cpp — dashboard switches for the XAU pack executor.
//
// Guards the two rules the dashboard and the executor share:
//   1. sync_real and reverse are mutually exclusive (both place real orders);
//   2. a control file carrying both is normalized to reverse and rewritten,
//      matching the executor's migration of the old both-on state.

#include "pack/PackControl.hpp"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

namespace
{

QString writeControlFile(const QTemporaryDir &dir, bool reverse,
                         bool syncReal,
                         const QString &schema =
                             QStringLiteral("gt.xau_pack.control/1"))
{
    const QString path = dir.filePath(QStringLiteral("control.json"));
    QJsonObject object;
    object[QStringLiteral("schema")] = schema;
    object[QStringLiteral("reverse")] = reverse;
    object[QStringLiteral("sync_real")] = syncReal;

    QFile file(path);

    if (!file.open(QIODevice::WriteOnly))
    {
        return QString();
    }
    file.write(QJsonDocument(object).toJson());
    file.close();
    return path;
}

QJsonObject readControlFile(const QString &path)
{
    QFile file(path);

    if (!file.open(QIODevice::ReadOnly))
    {
        return QJsonObject();
    }
    return QJsonDocument::fromJson(file.readAll()).object();
}

} // namespace

class PackControlTest : public QObject
{
    Q_OBJECT

  private slots:
    void init();
    void cleanup();

    void enablingReverseClearsSyncReal();
    void enablingSyncRealClearsReverse();
    void loadNormalizesBothOnToReverse();
    void loadClearsLegacyReverseOnly();
    void loadNormalizesCurrentSchemaBothOn();

  private:
    QTemporaryDir *m_dir{ nullptr };
    QString m_path;
    QByteArray m_previousOverride;
    bool m_hadOverride{ false };
};

void PackControlTest::init()
{
    m_dir = new QTemporaryDir();
    QVERIFY(m_dir->isValid());
    m_path = m_dir->filePath(QStringLiteral("control.json"));
    m_hadOverride = qEnvironmentVariableIsSet("PULSE_XAU_PACK_CONTROL");
    m_previousOverride = qgetenv("PULSE_XAU_PACK_CONTROL");
    qputenv("PULSE_XAU_PACK_CONTROL", m_path.toUtf8());
}

void PackControlTest::cleanup()
{
    if (m_hadOverride)
    {
        qputenv("PULSE_XAU_PACK_CONTROL", m_previousOverride);
    }
    else
    {
        qunsetenv("PULSE_XAU_PACK_CONTROL");
    }
    delete m_dir;
    m_dir = nullptr;
}

void PackControlTest::enablingReverseClearsSyncReal()
{
    QVERIFY(!writeControlFile(*m_dir, false, false).isEmpty());
    pulse::client::PackControl pack;

    pack.setSyncReal(true);
    QVERIFY(pack.syncReal());
    QVERIFY(!pack.reverse());

    pack.setReverse(true);
    QVERIFY(pack.reverse());
    QVERIFY(!pack.syncReal());

    const QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/2"));
    QVERIFY(stored.value(QStringLiteral("reverse")).toBool());
    QVERIFY(!stored.value(QStringLiteral("sync_real")).toBool());
}

void PackControlTest::enablingSyncRealClearsReverse()
{
    QVERIFY(!writeControlFile(*m_dir, false, false).isEmpty());
    pulse::client::PackControl pack;

    pack.setReverse(true);
    QVERIFY(pack.reverse());

    pack.setSyncReal(true);
    QVERIFY(pack.syncReal());
    QVERIFY(!pack.reverse());

    const QJsonObject stored = readControlFile(m_path);
    QVERIFY(stored.value(QStringLiteral("sync_real")).toBool());
    QVERIFY(!stored.value(QStringLiteral("reverse")).toBool());
}

void PackControlTest::loadNormalizesBothOnToReverse()
{
    // The pre-split both-on file: the executor keeps reverse (the
    // orientation the old real mirror had), and so must the dashboard.
    QVERIFY(!writeControlFile(*m_dir, true, true).isEmpty());
    pulse::client::PackControl pack;

    QVERIFY(pack.reverse());
    QVERIFY(!pack.syncReal());

    const QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/2"));
    QVERIFY(stored.value(QStringLiteral("reverse")).toBool());
    QVERIFY(!stored.value(QStringLiteral("sync_real")).toBool());
}

void PackControlTest::loadClearsLegacyReverseOnly()
{
    // Version 1 reverse=true was a simulated-only reversal that placed no
    // real orders. Carrying it into version 2 would silently arm real
    // trading, so the migration clears both switches.
    QVERIFY(!writeControlFile(*m_dir, true, false).isEmpty());
    pulse::client::PackControl pack;

    QVERIFY(!pack.reverse());
    QVERIFY(!pack.syncReal());

    const QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/2"));
    QVERIFY(!stored.value(QStringLiteral("reverse")).toBool());
    QVERIFY(!stored.value(QStringLiteral("sync_real")).toBool());
}

void PackControlTest::loadNormalizesCurrentSchemaBothOn()
{
    QVERIFY(!writeControlFile(*m_dir, true, true,
                              QStringLiteral("gt.xau_pack.control/2"))
                 .isEmpty());
    pulse::client::PackControl pack;

    QVERIFY(pack.reverse());
    QVERIFY(!pack.syncReal());
}

QTEST_GUILESS_MAIN(PackControlTest)

#include "tst_packcontrol.moc"
