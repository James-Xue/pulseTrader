// eth_ema_resonance_scalper.cpp — ETH EMA resonance identity (Layer 6)

#include "strategy/eth/EthEmaResonanceScalper.hpp"

namespace pulse::strategy
{

std::string EthEmaResonanceScalper::className() const
{
    return "EthEmaResonanceScalper";
}

std::string EthEmaResonanceScalper::idPrefix() const
{
    // Must equal the TOML instance name (attribution + board key contract).
    return "eth_ema_resonance_scalper";
}

} // namespace pulse::strategy
