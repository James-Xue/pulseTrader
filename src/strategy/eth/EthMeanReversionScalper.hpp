#pragma once
// eth_mean_reversion_scalper.hpp — ETH-owned identity for mean reversion
//
// Layer 6 strategy. Phase 0 changes identity only; Bollinger-band rules,
// warmup and confidence are inherited unchanged from MeanReversionScalper.
// ETH-specific tuning must land in the ETH class/config, never in the shared
// base or its defaults, so the XAU/CFD pack stays byte-identical.
//
// Runtime id: "eth_mean_reversion_scalper_<symbol>".
//
// Thread safety: identical to MeanReversionScalper (stateless between candles;
// the cooldown timestamp lives in UnifiedScalper).

#include "strategy/scalping/MeanReversionScalper.hpp"

#include <string>

namespace pulse::strategy
{

class EthMeanReversionScalper : public MeanReversionScalper
{
  public:
    // Inherit the UnifiedScalper(context) constructor unchanged.
    using MeanReversionScalper::MeanReversionScalper;

  protected:
    [[nodiscard]] std::string className() const override;
    [[nodiscard]] std::string idPrefix() const override;
};

} // namespace pulse::strategy
