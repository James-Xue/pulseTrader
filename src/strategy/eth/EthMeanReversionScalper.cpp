// eth_mean_reversion_scalper.cpp — ETH mean-reversion identity (Layer 6)

#include "strategy/eth/EthMeanReversionScalper.hpp"

namespace pulse::strategy
{

std::string EthMeanReversionScalper::className() const
{
    return "EthMeanReversionScalper";
}

std::string EthMeanReversionScalper::idPrefix() const
{
    // Must equal the TOML instance name (attribution + board key contract).
    return "eth_mean_reversion_scalper";
}

} // namespace pulse::strategy
