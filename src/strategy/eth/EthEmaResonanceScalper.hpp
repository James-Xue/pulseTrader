#pragma once
// eth_ema_resonance_scalper.hpp — ETH-owned identity for EMA resonance
//
// Layer 6 strategy. Phase 0 changes identity only; the five-period alignment
// rules and confidence scale are inherited unchanged from EmaResonanceScalper.
// The generic class keeps serving the grandfathered BTC signal source at
// trading.toml (name "ema_resonance_scalper"), so its labels must not change.
//
// Runtime id: "eth_ema_resonance_scalper_<symbol>".
//
// Thread safety: identical to EmaResonanceScalper — one strategy thread owns
// the resonance state; m_params is atomic.

#include "strategy/scalping/EmaResonanceScalper.hpp"

#include <string>

namespace pulse::strategy
{

class EthEmaResonanceScalper : public EmaResonanceScalper
{
  public:
    // Inherit the UnifiedScalper(context) constructor unchanged.
    using EmaResonanceScalper::EmaResonanceScalper;

  protected:
    [[nodiscard]] std::string className() const override;
    [[nodiscard]] std::string idPrefix() const override;
};

} // namespace pulse::strategy
