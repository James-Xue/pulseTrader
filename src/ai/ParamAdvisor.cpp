// paramAdvisor.cpp — Delta validation + atomic StrategyParams writes (Layer 4 AI Analysis)
//
// Implementation of the ParamAdvisor that applies AI-recommended deltas to strategy
// parameters with safety-bound clamping.
//
// Default safety bounds (all 10 AI-tunable parameters):
//   - order_quantity:          max_delta ±0.0005,  hard [0.0001, 0.1]
//   - min_confidence:          max_delta ±0.1,     hard [0.1, 0.95]
//   - ema_fast_period:         max_delta ±2.0,     hard [3, 50]
//   - ema_slow_period:         max_delta ±3.0,     hard [10, 100]
//   - bb_period:               max_delta ±3.0,     hard [5, 50]
//   - bb_std_dev:              max_delta ±0.25,    hard [1, 4]
//   - ob_imbalance_threshold:  max_delta ±0.05,    hard [0.1, 0.9]
//   - cooldown_seconds:        max_delta ±5.0,     hard [5, 120]
//   - stop_loss_pct:           max_delta ±0.002,   hard [0.003, 0.05]
//   - take_profit_pct:         max_delta ±0.001,   hard [0.002, 0.03]
//
// These defaults are conservative — they allow gradual tuning over multiple AI
// cycles while preventing any single cycle from making dangerous changes.

#include "ai/ParamAdvisor.hpp"

#include "logging/Logger.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace pulse::ai
{

// ---------------------------------------------------------------------------
// ParamAdvisor constructor — initializes the shared default safety bounds
// (see ParamBounds.hpp for the table and rationale).
// ---------------------------------------------------------------------------
ParamAdvisor::ParamAdvisor()
    : m_bounds{ defaultParamBounds() }
{
}

// ---------------------------------------------------------------------------
// apply — iterate through all 10 deltas and apply each with clamping
//
// The 10 parameter deltas are processed individually (not in a generic loop)
// because C++ does not allow easy pointer-to-member access for std::atomic<T>
// fields without undefined behavior. The explicit approach is safer and clearer.
//
// Zero deltas are skipped to avoid unnecessary atomic read-modify-write cycles
// and spurious OnParamUpdate events.
// ---------------------------------------------------------------------------
std::vector<heartbeat::OnParamUpdate> ParamAdvisor::apply(
        const AnalysisResult &result,
        strategy::StrategyParams &params,
        const std::string &family)
{
    std::vector<heartbeat::OnParamUpdate> events;
    events.reserve(10); // at most 10 parameter updates per cycle

    const auto &d = result.param_deltas;
    // Unit-aware order sizing: the ETH pack's order_quantity is a contract
    // count (10 contracts = 0.1 ETH), so the base-currency cap does not apply.
    const ParamBound order_qty_bound =
        ("eth" == family) ? ethOrderQuantityBound()
                          : m_bounds.at("order_quantity");

    // 1. order_quantity
    if (0.0 != d.order_quantity_delta)
    {
        events.push_back(applyOne("order_quantity", d.order_quantity_delta,
                                   order_qty_bound, params.order_quantity));
    }

    // 2. min_confidence
    if (0.0 != d.min_confidence_delta)
    {
        events.push_back(applyOne("min_confidence", d.min_confidence_delta,
                                   m_bounds.at("min_confidence"), params.min_confidence));
    }

    // 3. ema_fast_period
    if (0.0 != d.ema_fast_period_delta)
    {
        events.push_back(applyOne("ema_fast_period", d.ema_fast_period_delta,
                                   m_bounds.at("ema_fast_period"), params.ema_fast_period));
    }

    // 4. ema_slow_period
    if (0.0 != d.ema_slow_period_delta)
    {
        events.push_back(applyOne("ema_slow_period", d.ema_slow_period_delta,
                                   m_bounds.at("ema_slow_period"), params.ema_slow_period));
    }

    // 5. bb_period
    if (0.0 != d.bb_period_delta)
    {
        events.push_back(applyOne("bb_period", d.bb_period_delta,
                                   m_bounds.at("bb_period"), params.bb_period));
    }

    // 6. bb_std_dev
    if (0.0 != d.bb_std_dev_delta)
    {
        events.push_back(applyOne("bb_std_dev", d.bb_std_dev_delta,
                                   m_bounds.at("bb_std_dev"), params.bb_std_dev));
    }

    // 7. ob_imbalance_threshold
    if (0.0 != d.ob_imbalance_threshold_delta)
    {
        events.push_back(applyOne("ob_imbalance_threshold", d.ob_imbalance_threshold_delta,
                                   m_bounds.at("ob_imbalance_threshold"), params.ob_imbalance_threshold));
    }

    // 8. cooldown_seconds
    if (0.0 != d.cooldown_seconds_delta)
    {
        events.push_back(applyOne("cooldown_seconds", d.cooldown_seconds_delta,
                                   m_bounds.at("cooldown_seconds"), params.cooldown_seconds));
    }

    // 9. stop_loss_pct
    if (0.0 != d.stop_loss_pct_delta)
    {
        events.push_back(applyOne("stop_loss_pct", d.stop_loss_pct_delta,
                                   m_bounds.at("stop_loss_pct"), params.stop_loss_pct));
    }

    // 10. take_profit_pct
    if (0.0 != d.take_profit_pct_delta)
    {
        events.push_back(applyOne("take_profit_pct", d.take_profit_pct_delta,
                                   m_bounds.at("take_profit_pct"), params.take_profit_pct));
    }

    PULSE_LOG_INFO("ai", "ParamAdvisor applied {}/10 parameter deltas", events.size());
    return events;
}

// ---------------------------------------------------------------------------
// applyOne — apply a single delta to a single atomic parameter field
//
// Steps:
//   1. Load the current value (acquire ordering — see the latest writes)
//   2. Clamp delta to ±bound.max_delta (prevent extreme per-cycle changes)
//   3. Compute new_value = old_value + clamped_delta
//   4. Clamp new_value to [bound.hard_min, bound.hard_max] (absolute safety)
//   5. Store new_value (release ordering — make visible to strategy threads)
//   6. Log a warning if either clamping occurred (observability)
//   7. Return OnParamUpdate event for downstream consumers
// ---------------------------------------------------------------------------
heartbeat::OnParamUpdate ParamAdvisor::applyOne(
        const std::string &name,
        double delta,
        const ParamBound &bound,
        std::atomic<double> &field)
{
    // 1. Load current value
    const double old_value = field.load(std::memory_order_acquire);

    // 2. Clamp delta to ±max_delta
    double clamped_delta = std::clamp(delta, -bound.max_delta, bound.max_delta);
    if (std::abs(clamped_delta - delta) > 1e-12)
    {
        PULSE_LOG_WARN("ai", "ParamAdvisor: {} delta clamped from {:.6f} to ±{:.6f}",
                name, delta, bound.max_delta);
    }

    // 3. Compute new value
    double new_value = old_value + clamped_delta;

    // 4. Clamp to hard bounds
    const double clamped_value = std::clamp(new_value, bound.hard_min, bound.hard_max);
    if (std::abs(clamped_value - new_value) > 1e-12)
    {
        PULSE_LOG_WARN("ai", "ParamAdvisor: {} value clamped from {:.6f} to [{:.6f}, {:.6f}]",
                name, new_value, bound.hard_min, bound.hard_max);
    }
    new_value = clamped_value;

    // 5. Store atomically
    field.store(new_value, std::memory_order_release);

    PULSE_LOG_INFO("ai", "ParamAdvisor: {} updated {:.6f} → {:.6f} (delta={:.6f})",
            name, old_value, new_value, clamped_delta);

    // 6. Return event
    return heartbeat::OnParamUpdate{name, old_value, new_value};
}

// ---------------------------------------------------------------------------
// bounds() — read-only access to the bounds map (for testing / inspection)
// ---------------------------------------------------------------------------
const std::unordered_map<std::string, ParamBound> &ParamAdvisor::bounds() const
{
    return m_bounds;
}

// ---------------------------------------------------------------------------
// setBound() — modify safety bounds at runtime
//
// Replaces (or creates) the bound for the given parameter name.
// Should not be called concurrently with apply() — typically called during
// configuration loading or from the WebUI parameter tuning interface.
// ---------------------------------------------------------------------------
void ParamAdvisor::setBound(const std::string &param_name, const ParamBound &bound)
{
    m_bounds[param_name] = bound;
    PULSE_LOG_INFO("ai", "ParamAdvisor: bound for '{}' updated (max_delta={}, hard=[{}, {}])",
            param_name, bound.max_delta, bound.hard_min, bound.hard_max);
}

} // namespace pulse::ai
