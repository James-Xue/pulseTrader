#pragma once
// AttributionRules.hpp — pure, dependency-free helpers for trade attribution
// (requirement #27: strategy vs app/manual PnL attribution).
//
// One definition of the order-id/tag vocabulary shared by the write path
// (OrderFlowExecutor / EngineServices stamping) and the read path
// (TradeAttribution classification), so a row recorded now and the same row
// classified from an older database can never disagree about what a prefix or
// a tag means.

#include <string>
#include <string_view>

namespace pulse::trade_recorder::attribution
{

/// Exit fills are tagged with one of these order-id prefixes; every other
/// order id opened a position. Mirrors EngineController::isExitOrderId().
inline bool isExitOrderId(std::string_view order_id)
{
    return order_id.starts_with("paper_exit_")
           || order_id.starts_with("close_")
           || order_id.starts_with("ext_close_");
}

/// Attribution values that mark an operator manual order: the synthetic
/// ext_open_* entry leg, ext_close_* / close_* external closes and the legacy
/// *_sync synthetic closes. Mirrors EngineController::looksLikeManualTrace().
inline bool isManualTrace(std::string_view value)
{
    return value.starts_with("ext_close")
           || value.starts_with("ext_open")
           || value.ends_with("_sync");
}

/// Values that are order identifiers, never strategy names: synthetic order
/// prefixes and pure numeric ids. Such a value must never become a strategy
/// attribution key.
inline bool isOrderIdLike(std::string_view tag)
{
    if (tag.empty())
    {
        return false;
    }
    if (tag.starts_with("close_") || tag.starts_with("paper_exit_")
        || tag.starts_with("ext_close_") || tag.starts_with("ext_open_")
        || tag.starts_with("paper-cfd-") || tag.starts_with("paper-fut-")
        || tag.starts_with("signalag-") || tag.starts_with("gt-"))
    {
        return true;
    }
    for (const char c : tag)
    {
        if (c < '0' || c > '9')
        {
            return false;
        }
    }
    return true; // numeric-only
}

/// Result of parsing a strategy attribution tag.
struct ParsedTag
{
    bool found{ false };
    std::string key;
    std::string family;
};

/// Parse a team / pack / sim-mirror attribution tag into its canonical key:
///   xau_team:<member>:<seq>  -> key "xau_team:<member>",  family "team"
///   eth_team:<member>:<seq>  -> key "eth_team:<member>",  family "eth_team"
///   xau_pack:<strategy>:...  -> key "xau_pack:<strategy>", family "pack"
///   sim_mirror[:...]         -> key "sim_mirror",          family "sim_mirror"
/// Anything else is not a strategy tag (found == false).
inline ParsedTag parseStrategyTag(std::string_view tag)
{
    const auto parse_grouped = [&](std::string_view prefix,
                                   std::string_view family) -> ParsedTag
    {
        if (!tag.starts_with(prefix))
        {
            return {};
        }
        const std::string_view rest = tag.substr(prefix.size());
        const std::size_t colon = rest.find(':');
        const std::string_view member =
            std::string_view::npos == colon ? rest : rest.substr(0, colon);
        if (member.empty())
        {
            return {};
        }
        return ParsedTag{ true,
                          std::string(prefix) + std::string(member),
                          std::string(family) };
    };

    if (tag.starts_with("xau_team:"))
    {
        return parse_grouped("xau_team:", "team");
    }
    if (tag.starts_with("eth_team:"))
    {
        return parse_grouped("eth_team:", "eth_team");
    }
    if (tag.starts_with("xau_pack:"))
    {
        return parse_grouped("xau_pack:", "pack");
    }
    if ("sim_mirror" == tag || tag.starts_with("sim_mirror:"))
    {
        return ParsedTag{ true, "sim_mirror", "sim_mirror" };
    }
    return {};
}

inline bool isStrategyTag(std::string_view tag)
{
    return parseStrategyTag(tag).found;
}

/// Classification family for a canonical attribution key.
inline std::string familyForKey(std::string_view key)
{
    if (key.starts_with("xau_team:"))
    {
        return "team";
    }
    if (key.starts_with("eth_team:"))
    {
        return "eth_team";
    }
    if (key.starts_with("xau_pack:"))
    {
        return "pack";
    }
    if ("sim_mirror" == key)
    {
        return "sim_mirror";
    }
    if ("manual" == key)
    {
        return "manual";
    }
    if ("unattributed" == key || key.empty())
    {
        return "unattributed";
    }
    return "engine";
}

/// Map a position origin to the binary attribution class.
/// strategy/external -> "strategy"; manual/hedge -> "manual"; else "".
inline std::string classForOrigin(std::string_view origin)
{
    if ("manual" == origin || "hedge" == origin)
    {
        return "manual";
    }
    if ("strategy" == origin || "external" == origin)
    {
        return "strategy";
    }
    return {};
}

/// Accept only the two canonical class labels; anything else is empty.
inline std::string normalizeClass(std::string_view cls)
{
    if ("strategy" == cls || "manual" == cls)
    {
        return std::string(cls);
    }
    return {};
}

/// A tag is usable as a strategy attribution source when it is non-empty, is
/// not a manual trace and is not an order id.
inline bool isUsableStrategyTag(std::string_view tag)
{
    return !tag.empty() && !isManualTrace(tag) && !isOrderIdLike(tag);
}

/// Turn a usable tag into a canonical strategy key (tag parsed, plain name
/// kept as-is). Returns false when the value cannot name a strategy.
inline bool strategyStampFromTag(std::string_view tag, std::string &key)
{
    if (!isUsableStrategyTag(tag))
    {
        return false;
    }
    const ParsedTag parsed = parseStrategyTag(tag);
    key = parsed.found ? parsed.key : std::string(tag);
    return true;
}

/// Canonical strategy key for a write-side or legacy row, following the
/// read-side precedence:
///   1. explicit display attribution (team/pack/sim_mirror/plain name)
///   2. team/pack tag in strategy_name, then in client_order_id
///   3. sim_mirror in strategy_name or client_order_id
///   4. plain strategy_name
///   5. plain client_order_id
///   6. "unattributed"
inline std::string strategyKeyFor(std::string_view attribution,
                                  std::string_view strategy_name,
                                  std::string_view client_order_id)
{
    std::string key;
    // 1. Explicit display attribution (account mirror source strategy, signal
    //    strategy id, ...).
    if (strategyStampFromTag(attribution, key))
    {
        return key;
    }

    // 2. Team / pack tag in strategy_name, then client_order_id. A source tag
    //    always wins over the sim_mirror marker.
    for (const std::string_view probe : { strategy_name, client_order_id })
    {
        if (!isUsableStrategyTag(probe))
        {
            continue;
        }
        const ParsedTag parsed = parseStrategyTag(probe);
        if (parsed.found && "sim_mirror" != parsed.family)
        {
            return parsed.key;
        }
    }

    // 3. sim_mirror marker (pre-attribution mirror rows).
    for (const std::string_view probe : { strategy_name, client_order_id })
    {
        if (!isUsableStrategyTag(probe))
        {
            continue;
        }
        const ParsedTag parsed = parseStrategyTag(probe);
        if (parsed.found && "sim_mirror" == parsed.family)
        {
            return "sim_mirror";
        }
    }

    // 4-5. Plain strategy name, then plain client id.
    for (const std::string_view probe : { strategy_name, client_order_id })
    {
        if (isUsableStrategyTag(probe))
        {
            return std::string(probe);
        }
    }

    // 6. Nothing usable.
    return "unattributed";
}

} // namespace pulse::trade_recorder::attribution
