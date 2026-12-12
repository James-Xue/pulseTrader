#pragma once
// eth_supertrend_scalper.hpp — ETH-owned identity for the SuperTrend strategy
//
// Layer 6 strategy. Phase 0 changes identity only; the SuperTrend band rules,
// state-commit contract and confidence model are inherited unchanged from
// SuperTrendScalper. Any ETH divergence is added to this class after the ETH
// rule document requires it — the shared class stays frozen for XAU/CFD.
//
// Runtime id: "eth_supertrend_scalper_<symbol>".
//
// Thread safety: identical to SuperTrendScalper — one strategy thread owns the
// band/trend state; m_params is atomic.

#include "strategy/scalping/SuperTrendScalper.hpp"

#include <string>

namespace pulse::strategy
{

class EthSuperTrendScalper : public SuperTrendScalper
{
  public:
    // Inherit the UnifiedScalper(context) constructor unchanged.
    using SuperTrendScalper::SuperTrendScalper;

  protected:
    [[nodiscard]] std::string className() const override;
    [[nodiscard]] std::string idPrefix() const override;
};

} // namespace pulse::strategy
