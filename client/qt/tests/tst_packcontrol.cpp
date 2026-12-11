// tst_packcontrol.cpp — dashboard and Team page switches for the XAU pack.
//
// Guards the rules the UI and the executor share:
//   1. sync_real and reverse are mutually exclusive (both place real orders);
//   2. a control file carrying both is normalized to reverse and rewritten,
//      matching the executor's migration of the old both-on state;
//   3. per-member directions (schema 3) round-trip through the file and an
//      invalid value is dropped instead of arming a real order;
//   4. per-member master switches (schema 4) default to enabled when absent,
//      round-trip through the file, and a disabled member keeps its direction;
//   5. every write is schema 4 and preserves both member maps.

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
                                 QStringLiteral("gt.xau_pack.control/4"))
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
             QStringLiteral("gt.xau_pack.control/4"));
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
             QStringLiteral("gt.xau_pack.control/4"));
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
             QStringLiteral("gt.xau_pack.control/4"));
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
             QStringLiteral("gt.xau_pack.control/4"));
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
             QStringLiteral("gt.xau_pack.control/4"));
}

void PackControlTest::schema4DefaultEnabledWhenAbsent()
{
    // No members_enabled key at all: every member inherits the default (on),
    // which keeps an untouched schema 4 file behaving like schema 3.
    QVERIFY(!writeControlFile(*m_dir, false, false,
                              QStringLiteral("gt.xau_pack.control/4"))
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
             QStringLiteral("gt.xau_pack.control/4"));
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
             QStringLiteral("gt.xau_pack.control/4"));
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
             QStringLiteral("gt.xau_pack.control/4"));
    QVERIFY(!stored.value(QStringLiteral("members_enabled"))
                 .toObject().value(QStringLiteral("m_old")).toBool());
    QVERIFY(stored.value(QStringLiteral("members_enabled"))
                .toObject().value(QStringLiteral("m_new")).toBool());
}

void PackControlTest::schema4MasterSwitchRoundTrip()
{
    QVERIFY(!writeControlFile(*m_dir, false, false,
                              QStringLiteral("gt.xau_pack.control/4"))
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

QTEST_GUILESS_MAIN(PackControlTest)

#include "tst_packcontrol.moc"
