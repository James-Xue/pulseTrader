#pragma once
// eth_momentum_scalper.hpp — ETH-owned identity for the momentum strategy
//
// Layer 6 strategy. Phase 0 of the ETH pack separation only changes identity:
// the rule set, warmup, cooldown and confidence model are inherited unchanged
// from MomentumScalper. Divergence is added later, and only when
// docs/strategies/eth-momentum-scalper.md proves it — never by editing the
// shared MomentumScalper (that would retune the XAU/CFD pack as well).
//
// Runtime id: "eth_momentum_scalper_<symbol>" (UnifiedScalper::id()), which
// keeps attribution, the signal journal and the parameter lookup unique to the
// ETH pack.
//
// Thread safety: identical to MomentumScalper — one strategy thread owns the
// crossover state; m_params is atomic.

#include "strategy/scalping/MomentumScalper.hpp"

#include <string>

namespace pulse::strategy
{

class EthMomentumScalper : public MomentumScalper
{
  public:
    // Inherit the UnifiedScalper(context) constructor unchanged.
    using MomentumScalper::MomentumScalper;

  protected:
    [[nodiscard]] std::string className() const override;
    [[nodiscard]] std::string idPrefix() const override;
};

} // namespace pulse::strategy
