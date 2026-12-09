"""Per-member capital reservation for the trader team.

The engine has ONE account; this ledger is the team's internal allocation. It
never changes what pulseTrader allows — the engine's account-level gates stay
authoritative — it only keeps members from eating each other's budget.

Model:

    used(member) = actual_notional(member) + pending_reservations(member)

* ``actual`` is rebuilt from the engine's position snapshot on every poll.
* ``pending`` covers the window between "order submitted" and "position
  visible", and is dropped when the position appears (matched by
  ``client_order_id``) or when it expires (the order never filled).

Nothing here does I/O, so it is fully unit-testable.
"""

from __future__ import annotations

from dataclasses import dataclass, field

from .model import TeamConfig

#: A reservation older than this is assumed dead (order rejected/lost).
RESERVATION_TTL_MS = 120_000


@dataclass
class MemberUsage:
    budget_usdt: float
    actual_usdt: float = 0.0
    pending_usdt: float = 0.0
    realized_hint_usdt: float = 0.0  # populated by the leader from the ledger
    rejections: int = 0
    last_rejection: str = ""

    @property
    def used_usdt(self) -> float:
        return self.actual_usdt + self.pending_usdt

    @property
    def free_usdt(self) -> float:
        return max(0.0, self.budget_usdt - self.used_usdt)


@dataclass
class _Reservation:
    member: str
    notional_usdt: float
    created_ms: int


class BudgetLedger:
    """Tracks each member's budget, usage and rejections."""

    def __init__(self, config: TeamConfig) -> None:
        self._config = config
        self._usage: dict[str, MemberUsage] = {
            member.name: MemberUsage(budget_usdt=config.member_budget(member))
            for member in config.members
        }
        self._reservations: dict[str, _Reservation] = {}

    # ------------------------------------------------------------------
    # Queries
    # ------------------------------------------------------------------

    def budget(self, member: str) -> float:
        return self._usage[member].budget_usdt

    def free(self, member: str) -> float:
        return self._usage[member].free_usdt

    def can_reserve(self, member: str, notional_usdt: float) -> bool:
        return self._usage[member].free_usdt + 1e-9 >= notional_usdt

    def usage(self) -> dict[str, dict[str, float]]:
        return {
            name: {
                "budget_usdt": u.budget_usdt,
                "actual_usdt": u.actual_usdt,
                "pending_usdt": u.pending_usdt,
                "used_usdt": u.used_usdt,
                "free_usdt": u.free_usdt,
                "rejections": float(u.rejections),
                "last_rejection": u.last_rejection,
            }
            for name, u in self._usage.items()
        }

    # ------------------------------------------------------------------
    # Mutations
    # ------------------------------------------------------------------

    def reserve(
        self, member: str, notional_usdt: float, client_order_id: str, now_ms: int
    ) -> None:
        """Record a submitted order's notional until the fill is visible."""
        self._reservations[client_order_id] = _Reservation(
            member=member, notional_usdt=notional_usdt, created_ms=now_ms
        )
        self._usage[member].pending_usdt += notional_usdt

    def release(self, client_order_id: str) -> None:
        """Drop a reservation (order rejected, cancelled, or already filled)."""
        reservation = self._reservations.pop(client_order_id, None)
        if reservation is None:
            return
        usage = self._usage[reservation.member]
        usage.pending_usdt = max(0.0, usage.pending_usdt - reservation.notional_usdt)

    def reconcile(
        self,
        actual_notional: dict[str, float],
        live_order_ids: set[str],
        now_ms: int,
    ) -> None:
        """Rebuild actual usage from positions and expire dead reservations.

        Parameters:
            actual_notional — {member_name: open notional in USDT}
            live_order_ids  — client_order_ids that still exist as positions
            now_ms          — caller clock, used for the reservation TTL
        """
        # 1. Drop reservations whose order became a visible position.
        for cid in list(self._reservations):
            if cid in live_order_ids:
                self.release(cid)

        # 2. Expire reservations that never produced a position.
        for cid, reservation in list(self._reservations.items()):
            if now_ms - reservation.created_ms > RESERVATION_TTL_MS:
                self.release(cid)

        # 3. Actual usage is authoritative for everything else.
        for name, usage in self._usage.items():
            usage.actual_usdt = max(0.0, actual_notional.get(name, 0.0))

    def note_rejection(self, member: str, reason: str) -> None:
        usage = self._usage[member]
        usage.rejections += 1
        usage.last_rejection = reason
