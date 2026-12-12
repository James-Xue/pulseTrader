// eth_momentum_scalper.cpp — ETH-owned momentum strategy identity (Layer 6)

#include "strategy/eth/EthMomentumScalper.hpp"

namespace pulse::strategy
{

std::string EthMomentumScalper::className() const
{
    return "EthMomentumScalper";
}

std::string EthMomentumScalper::idPrefix() const
{
    // Must equal the TOML instance name: OrderFlowExecutor::matchInstanceConfig
    // maps attribution by <name>_<symbol>, and the signal board keys by id.
    return "eth_momentum_scalper";
}

} // namespace pulse::strategy
