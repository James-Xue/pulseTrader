// tst_packcontrol.cpp — dashboard and Team page switches for the XAU pack.
//
// Guards the rules the UI and the executor share:
//   1. sync_real and reverse are mutually exclusive (both place real orders);
//   2. a control file carrying both is normalized to reverse and rewritten,
//      matching the executor's migration of the old both-on state;
//   3. per-member overrides (schema 3) round-trip through the file and an
//      invalid value is dropped instead of arming a real order.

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

QString writeControlFileWithMembers(const QTemporaryDir &dir,
                                    const QJsonObject &members)
{
    const QString path = dir.filePath(QStringLiteral("control.json"));
    QJsonObject object;
    object[QStringLiteral("schema")] = QStringLiteral("gt.xau_pack.control/3");
    object[QStringLiteral("reverse")] = false;
    object[QStringLiteral("sync_real")] = true;
    object[QStringLiteral("members")] = members;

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
    void memberModesRoundTrip();
    void memberModesIgnoreInvalidValues();
    void staleInstanceDoesNotClobberTheOtherSurface();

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
             QStringLiteral("gt.xau_pack.control/3"));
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
             QStringLiteral("gt.xau_pack.control/3"));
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
             QStringLiteral("gt.xau_pack.control/3"));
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

void PackControlTest::memberModesRoundTrip()
{
    QVERIFY(!writeControlFile(*m_dir, false, true).isEmpty());
    pulse::client::PackControl pack;
    QVERIFY(pack.memberModes().isEmpty());

    pack.setMemberMode(QStringLiteral("xau_bouncy_1m"),
                       QStringLiteral("reverse"));
    pack.setMemberMode(QStringLiteral("xau_v10_5m_1m"),
                       QStringLiteral("off"));

    QCOMPARE(pack.memberModes()
                 .value(QStringLiteral("xau_bouncy_1m")).toString(),
             QStringLiteral("reverse"));
    const QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/3"));
    const QJsonObject members =
        stored.value(QStringLiteral("members")).toObject();
    QCOMPARE(members.value(QStringLiteral("xau_bouncy_1m")).toString(),
             QStringLiteral("reverse"));
    QCOMPARE(members.value(QStringLiteral("xau_v10_5m_1m")).toString(),
             QStringLiteral("off"));
    // Member writes never touch the global default.
    QVERIFY(stored.value(QStringLiteral("sync_real")).toBool());

    // The other surface's PackControl reads the same map from the file.
    pulse::client::PackControl second;
    QCOMPARE(second.memberModes()
                 .value(QStringLiteral("xau_bouncy_1m")).toString(),
             QStringLiteral("reverse"));
}

void PackControlTest::memberModesIgnoreInvalidValues()
{
    const QJsonObject members{
        { QStringLiteral("good"), QStringLiteral("sync") },
        { QStringLiteral("bad"), QStringLiteral("sideways") },
        { QString(), QStringLiteral("off") },
    };
    QVERIFY(!writeControlFileWithMembers(*m_dir, members).isEmpty());

    pulse::client::PackControl pack;

    QCOMPARE(pack.memberModes().size(), 1);
    QCOMPARE(pack.memberModes()
                 .value(QStringLiteral("good")).toString(),
             QStringLiteral("sync"));
}

void PackControlTest::staleInstanceDoesNotClobberTheOtherSurface()
{
    // Two UI surfaces (the Dashboard and the Team page/popup) each own a
    // PackControl. Their 2 s polls drift, so one may write while the other's
    // cache is stale. A whole-file overwrite from the stale cache used to
    // resurrect the global switch the first surface had just turned off.
    QVERIFY(!writeControlFile(*m_dir, false, true).isEmpty());
    pulse::client::PackControl dashboard;
    pulse::client::PackControl teamPage;
    QVERIFY(dashboard.syncReal());
    QVERIFY(teamPage.syncReal());

    dashboard.setSyncReal(false);

    // teamPage's cache still says sync_real=true; this member write must not
    // write that stale value back.
    teamPage.setMemberMode(QStringLiteral("xau_bouncy_1m"),
                           QStringLiteral("reverse"));

    const QJsonObject stored = readControlFile(m_path);
    QVERIFY(!stored.value(QStringLiteral("sync_real")).toBool());
    QCOMPARE(stored.value(QStringLiteral("members")).toObject()
                 .value(QStringLiteral("xau_bouncy_1m")).toString(),
             QStringLiteral("reverse"));
}

QTEST_GUILESS_MAIN(PackControlTest)

#include "tst_packcontrol.moc"
