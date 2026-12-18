// tst_packcontrol.cpp — dashboard and Team page switches for the XAU pack.
//
// Guards the rules the UI and the executor share:
//   1. sync_real and reverse are mutually exclusive (both place real orders);
//   2. a control file carrying both is normalized to reverse and rewritten,
//      matching the executor's migration of the old both-on state;
//   3. per-member directions (schema 3) round-trip through the file and an
//      invalid value is dropped instead of arming a real order;
//   4. per-member master switches (schema 4+) default to enabled when absent,
//      round-trip through the file, and a disabled member keeps its direction;
//   5. every write is schema 5 and preserves both member maps + accounts.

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

/// Write a control file carrying both per-member maps. The schema defaults to
/// version 4; pass an older one to exercise the migration on read.
QString writeControlFileFull(const QTemporaryDir &dir, bool reverse,
                             bool syncReal, const QJsonObject &members,
                             const QJsonObject &membersEnabled,
                             const QString &schema =
                                 QStringLiteral("gt.xau_pack.control/5"))
{
    const QString path = dir.filePath(QStringLiteral("control.json"));
    QJsonObject object;
    object[QStringLiteral("schema")] = schema;
    object[QStringLiteral("reverse")] = reverse;
    object[QStringLiteral("sync_real")] = syncReal;
    object[QStringLiteral("members")] = members;
    object[QStringLiteral("members_enabled")] = membersEnabled;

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
    void schema4ParsesMasterSwitches();
    void schema4DefaultEnabledWhenAbsent();
    void schema4IgnoresInvalidMasterSwitches();
    void masterSwitchTogglePersistsAndPreservesDirection();
    void masterSwitchReadModifyWriteAcrossInstances();
    void schema3MigratesToSchema4();
    void schema3WithMasterMapPreservesIt();
    void schema4MasterSwitchRoundTrip();
    void accountsDefaultsAndMigration();
    void accountsRoundTripAndPreserve();
    void accountsIgnoreInvalidEntries();
    void mirrorArmedAccountsAndGlobals();
    void mirrorArmedHonoursExplicitMembers();
    void disarmMirrorTurnsEverythingOff();
    void disarmMirrorCreatesExplicitLiveOff();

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
             QStringLiteral("gt.xau_pack.control/5"));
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
             QStringLiteral("gt.xau_pack.control/5"));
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
             QStringLiteral("gt.xau_pack.control/5"));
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
             QStringLiteral("gt.xau_pack.control/5"));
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

void PackControlTest::schema4ParsesMasterSwitches()
{
    // Version 4 carries both maps: a disabled member keeps its direction entry
    // so re-enabling restores it without the operator choosing again.
    const QJsonObject members{
        { QStringLiteral("m_sync"), QStringLiteral("sync") },
        { QStringLiteral("m_reverse"), QStringLiteral("reverse") },
    };
    const QJsonObject enabled{
        { QStringLiteral("m_sync"), false },
        { QStringLiteral("m_reverse"), true },
    };
    QVERIFY(!writeControlFileFull(*m_dir, false, true, members, enabled)
                 .isEmpty());

    pulse::client::PackControl pack;

    QCOMPARE(pack.membersEnabled().size(), 2);
    QVERIFY(!pack.memberEnabled(QStringLiteral("m_sync")));
    QVERIFY(pack.memberEnabled(QStringLiteral("m_reverse")));
    QCOMPARE(pack.memberModes().value(QStringLiteral("m_sync")).toString(),
             QStringLiteral("sync"));
    QCOMPARE(pack.memberModes()
                 .value(QStringLiteral("m_reverse")).toString(),
             QStringLiteral("reverse"));

    // Reading a current-schema file must not rewrite it.
    QCOMPARE(readControlFile(m_path).value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/5"));
}

void PackControlTest::schema4DefaultEnabledWhenAbsent()
{
    // No members_enabled key at all: every member inherits the default (on),
    // which keeps an untouched schema 4 file behaving like schema 3.
    QVERIFY(!writeControlFile(*m_dir, false, false,
                              QStringLiteral("gt.xau_pack.control/5"))
                 .isEmpty());
    pulse::client::PackControl pack;

    QVERIFY(pack.membersEnabled().isEmpty());
    QVERIFY(pack.memberEnabled(QStringLiteral("any_member")));

    // A map that names one member leaves every other name enabled.
    QVERIFY(!writeControlFileFull(
                 *m_dir, false, false, QJsonObject{},
                 QJsonObject{ { QStringLiteral("off_member"), false } })
                 .isEmpty());
    pulse::client::PackControl partial;
    QVERIFY(!partial.memberEnabled(QStringLiteral("off_member")));
    QVERIFY(partial.memberEnabled(QStringLiteral("other_member")));
}

void PackControlTest::schema4IgnoresInvalidMasterSwitches()
{
    // Non-boolean values and an empty name are dropped on read so the member
    // inherits the default instead of a state the executor cannot interpret.
    const QJsonObject enabled{
        { QStringLiteral("good"), false },
        { QStringLiteral("bad"), QStringLiteral("no") },
        { QString(), true },
    };
    QVERIFY(!writeControlFileFull(*m_dir, false, false, QJsonObject{}, enabled)
                 .isEmpty());

    pulse::client::PackControl pack;

    QCOMPARE(pack.membersEnabled().size(), 1);
    QVERIFY(!pack.memberEnabled(QStringLiteral("good")));
    QVERIFY(pack.memberEnabled(QStringLiteral("bad")));

    // A subsequent write rewrites the sanitised map, so the invalid entries do
    // not survive in the file either.
    pack.setMemberEnabled(QStringLiteral("other"), false);
    const QJsonObject storedEnabled =
        readControlFile(m_path)
            .value(QStringLiteral("members_enabled"))
            .toObject();
    QVERIFY(storedEnabled.contains(QStringLiteral("other")));
    QVERIFY(storedEnabled.contains(QStringLiteral("good")));
    QVERIFY(!storedEnabled.contains(QStringLiteral("bad")));
    QVERIFY(!storedEnabled.contains(QString()));
}

void PackControlTest::masterSwitchTogglePersistsAndPreservesDirection()
{
    const QJsonObject members{
        { QStringLiteral("m1"), QStringLiteral("reverse") },
        { QStringLiteral("m2"), QStringLiteral("off") },
    };
    const QJsonObject enabled{
        { QStringLiteral("m2"), false },
    };
    QVERIFY(!writeControlFileFull(*m_dir, false, true, members, enabled)
                 .isEmpty());

    pulse::client::PackControl pack;
    QVERIFY(pack.memberEnabled(QStringLiteral("m1")));
    QVERIFY(!pack.memberEnabled(QStringLiteral("m2")));

    // Disabling writes immediately and touches neither the globals nor either
    // member's direction entry: the stored direction is the re-enable state.
    pack.setMemberEnabled(QStringLiteral("m1"), false);
    QVERIFY(!pack.memberEnabled(QStringLiteral("m1")));

    QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/5"));
    QVERIFY(!stored.value(QStringLiteral("members_enabled"))
                 .toObject().value(QStringLiteral("m1")).toBool());
    QVERIFY(!stored.value(QStringLiteral("members_enabled"))
                 .toObject().value(QStringLiteral("m2")).toBool());
    QCOMPARE(stored.value(QStringLiteral("members"))
                 .toObject().value(QStringLiteral("m1")).toString(),
             QStringLiteral("reverse"));
    QCOMPARE(stored.value(QStringLiteral("members"))
                 .toObject().value(QStringLiteral("m2")).toString(),
             QStringLiteral("off"));
    QVERIFY(stored.value(QStringLiteral("sync_real")).toBool());
    QVERIFY(!stored.value(QStringLiteral("reverse")).toBool());

    // Re-enabling flips only the master switch.
    pack.setMemberEnabled(QStringLiteral("m1"), true);
    QVERIFY(pack.memberEnabled(QStringLiteral("m1")));
    stored = readControlFile(m_path);
    QVERIFY(stored.value(QStringLiteral("members_enabled"))
                .toObject().value(QStringLiteral("m1")).toBool());
    QCOMPARE(stored.value(QStringLiteral("members"))
                 .toObject().value(QStringLiteral("m1")).toString(),
             QStringLiteral("reverse"));
}

void PackControlTest::masterSwitchReadModifyWriteAcrossInstances()
{
    // Same drift as staleInstanceDoesNotClobberTheOtherSurface, now for the
    // master-switch map: the second surface's stale empty cache must not drop
    // the first surface's entry, nor either direction entry.
    const QJsonObject members{
        { QStringLiteral("m1"), QStringLiteral("sync") },
        { QStringLiteral("m2"), QStringLiteral("reverse") },
    };
    QVERIFY(!writeControlFileFull(*m_dir, true, false, members, QJsonObject{})
                 .isEmpty());

    pulse::client::PackControl first;
    pulse::client::PackControl second;

    first.setMemberEnabled(QStringLiteral("m1"), false);
    second.setMemberEnabled(QStringLiteral("m2"), false);

    const QJsonObject storedEnabled =
        readControlFile(m_path)
            .value(QStringLiteral("members_enabled"))
            .toObject();
    QVERIFY(!storedEnabled.value(QStringLiteral("m1")).toBool());
    QVERIFY(!storedEnabled.value(QStringLiteral("m2")).toBool());

    const QJsonObject storedMembers =
        readControlFile(m_path).value(QStringLiteral("members")).toObject();
    QCOMPARE(storedMembers.value(QStringLiteral("m1")).toString(),
             QStringLiteral("sync"));
    QCOMPARE(storedMembers.value(QStringLiteral("m2")).toString(),
             QStringLiteral("reverse"));
}

void PackControlTest::schema3MigratesToSchema4()
{
    // Version 3 has directions but no master switches. Reading it must upgrade
    // the file to version 4 with an empty (all enabled) map and keep the
    // directions intact.
    const QJsonObject members{
        { QStringLiteral("m_old"), QStringLiteral("sync") },
        { QStringLiteral("m_off"), QStringLiteral("off") },
    };
    QVERIFY(!writeControlFileWithMembers(*m_dir, members).isEmpty());

    pulse::client::PackControl pack;

    QVERIFY(pack.memberEnabled(QStringLiteral("m_old")));
    QVERIFY(pack.memberEnabled(QStringLiteral("m_off")));
    QCOMPARE(pack.memberModes().value(QStringLiteral("m_old")).toString(),
             QStringLiteral("sync"));

    const QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/5"));
    QCOMPARE(stored.value(QStringLiteral("members"))
                 .toObject().value(QStringLiteral("m_old")).toString(),
             QStringLiteral("sync"));
    QCOMPARE(stored.value(QStringLiteral("members"))
                 .toObject().value(QStringLiteral("m_off")).toString(),
             QStringLiteral("off"));
    QVERIFY(stored.contains(QStringLiteral("members_enabled")));
    QCOMPARE(stored.value(QStringLiteral("members_enabled"))
                 .toObject().size(), 0);
}

void PackControlTest::schema3WithMasterMapPreservesIt()
{
    // Older writers (or a partially upgraded tree) may leave a /3 file that
    // already carries members_enabled. The migration rewrite must read the map
    // for any current schema, not only for /4, or the rewrite silently drops
    // the operator's master switches.
    const QJsonObject members{
        { QStringLiteral("m_old"), QStringLiteral("sync") },
    };
    const QJsonObject enabled{
        { QStringLiteral("m_old"), false },
        { QStringLiteral("m_new"), true },
    };
    QVERIFY(!writeControlFileFull(*m_dir, false, true, members, enabled,
                                  QStringLiteral("gt.xau_pack.control/3"))
                 .isEmpty());

    pulse::client::PackControl pack;

    QVERIFY(!pack.memberEnabled(QStringLiteral("m_old")));
    QVERIFY(pack.memberEnabled(QStringLiteral("m_new")));
    QCOMPARE(pack.memberModes().value(QStringLiteral("m_old")).toString(),
             QStringLiteral("sync"));

    const QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/5"));
    QVERIFY(!stored.value(QStringLiteral("members_enabled"))
                 .toObject().value(QStringLiteral("m_old")).toBool());
    QVERIFY(stored.value(QStringLiteral("members_enabled"))
                .toObject().value(QStringLiteral("m_new")).toBool());
}

void PackControlTest::schema4MasterSwitchRoundTrip()
{
    QVERIFY(!writeControlFile(*m_dir, false, false,
                              QStringLiteral("gt.xau_pack.control/5"))
                 .isEmpty());
    pulse::client::PackControl writer;

    writer.setMemberEnabled(QStringLiteral("xau_upgraded_1m"), false);
    writer.setMemberMode(QStringLiteral("xau_upgraded_1m"),
                         QStringLiteral("reverse"));

    // A second surface reads both maps back from the file.
    pulse::client::PackControl reader;
    QVERIFY(!reader.memberEnabled(QStringLiteral("xau_upgraded_1m")));
    QCOMPARE(reader.memberModes()
                 .value(QStringLiteral("xau_upgraded_1m")).toString(),
             QStringLiteral("reverse"));

    // A direction change preserves the master switch (read-modify-write).
    writer.setMemberMode(QStringLiteral("xau_upgraded_1m"),
                         QStringLiteral("sync"));
    QVERIFY(!readControlFile(m_path)
                 .value(QStringLiteral("members_enabled"))
                 .toObject().value(QStringLiteral("xau_upgraded_1m")).toBool());
    QCOMPARE(readControlFile(m_path)
                 .value(QStringLiteral("members"))
                 .toObject().value(QStringLiteral("xau_upgraded_1m")).toString(),
             QStringLiteral("sync"));
}

void PackControlTest::accountsDefaultsAndMigration()
{
    // A legacy schema-4 file has no accounts map: the primary "live" account
    // keeps following (pre-multi-account behaviour), followers stay off, and
    // the read migrates the file to schema 5 with an empty accounts map.
    QVERIFY(!writeControlFile(*m_dir, false, true,
                              QStringLiteral("gt.xau_pack.control/4"))
                 .isEmpty());

    pulse::client::PackControl pack;

    QVERIFY(pack.accounts().isEmpty());
    QVERIFY(pack.accountEnabled(QStringLiteral("live")));
    QVERIFY(!pack.accountEnabled(QStringLiteral("acct-unknown")));
    QCOMPARE(1.0, pack.accountLotMultiplier(QStringLiteral("live")));

    const QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/5"));
    QVERIFY(stored.value(QStringLiteral("accounts")).toObject().isEmpty());

    // Creating the primary entry by editing only its multiplier must not turn
    // its legacy default (enabled) into disabled.
    pack.setAccountLotMultiplier(QStringLiteral("live"), 2.0);
    QVERIFY(pack.accountEnabled(QStringLiteral("live")));
    QCOMPARE(2.0, pack.accountLotMultiplier(QStringLiteral("live")));

    // A follower created only through its multiplier starts disabled.
    pack.setAccountLotMultiplier(QStringLiteral("acct-new"), 1.5);
    QVERIFY(!pack.accountEnabled(QStringLiteral("acct-new")));
}

void PackControlTest::accountsRoundTripAndPreserve()
{
    QJsonObject accounts;
    accounts.insert(QStringLiteral("live"),
                    QJsonObject{ { QStringLiteral("enabled"), true },
                                 { QStringLiteral("lot_multiplier"), 1.5 } });
    accounts.insert(QStringLiteral("acct-1"),
                    QJsonObject{ { QStringLiteral("enabled"), false },
                                 { QStringLiteral("lot_multiplier"), 2.0 } });
    QJsonObject object;
    object[QStringLiteral("schema")] = QStringLiteral("gt.xau_pack.control/5");
    object[QStringLiteral("reverse")] = false;
    object[QStringLiteral("sync_real")] = true;
    object[QStringLiteral("members")] = QJsonObject();
    object[QStringLiteral("members_enabled")] = QJsonObject();
    object[QStringLiteral("accounts")] = accounts;
    {
        QFile file(m_path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(object).toJson());
    }

    pulse::client::PackControl pack;
    QVERIFY(pack.accountEnabled(QStringLiteral("live")));
    QVERIFY(!pack.accountEnabled(QStringLiteral("acct-1")));
    QCOMPARE(1.5, pack.accountLotMultiplier(QStringLiteral("live")));
    QCOMPARE(2.0, pack.accountLotMultiplier(QStringLiteral("acct-1")));

    // A global toggle preserves the accounts map.
    pack.setReverse(true);
    QJsonObject stored = readControlFile(m_path);
    QCOMPARE(stored.value(QStringLiteral("schema")).toString(),
             QStringLiteral("gt.xau_pack.control/5"));
    QCOMPARE(stored.value(QStringLiteral("accounts")).toObject()
                 .value(QStringLiteral("live")).toObject()
                 .value(QStringLiteral("lot_multiplier")).toDouble(),
             1.5);

    // Enable one follower and create another entry with a multiplier.
    pack.setAccountEnabled(QStringLiteral("acct-1"), true);
    QVERIFY(pack.accountEnabled(QStringLiteral("acct-1")));
    pack.setAccountLotMultiplier(QStringLiteral("acct-2"), 0.75);
    QVERIFY(!pack.accountEnabled(QStringLiteral("acct-2")));
    QCOMPARE(0.75, pack.accountLotMultiplier(QStringLiteral("acct-2")));

    // Removing an entry drops only that account. Without an entry the
    // fail-safe default applies again: live → on, follower → off.
    pack.removeAccount(QStringLiteral("acct-1"));
    QVERIFY(!pack.accountEnabled(QStringLiteral("acct-1")));
    QVERIFY(pack.accountEnabled(QStringLiteral("live")));
    pack.removeAccount(QStringLiteral("live"));
    QVERIFY(pack.accountEnabled(QStringLiteral("live"))); // legacy default
    stored = readControlFile(m_path);
    QVERIFY(!stored.value(QStringLiteral("accounts")).toObject()
                 .contains(QStringLiteral("live")));
    QVERIFY(!stored.value(QStringLiteral("accounts")).toObject()
                 .contains(QStringLiteral("acct-1")));
    QVERIFY(stored.value(QStringLiteral("accounts")).toObject()
                .contains(QStringLiteral("acct-2")));
}

void PackControlTest::accountsIgnoreInvalidEntries()
{
    QJsonObject accounts;
    accounts.insert(QStringLiteral("bad-enabled"),
                    QJsonObject{ { QStringLiteral("enabled"), QStringLiteral("yes") } });
    accounts.insert(QStringLiteral("bad-mult"),
                    QJsonObject{ { QStringLiteral("enabled"), true },
                                 { QStringLiteral("lot_multiplier"), 0 } });
    accounts.insert(QStringLiteral("good"),
                    QJsonObject{ { QStringLiteral("enabled"), true } });
    QJsonObject object;
    object[QStringLiteral("schema")] = QStringLiteral("gt.xau_pack.control/5");
    object[QStringLiteral("reverse")] = false;
    object[QStringLiteral("sync_real")] = false;
    object[QStringLiteral("accounts")] = accounts;
    {
        QFile file(m_path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(object).toJson());
    }

    pulse::client::PackControl pack;

    QVERIFY(pack.accounts().contains(QStringLiteral("good")));
    QVERIFY(!pack.accounts().contains(QStringLiteral("bad-enabled")));
    QVERIFY(!pack.accounts().contains(QStringLiteral("bad-mult")));
    QCOMPARE(1.0, pack.accountLotMultiplier(QStringLiteral("good")));
    // Malformed "live" entry was dropped → legacy default (enabled).
    QVERIFY(pack.accountEnabled(QStringLiteral("live")));
    QVERIFY(!pack.accountEnabled(QStringLiteral("bad-enabled")));
}

void PackControlTest::mirrorArmedAccountsAndGlobals()
{
    // A legacy file without an accounts map leaves the primary enabled by
    // default, so the global switch arms the mirror.
    QVERIFY(!writeControlFile(*m_dir, false, true).isEmpty());
    pulse::client::PackControl pack;
    QVERIFY(pack.mirrorArmed());

    // Every account disabled: nothing can mirror even with sync_real on.
    pack.setAccountEnabled(QStringLiteral("live"), false);
    QVERIFY(!pack.mirrorArmed());

    // One enabled follower arms it again.
    pack.setAccountEnabled(QStringLiteral("acct-1"), true);
    QVERIFY(pack.mirrorArmed());

    // With the global off and no explicit members, nothing is armed.
    pack.setSyncReal(false);
    QVERIFY(!pack.mirrorArmed());
}

void PackControlTest::mirrorArmedHonoursExplicitMembers()
{
    // Explicit per-member directions override the global pair (the executor
    // effective-mode rule), so the effective state must report armed while
    // both globals are off.
    const QJsonObject members{
        { QStringLiteral("m_sync"), QStringLiteral("sync") },
        { QStringLiteral("m_off"), QStringLiteral("off") },
    };
    const QJsonObject enabled{};
    QVERIFY(!writeControlFileFull(*m_dir, false, false, members, enabled)
                 .isEmpty());

    pulse::client::PackControl pack;
    QVERIFY(pack.mirrorArmed()); // live default enabled + m_sync armed

    // The member master switch suppresses its explicit direction.
    pack.setMemberEnabled(QStringLiteral("m_sync"), false);
    QVERIFY(!pack.mirrorArmed());

    pack.setMemberEnabled(QStringLiteral("m_sync"), true);
    QVERIFY(pack.mirrorArmed());

    // Disabling every account makes the explicit member inert as well.
    pack.setAccountEnabled(QStringLiteral("live"), false);
    QVERIFY(!pack.mirrorArmed());

    pack.setAccountEnabled(QStringLiteral("acct-1"), true);
    QVERIFY(pack.mirrorArmed());
}

void PackControlTest::disarmMirrorTurnsEverythingOff()
{
    // Start fully armed: global sync + explicit member direction + two
    // enabled real accounts (one with a non-default lot multiplier).
    QJsonObject accounts;
    accounts.insert(QStringLiteral("live"),
                    QJsonObject{ { QStringLiteral("enabled"), true },
                                 { QStringLiteral("lot_multiplier"), 1.5 } });
    accounts.insert(QStringLiteral("acct-1"),
                    QJsonObject{ { QStringLiteral("enabled"), true },
                                 { QStringLiteral("lot_multiplier"), 2.0 } });
    QJsonObject object;
    object[QStringLiteral("schema")] = QStringLiteral("gt.xau_pack.control/5");
    object[QStringLiteral("reverse")] = false;
    object[QStringLiteral("sync_real")] = true;
    object[QStringLiteral("members")] =
        QJsonObject{ { QStringLiteral("m_sync"), QStringLiteral("sync") } };
    object[QStringLiteral("members_enabled")] = QJsonObject();
    object[QStringLiteral("accounts")] = accounts;
    {
        QFile file(m_path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QJsonDocument(object).toJson());
    }

    pulse::client::PackControl pack;
    QVERIFY(pack.mirrorArmed());

    QVERIFY(pack.disarmMirror());
    QVERIFY(!pack.mirrorArmed());
    QVERIFY(!pack.syncReal());
    QVERIFY(!pack.reverse());
    QVERIFY(!pack.accountEnabled(QStringLiteral("live")));
    QVERIFY(!pack.accountEnabled(QStringLiteral("acct-1")));
    QCOMPARE(1.5, pack.accountLotMultiplier(QStringLiteral("live")));
    QCOMPARE(2.0, pack.accountLotMultiplier(QStringLiteral("acct-1")));

    const QJsonObject stored = readControlFile(m_path);
    QVERIFY(!stored.value(QStringLiteral("sync_real")).toBool());
    QVERIFY(!stored.value(QStringLiteral("reverse")).toBool());
    QCOMPARE(stored.value(QStringLiteral("members")).toObject()
                 .value(QStringLiteral("m_sync")).toString(),
             QStringLiteral("sync"));
    const QJsonObject storedAccounts =
        stored.value(QStringLiteral("accounts")).toObject();
    QVERIFY(!storedAccounts.value(QStringLiteral("live")).toObject()
                 .value(QStringLiteral("enabled")).toBool());
    QVERIFY(!storedAccounts.value(QStringLiteral("acct-1")).toObject()
                 .value(QStringLiteral("enabled")).toBool());
    QCOMPARE(1.5, storedAccounts.value(QStringLiteral("live")).toObject()
                      .value(QStringLiteral("lot_multiplier")).toDouble());
    QCOMPARE(2.0, storedAccounts.value(QStringLiteral("acct-1")).toObject()
                      .value(QStringLiteral("lot_multiplier")).toDouble());

    // A second call is an idempotent no-op success.
    QVERIFY(pack.disarmMirror());
    QVERIFY(!pack.mirrorArmed());
}

void PackControlTest::disarmMirrorCreatesExplicitLiveOff()
{
    // Legacy file with no accounts map: "live" defaults ON, so clearing only
    // the globals would leave the primary armed. disarmMirror writes an
    // explicit live:false entry.
    QVERIFY(!writeControlFile(*m_dir, false, true).isEmpty());
    pulse::client::PackControl pack;
    QVERIFY(pack.mirrorArmed());

    QVERIFY(pack.disarmMirror());
    QVERIFY(!pack.mirrorArmed());
    QVERIFY(!pack.accountEnabled(QStringLiteral("live")));

    const QJsonObject storedAccounts =
        readControlFile(m_path).value(QStringLiteral("accounts")).toObject();
    QVERIFY(storedAccounts.contains(QStringLiteral("live")));
    QVERIFY(!storedAccounts.value(QStringLiteral("live")).toObject()
                 .value(QStringLiteral("enabled")).toBool());
}

QTEST_GUILESS_MAIN(PackControlTest)

#include "tst_packcontrol.moc"
