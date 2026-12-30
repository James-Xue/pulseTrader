// drawdownGuard.cpp — Rolling PnL monitor + circuit breaker (Layer 7 Risk Management)

#include "risk/DrawdownGuard.hpp"

#include "logging/Logger.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace pulse::risk
{

using namespace pulse::logging;

namespace
{

// Positive equity at or below this floor is dust, not a tradable balance: it
// is treated like a depleted account so the breaker latches once instead of
// oscillating through the implausible-drop confirmation path on every
// heartbeat (2026-12-29: 0.002 USD equity printed as "0.00" against a 206.48
// peak). Kept file-local so thresholds and the public header stay unchanged.
constexpr double kDepletedEquityFloor = 0.01;

/// Wall-clock epoch seconds for the persisted halt timestamp (audit only).
std::int64_t nowEpochSeconds() noexcept
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespace

// ---------------------------------------------------------------------------
// Drawdown equity aggregation
// ---------------------------------------------------------------------------

DrawdownEquity computeDrawdownEquity(const DrawdownEquityInputs &inputs)
{
    // Sum only the mark-to-market legs this stack actually trades:
    // 1. A leg that is disabled is ignored even if a value was supplied: an
    //    untraded wallet is not part of the trading equity, and a market the
    //    key cannot read (e.g. futures on a CFD-only key, which 403s) must not
    //    block the snapshot of the leg the stack does trade
    // 2. An ENABLED leg that failed to fetch is std::nullopt — the whole
    //    snapshot is incomplete, because a partial sum reads as an instant loss
    // 3. An enabled leg that parsed to a non-finite value is treated as a
    //    failed fetch: std::from_chars accepts "nan"/"inf", and letting one
    //    through would poison every later drawdown ratio (see
    //    acceptSnapshotLocked)
    // 4. Every present enabled leg contributes; USD and USDT are treated 1:1
    // 5. With no enabled leg there is no equity base — stay incomplete rather
    //    than feed a fabricated zero (which would read as a depleted account
    //    once a baseline exists)
    //
    // Spot cash is intentionally absent from DrawdownEquityInputs — see the
    // header for the 2026-11-17 incident that made that exclusion necessary.
    DrawdownEquity out;
    out.complete = true;
    bool any_enabled = false;

    if (inputs.futures_enabled)
    {
        any_enabled = true;

        if (!inputs.futures_total.has_value()
            || !std::isfinite(*inputs.futures_total))
        {
            out.complete = false;
        }
        else
        {
            out.total += *inputs.futures_total;
        }
    }

    if (inputs.cfd_enabled)
    {
        any_enabled = true;

        if (!inputs.cfd_equity.has_value() || !std::isfinite(*inputs.cfd_equity))
        {
            out.complete = false;
        }
        else
        {
            // Raw equity. External transfers are NOT subtracted here: doing so
            // would make the series day-scoped (the flow window resets at UTC
            // midnight while the peak does not) and restart-scoped. The caller
            // instead reports each new transfer to applyExternalFlow(), which
            // shifts the baselines and leaves the equity series continuous.
            out.total += *inputs.cfd_equity;
        }
    }

    if (!any_enabled)
    {
        out.complete = false;
    }

    return out;
}

std::int64_t utcDayNumber() noexcept
{
    const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::hours>(since_epoch).count()
        / 24;
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

DrawdownGuard::DrawdownGuard(const RiskConfig &config)
    : m_config{ config }
{
}

// ---------------------------------------------------------------------------
// PnL reporting
// ---------------------------------------------------------------------------

void DrawdownGuard::recordPnl(double pnl, const std::string &strategy_id)
{
    // Record a realized PnL event:
    // 1. Acquire exclusive lock (modifying shared state)
    // 2. Accumulate m_dailyPnl
    // 3. If strategy_id is non-empty, accumulate per-strategy PnL
    // 4. Log the event

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    m_dailyPnl += pnl;

    if (!strategy_id.empty())
    {
        m_strategyPnl[strategy_id] += pnl;
    }

    PULSE_LOG_DEBUG("risk",
        "Recorded PnL: {:.4f} (strategy: {}), daily total: {:.4f}",
        pnl, strategy_id.empty() ? "aggregate" : strategy_id, m_dailyPnl);
}

void DrawdownGuard::updateEquity(double equity)
{
    // The day boundary is shared with the transfer-history filter; keeping
    // one helper means the baseline roll and the cash-flow window can never
    // disagree by a day.
    updateEquity(equity, utcDayNumber());
}

void DrawdownGuard::seedEquity(double peak_equity, double daily_start_equity)
{
    seedEquity(peak_equity, daily_start_equity, utcDayNumber());
}

void DrawdownGuard::seedEquity(double peak_equity, double daily_start_equity,
                               std::int64_t utc_day)
{
    // Restore the persisted baselines:
    // 1. Reject non-finite/non-positive values — they are not balances
    // 2. Restore peak and daily-start, with the current equity at the daily
    //    start until the first fresh snapshot arrives
    // 3. Stamp the persisted day. A LIVE state file may be from an earlier
    //    day: keeping its day key lets the first update roll the daily
    //    baseline, while the peak stays continuous across days.
    // 4. Clear any pending plausibility steps from a previous process
    if (!std::isfinite(peak_equity) || peak_equity <= 0.0
        || !std::isfinite(daily_start_equity) || daily_start_equity <= 0.0)
    {
        PULSE_LOG_WARN("risk",
            "Ignoring invalid drawdown seed (peak {:.6g}, daily {:.6g})",
            peak_equity, daily_start_equity);
        return;
    }

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);
    m_peakEquity = peak_equity;
    m_dailyStartEquity = daily_start_equity;
    m_currentEquity = daily_start_equity;
    m_dayKey = utc_day;
    clearPendingSteps();

    PULSE_LOG_INFO("risk",
        "Seeded drawdown baselines — peak {:.6g}, daily start {:.6g}, "
        "UTC day {}",
        m_peakEquity, m_dailyStartEquity, m_dayKey);
}

void DrawdownGuard::applyExternalFlow(double flow)
{
    if (!std::isfinite(flow) || 0.0 == flow)
    {
        return;
    }

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    // Profit-first withdrawals: the day's profit is a buffer and is spent
    // before any principal leaves the drawdown base:
    //   1. profit = max(0, current equity - daily start). m_currentEquity is
    //      the last snapshot BEFORE the transfer (see the caller contract in
    //      CfdTransfers.hpp), so this is the pre-withdrawal profit.
    //   2. Only the withdrawal amount above that profit reduces the daily
    //      start (the principal). A withdrawal made while under water has no
    //      profit to consume, so it reduces principal by the full amount and
    //      the ratio worsens against the remaining capital, as it should.
    //   3. The peak always drops by the full withdrawal: that equity left the
    //      account, so the high-water mark of the remaining account is lower.
    //   4. Both are floored at zero; the next snapshot re-arms an emptied
    //      baseline (same rule as the shift policy).
    if (DrawdownFlowPolicy::ProfitFirst == m_config.drawdownFlowPolicy
        && 0.0 > flow)
    {
        const double withdrawal = -flow;
        const double profit = std::max(
            0.0, m_currentEquity - m_dailyStartEquity);
        const double principal = std::max(0.0, withdrawal - profit);

        if (m_dailyStartEquity > 0.0)
        {
            m_dailyStartEquity =
                std::max(0.0, m_dailyStartEquity - principal);
        }
        if (m_peakEquity > 0.0)
        {
            m_peakEquity = std::max(0.0, m_peakEquity - withdrawal);
        }

        PULSE_LOG_INFO("risk",
            "External flow {:+.6g} (profit-first: profit {:.6g}, "
            "principal {:.6g}) applied to drawdown baselines "
            "(peak {:.6g}, daily start {:.6g})",
            flow, std::min(withdrawal, profit), principal,
            m_peakEquity, m_dailyStartEquity);
        return;
    }

    // Shift policy (and every deposit, which adds capital either way):
    // move both baselines, never the equity. Floor at zero: a withdrawal
    // larger than the peak leaves no capital base to measure a percentage
    // against; the next snapshot re-arms the peak.
    if (m_peakEquity > 0.0)
    {
        m_peakEquity = std::max(0.0, m_peakEquity + flow);
    }
    if (m_dailyStartEquity > 0.0)
    {
        m_dailyStartEquity = std::max(0.0, m_dailyStartEquity + flow);
    }

    PULSE_LOG_INFO("risk",
        "External flow {:+.6g} applied to drawdown baselines "
        "(peak {:.6g}, daily start {:.6g})",
        flow, m_peakEquity, m_dailyStartEquity);
}

bool DrawdownGuard::acceptSnapshotLocked(double equity)
{
    // Classify one equity snapshot before it can move any baseline.
    //
    // The failure this guards against (2026-11-17): a single snapshot reported
    // an equity 11x the real account. Accepting it as the peak armed the
    // breaker at 519.45 USDT; the next snapshot returned to 47.16 and the
    // breaker read a 90.9% peak-to-valley drawdown with zero open positions,
    // then latched a halt no later snapshot could clear.
    //
    // Rules:
    // 1. A non-finite reading is never a balance — the REST parsers accept
    //    "nan"/"inf" through std::from_chars. Letting one through poisons the
    //    ratios permanently: every later comparison is NaN and NaN > threshold
    //    is always false, so the limit silently dies
    // 2. A non-positive reading is either a depleted account (halt) or noise on
    //    a guard with no baseline yet (drop it) — it never becomes a baseline,
    //    because the day/PnL ratios are only defined for a positive base
    // 3. The first real snapshot has nothing to compare against — accept it
    // 4. A step within kMaxPeakStepFraction is ordinary growth or loss — accept
    // 5. A larger UPWARD step is unconfirmed: drop it, but remember it
    // 6. The same elevated level seen kPeakStepConfirmations times running is a
    //    real balance change (a deposit): rebase both baselines to it, so the
    //    cash flow is never mistaken for performance
    // 7. A larger DOWNWARD step gets exactly ONE grace snapshot: a cash
    //    transfer out, or a bad read, is far likelier in 80 s than a real
    //    mark-to-market loss of that size. It is NOT rebased — a level that
    //    persists is accepted on the next snapshot and halts normally, so a
    //    genuine crash is delayed by one heartbeat, never forgiven

    if (!std::isfinite(equity))
    {
        PULSE_LOG_WARN("risk",
            "Ignoring non-finite equity snapshot ({:.6g}) — baseline unchanged", equity);
        return false;
    }

    if (equity <= kDepletedEquityFloor)
    {
        // Captured before the store below: only the transition into a halt
        // logs at warning level; later depleted heartbeats stay at debug.
        const bool was_halted = m_halted.load(std::memory_order_relaxed);
        if (m_peakEquity > 0.0)
        {
            if (!was_halted)
            {
                PULSE_LOG_WARN("risk",
                    "Equity {:.6g} is below the depletion floor {:.6g} — halting "
                    "(account depleted)",
                    equity, kDepletedEquityFloor);
            }
            else
            {
                PULSE_LOG_DEBUG("risk",
                    "Equity {:.6g} is below the depletion floor {:.6g} — halt "
                    "already latched (account depleted)",
                    equity, kDepletedEquityFloor);
            }
            m_halted.store(true, std::memory_order_release);
            m_haltReason.store(ErrorCode::DrawdownLimitHit, std::memory_order_release);
            if (!was_halted)
            {
                m_haltedAtS.store(nowEpochSeconds(), std::memory_order_release);
            }
        }
        else
        {
            PULSE_LOG_WARN("risk",
                "Ignoring depleted equity snapshot ({:.6g}) before any baseline",
                equity);
        }
        return false;
    }

    if (m_peakEquity <= 0.0)
    {
        clearPendingSteps();
        return true;
    }

    const double upper = m_peakEquity * (1.0 + kMaxPeakStepFraction);
    const double lower = m_peakEquity * (1.0 - kMaxPeakStepFraction);

    if (equity >= lower && equity <= upper)
    {
        clearPendingSteps();
        return true;
    }

    if (equity > upper)
    {
        // Same elevated level as last time (within a 2% band)? Count it; a
        // different value restarts the confirmation run, so two unrelated
        // bad reads cannot confirm each other.
        const double band = std::abs(m_pendingHighEquity) * 0.02;
        if (m_pendingHighCount > 0 && std::abs(equity - m_pendingHighEquity) <= band)
        {
            ++m_pendingHighCount;
        }
        else
        {
            m_pendingHighEquity = equity;
            m_pendingHighCount = 1;
        }

        if (m_pendingHighCount < kPeakStepConfirmations)
        {
            PULSE_LOG_WARN("risk",
                "Ignoring implausible equity snapshot {:.6g} vs peak {:.6g} "
                "({:+.1f}%) — awaiting confirmation ({}/{})",
                equity, m_peakEquity,
                (equity / m_peakEquity - 1.0) * 100.0,
                m_pendingHighCount, kPeakStepConfirmations);
            return false;
        }

        PULSE_LOG_WARN("risk",
            "Confirmed equity step {:.6g} -> {:.6g} ({:+.1f}%) — rebasing peak and "
            "daily baseline (treated as an external cash flow)",
            m_peakEquity, equity, (equity / m_peakEquity - 1.0) * 100.0);

        m_peakEquity = equity;
        m_dailyStartEquity = equity;
        clearPendingSteps();
        return true;
    }

    // Downward grace: any second consecutive snapshot below `lower` confirms,
    // whatever its exact level — a real drop keeps moving, and demanding that
    // two readings agree would let a fast crash dodge confirmation forever.
    if (m_pendingLowCount > 0)
    {
        ++m_pendingLowCount;
    }
    else
    {
        m_pendingLowCount = 1;
    }
    m_pendingLowEquity = equity;

    // Log-transition decision only: pending-step semantics and the halt flag
    // update stay exactly as before. While the guard is already halted, the
    // grace/confirmation repeats are demoted to debug so a persistent drop
    // does not re-warn on every heartbeat.
    const bool was_halted = m_halted.load(std::memory_order_relaxed);

    if (m_pendingLowCount < kPeakStepConfirmations)
    {
        if (!was_halted)
        {
            PULSE_LOG_WARN("risk",
                "Ignoring implausible equity drop {:.6g} vs peak {:.6g} ({:+.1f}%) — "
                "one grace snapshot before the breaker acts",
                equity, m_peakEquity,
                (equity / m_peakEquity - 1.0) * 100.0);
        }
        else
        {
            PULSE_LOG_DEBUG("risk",
                "Ignoring implausible equity drop {:.6g} vs peak {:.6g} ({:+.1f}%) — "
                "halt already latched, awaiting confirmation",
                equity, m_peakEquity,
                (equity / m_peakEquity - 1.0) * 100.0);
        }
        return false;
    }

    if (!was_halted)
    {
        PULSE_LOG_WARN("risk",
            "Confirmed equity drop {:.6g} -> {:.6g} ({:+.1f}%) — evaluating drawdown",
            m_peakEquity, equity, (equity / m_peakEquity - 1.0) * 100.0);
    }
    else
    {
        PULSE_LOG_DEBUG("risk",
            "Confirmed equity drop {:.6g} -> {:.6g} ({:+.1f}%) — halt already latched",
            m_peakEquity, equity, (equity / m_peakEquity - 1.0) * 100.0);
    }

    clearPendingSteps();
    return true;
}

void DrawdownGuard::clearPendingSteps() noexcept
{
    m_pendingHighEquity = 0.0;
    m_pendingHighCount = 0;
    m_pendingLowEquity = 0.0;
    m_pendingLowCount = 0;
}


void DrawdownGuard::updateEquity(double equity, std::int64_t utc_day)
{
    // Update equity and check drawdown thresholds:
    // 0. Acquire exclusive lock
    // 1. Reject an implausible upward jump before it touches any baseline
    // 2. Roll the daily baseline when the UTC day changes (otherwise the
    //    "daily" limit silently becomes an "since process start" limit)
    // 3. Update m_currentEquity
    // 4. If current > peak: update m_peakEquity
    // 5. If daily_start is zero, initialize it to current equity
    // 6. Compute daily drawdown: (daily_start - current) / daily_start
    // 7. If daily drawdown > threshold: set halt flag
    // 8. Compute peak-to-valley: (peak - current) / peak
    // 9. If peak-to-valley drawdown > threshold: set halt flag

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    // 1. Plausibility gate. Dropping the snapshot outright (rather than
    //    clamping it) is what keeps the peak and the daily baseline free of a
    //    level the account never actually held.
    if (!acceptSnapshotLocked(equity))
    {
        return;
    }

    // 2. New UTC day → rebase the daily start on the first snapshot of the day.
    if (m_dayKey != utc_day)
    {
        m_dayKey = utc_day;
        m_dailyStartEquity = equity;
        m_dailyPnl = 0.0;
        m_strategyPnl.clear();

        PULSE_LOG_INFO("risk",
            "New UTC day {} — daily baseline reset to {:.6g}", utc_day, equity);
    }

    m_currentEquity = equity;

    // 3. Update peak if new high.
    if (m_currentEquity > m_peakEquity)
    {
        m_peakEquity = m_currentEquity;
    }

    // 4. Initialize daily start if first call.
    if (0.0 == m_dailyStartEquity)
    {
        m_dailyStartEquity = m_currentEquity;
    }

    // Whether the guard was already halted before this snapshot's threshold
    // checks: warning lines are emitted only on the false -> true transition,
    // repeats are demoted to debug. The stores below remain unconditional so
    // the latch and reason keep their existing fail-closed behaviour.
    const bool was_halted = m_halted.load(std::memory_order_relaxed);

    // 5. Check daily drawdown.
    if (m_dailyStartEquity > 0.0)
    {
        const double daily_dd = (m_dailyStartEquity - m_currentEquity) / m_dailyStartEquity;

        if (daily_dd > m_config.maxDailyDrawdown)
        {
            if (!was_halted)
            {
                PULSE_LOG_WARN("risk",
                    "Daily drawdown {:.4f} exceeds threshold {:.4f} "
                    "(equity {:.6g}, daily start {:.6g}) - halting trading",
                    daily_dd, m_config.maxDailyDrawdown, m_currentEquity,
                    m_dailyStartEquity);
            }
            else
            {
                PULSE_LOG_DEBUG("risk",
                    "Daily drawdown {:.4f} still exceeds threshold {:.4f} "
                    "(equity {:.6g}, daily start {:.6g}) - halt already latched",
                    daily_dd, m_config.maxDailyDrawdown, m_currentEquity,
                    m_dailyStartEquity);
            }
            m_halted.store(true, std::memory_order_release);
            m_haltReason.store(ErrorCode::DrawdownLimitHit, std::memory_order_release);
            if (!was_halted)
            {
                m_haltedAtS.store(nowEpochSeconds(), std::memory_order_release);
            }
        }
    }

    // 7. Check peak-to-valley drawdown.
    if (m_peakEquity > 0.0)
    {
        const double peak_dd = (m_peakEquity - m_currentEquity) / m_peakEquity;

        if (peak_dd > m_config.maxDrawdown)
        {
            if (!was_halted)
            {
                PULSE_LOG_WARN("risk",
                    "Peak-to-valley drawdown {:.4f} exceeds threshold {:.4f} "
                    "(equity {:.6g}, peak {:.6g}) - halting trading",
                    peak_dd, m_config.maxDrawdown, m_currentEquity, m_peakEquity);
            }
            else
            {
                PULSE_LOG_DEBUG("risk",
                    "Peak-to-valley drawdown {:.4f} still exceeds threshold {:.4f} "
                    "(equity {:.6g}, peak {:.6g}) - halt already latched",
                    peak_dd, m_config.maxDrawdown, m_currentEquity, m_peakEquity);
            }
            m_halted.store(true, std::memory_order_release);
            m_haltReason.store(ErrorCode::DrawdownLimitHit, std::memory_order_release);
            if (!was_halted)
            {
                m_haltedAtS.store(nowEpochSeconds(), std::memory_order_release);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Circuit breaker queries
// ---------------------------------------------------------------------------

bool DrawdownGuard::isHalted() const noexcept
{
    return m_halted.load(std::memory_order_acquire);
}

ErrorCode DrawdownGuard::haltReason() const noexcept
{
    return m_haltReason.load(std::memory_order_acquire);
}

double DrawdownGuard::dailyDrawdown() const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    if (m_dailyStartEquity <= 0.0)
    {
        return 0.0;
    }

    const double dd = (m_dailyStartEquity - m_currentEquity) / m_dailyStartEquity;
    return (dd > 0.0) ? dd : 0.0;
}

double DrawdownGuard::maxDrawdown() const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);

    if (m_peakEquity <= 0.0)
    {
        return 0.0;
    }

    const double dd = (m_peakEquity - m_currentEquity) / m_peakEquity;
    return (dd > 0.0) ? dd : 0.0;
}

double DrawdownGuard::peakEquity() const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    return m_peakEquity;
}

double DrawdownGuard::dailyStartEquity() const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    return m_dailyStartEquity;
}

std::int64_t DrawdownGuard::dayKey() const
{
    std::shared_lock<std::shared_mutex> read_lock(m_mutex);
    return m_dayKey;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void DrawdownGuard::resetDaily()
{
    // Reset daily counters for a new trading day:
    // 1. Acquire exclusive lock
    // 2. Set m_dailyStartEquity to m_currentEquity
    // 3. Reset m_dailyPnl to zero
    // 4. Clear per-strategy PnL map

    std::unique_lock<std::shared_mutex> write_lock(m_mutex);

    // Keep the day key in sync so the next updateEquity() does not roll again
    // (which would be harmless but would log a spurious baseline reset).
    m_dayKey = utcDayNumber();

    m_dailyStartEquity = m_currentEquity;
    m_dailyPnl = 0.0;
    m_strategyPnl.clear();

    PULSE_LOG_INFO("risk",
        "Daily counters reset — start equity: {:.6g}", m_dailyStartEquity);
}

void DrawdownGuard::clearHalt()
{
    m_halted.store(false, std::memory_order_release);
    m_haltReason.store(ErrorCode::Ok, std::memory_order_release);
    m_haltedAtS.store(0, std::memory_order_release);

    PULSE_LOG_INFO("risk", "Trading halt cleared manually");
}

void DrawdownGuard::manualHalt(ErrorCode reason)
{
    // exchange() reports the previous latch, so the timestamp is stamped only
    // when the latch actually arms (a repeated halt keeps the original time).
    const bool was_halted = m_halted.exchange(true, std::memory_order_acq_rel);
    m_haltReason.store(reason, std::memory_order_release);
    if (!was_halted)
    {
        m_haltedAtS.store(nowEpochSeconds(), std::memory_order_release);
    }

    PULSE_LOG_WARN("risk", "Trading halted manually (reason={})",
                   static_cast<int>(reason));
}

void DrawdownGuard::restoreHalt(ErrorCode reason, std::int64_t halted_at_s)
{
    // A persisted latch must never be downgraded to unhalted: Ok is not a
    // halt reason, so fall back to the drawdown reason (fail-closed).
    const ErrorCode effective =
        (ErrorCode::Ok != reason) ? reason : ErrorCode::DrawdownLimitHit;
    const std::int64_t stamp = std::max<std::int64_t>(0, halted_at_s);

    m_halted.store(true, std::memory_order_release);
    m_haltReason.store(effective, std::memory_order_release);
    m_haltedAtS.store(stamp, std::memory_order_release);

    PULSE_LOG_WARN("risk",
        "Restored persisted halt latch (reason={}, halted_at_s={})",
        static_cast<int>(effective), stamp);
}

std::int64_t DrawdownGuard::haltedAtS() const noexcept
{
    return m_haltedAtS.load(std::memory_order_acquire);
}

} // namespace pulse::risk
