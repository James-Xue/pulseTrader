// eth_supertrend_scalper.cpp — ETH SuperTrend identity (Layer 6)

#include "strategy/eth/EthSuperTrendScalper.hpp"

namespace pulse::strategy
{

std::string EthSuperTrendScalper::className() const
{
    return "EthSuperTrendScalper";
}

std::string EthSuperTrendScalper::idPrefix() const
{
    // Must equal the TOML instance name (attribution + board key contract).
    return "eth_supertrend_scalper";
}

} // namespace pulse::strategy
