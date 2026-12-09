#pragma once
// PackPaths.hpp — shared filesystem locations for the XAU pack / GT runtime.
//
// Two places need the gold-trader-mind workspace layout:
//   * PackControl, which edits the executor's control.json;
//   * EngineLauncher, which writes the [gt] section of the generated engine
//     profile.
// Keeping the resolver in one header prevents the client and the generated
// config from disagreeing about which control file is live.
//
// Overrides (highest priority first):
//   PULSE_XAU_PACK_CONTROL — absolute control.json path
//   PULSE_GT_MIND_ROOT     — gold-trader-mind checkout root
//   PULSE_GT_ROOT          — vendored gt/ runtime root
// The defaults assume the two repositories are siblings under ~/1_Code.

#include <QDir>
#include <QString>

namespace pulse::client::pack_paths
{

/// Absolute path of the XAU pack executor's control file.
[[nodiscard]] inline QString controlPath()
{
    const QString override = qEnvironmentVariable("PULSE_XAU_PACK_CONTROL").trimmed();

    if (!override.isEmpty())
    {
        return override;
    }

    return QDir::home().filePath(QStringLiteral("1_Code/11_gold-trader-mind/data/xau_pack/"
                                                "control.json"));
}

/// Absolute path of the gold-trader-mind checkout (research + pack data).
[[nodiscard]] inline QString gtMindRoot()
{
    const QString override = qEnvironmentVariable("PULSE_GT_MIND_ROOT").trimmed();

    if (!override.isEmpty())
    {
        return override;
    }

    return QDir::home().filePath(QStringLiteral("1_Code/11_gold-trader-mind"));
}

/// Absolute path of the vendored Python runtime (contains gt_runtime.py).
[[nodiscard]] inline QString gtRuntimeRoot(const QString &repoRoot)
{
    const QString override = qEnvironmentVariable("PULSE_GT_ROOT").trimmed();

    if (!override.isEmpty())
    {
        return override;
    }

    return QDir(repoRoot).filePath(QStringLiteral("gt"));
}

} // namespace pulse::client::pack_paths
