#pragma once
// AccountScope.hpp — per-credential (API key) scoping for trade records
//
// Each distinct Gate API key/secret must keep its own trade history. The
// process-wide [sqlite].dbPath stays the shared market-data / kline database
// (and the simulated-account warmup history), while the TradeRecorder — plus
// the drawdown baseline and manual-hedge registry that live next to it — is
// scoped by a fingerprint of the account's API key:
//
//   <dbParent>/accounts/<scope>/trades.db
//   <dbParent>/accounts/<scope>/drawdown-state.json
//   <dbParent>/accounts/<scope>/manual-hedge-orders.json
//
// Migration for existing installations: <dbParent>/trade-db-legacy-owner
// records the scope that owns the pre-existing <dbPath> trade history. The
// first key that runs with scoping enabled is recorded as owner when a legacy
// DB already exists (or "none" when starting clean), so switching to a new
// key never inherits the old account's rows and switching back finds them
// again. The marker contains only the fingerprint, never key material.
//
// The scope id is a stable 64-bit FNV-1a hash rendered as "key-<16 hex>".
// It is a directory-naming identifier, not a security primitive.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace pulse
{

/// Directory identity for one API key: "key-<16 hex>", or empty for no key.
[[nodiscard]] inline std::string accountScopeFromApiKey(const std::string &apiKey)
{
    if (apiKey.empty())
    {
        return {};
    }

    std::uint64_t hash = 0xcbf29ce484222325ULL;

    for (const unsigned char byte : apiKey)
    {
        hash ^= static_cast<std::uint64_t>(byte);
        hash *= 0x100000001b3ULL;
    }

    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "key-%016llx",
                  static_cast<unsigned long long>(hash));
    return std::string(buffer);
}

/// Resolved trade-record storage for one real account.
struct AccountTradeDb
{
    std::string dbPath;   ///< Effective SQLite trade DB path for TradeRecorder.
    std::string stateDir; ///< Directory for drawdown-state.json / manual-hedge-orders.json.
};

namespace detail
{

[[nodiscard]] inline std::filesystem::path tradeDbBaseDir(const std::string &dbPath)
{
    const std::filesystem::path path =
        dbPath.empty() ? std::filesystem::path("data/trades.db")
                       : std::filesystem::path(dbPath);
    const auto parent = path.parent_path();
    return parent.empty() ? std::filesystem::path("data") : parent;
}

[[nodiscard]] inline std::string trimLine(std::string value)
{
    const auto first = value.find_first_not_of(" \t\r\n");

    if (std::string::npos == first)
    {
        return {};
    }

    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

[[nodiscard]] inline std::string readLegacyOwner(const std::filesystem::path &file)
{
    std::ifstream in(file);

    if (!in)
    {
        return {};
    }

    std::string line;
    std::getline(in, line);
    return trimLine(line);
}

[[nodiscard]] inline bool writeLegacyOwner(const std::filesystem::path &file,
                                           const std::string &owner)
{
    std::ofstream out(file, std::ios::trunc);

    if (!out)
    {
        return false;
    }

    out << owner << "\n";
    return out.good();
}

} // namespace detail

/// Resolve the PRIMARY stack's trade DB and account-state directory.
///
/// When `scopeByAccount` is false or the API key is empty, this reproduces the
/// historical single-DB layout (`configuredDbPath` + its parent directory).
/// Otherwise:
///   1. A legacy DB adopted by the recorded owner keeps using its original
///      path (so pre-existing history stays with the key that wrote it).
///   2. Any other key uses <dbParent>/accounts/<scope>/<dbFile>.
///
/// The legacy-owner marker is written on first use. If it cannot be written,
/// the scoped path is used without adopting the legacy DB — never adopt a
/// legacy file without a durable record of which key owns it.
[[nodiscard]] inline AccountTradeDb resolvePrimaryTradeDb(
    const std::string &configuredDbPath, bool scopeByAccount,
    const std::string &apiKey)
{
    const std::string legacyDbPath =
        configuredDbPath.empty() ? std::string("data/trades.db")
                                 : configuredDbPath;
    const std::filesystem::path base = detail::tradeDbBaseDir(legacyDbPath);

    if (!scopeByAccount || apiKey.empty())
    {
        return AccountTradeDb{ legacyDbPath, base.string() };
    }

    const std::string scope = accountScopeFromApiKey(apiKey);
    const std::filesystem::path legacyFile = base / "trade-db-legacy-owner";
    const std::filesystem::path scopedDir = base / "accounts" / scope;
    const std::filesystem::path scopedDb =
        scopedDir / std::filesystem::path(legacyDbPath).filename();

    // The data directory may not exist yet on a fresh install; create it so
    // the legacy-owner marker can be persisted before any DB is opened.
    {
        std::error_code ec;
        std::filesystem::create_directories(base, ec);
    }

    std::string owner = detail::readLegacyOwner(legacyFile);

    if (owner.empty())
    {
        if (std::filesystem::exists(legacyDbPath))
        {
            // Existing installation: let the current key inherit the history
            // it was already trading under, but only once and only if the
            // ownership marker persists.
            owner = detail::writeLegacyOwner(legacyFile, scope)
                ? scope
                : std::string("none");
        }
        else
        {
            // Fresh installation: no legacy history to adopt. Record "none"
            // so a market DB created later can never be mistaken for trades.
            (void)detail::writeLegacyOwner(legacyFile, "none");
            owner = "none";
        }
    }

    if (owner == scope)
    {
        return AccountTradeDb{ legacyDbPath, base.string() };
    }

    std::error_code ec;
    std::filesystem::create_directories(scopedDir, ec);
    return AccountTradeDb{ scopedDb.string(), scopedDir.string() };
}

/// Resolve a FOLLOWER account's trade DB and state directory.
///
/// Followers have no legacy history: their configured `db_path` names the
/// account directory, and the effective storage is nested under the API-key
/// scope so changing the account's key starts a fresh record set while the old
/// rows remain preserved under the previous scope directory.
[[nodiscard]] inline AccountTradeDb resolveFollowerTradeDb(
    const std::string &configuredDbPath, const std::string &apiKey)
{
    const std::filesystem::path configured =
        configuredDbPath.empty() ? std::filesystem::path("data/trades.db")
                                 : std::filesystem::path(configuredDbPath);
    const auto parent = configured.parent_path();
    const std::filesystem::path base =
        parent.empty() ? std::filesystem::path("data") : parent;
    const std::string scope = accountScopeFromApiKey(apiKey);

    if (scope.empty())
    {
        return AccountTradeDb{ configured.string(), base.string() };
    }

    const std::filesystem::path dir = base / scope;

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return AccountTradeDb{ (dir / configured.filename()).string(),
                           dir.string() };
}

} // namespace pulse
