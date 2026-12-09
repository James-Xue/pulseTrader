"""Headless trader team: a leader that allocates capital to member traders.

See ``docs/trader-team.md``. The package is deliberately transport-free:
members produce :class:`~app.team.model.Intent` objects, the leader turns them
into control-socket calls through the runner's ``RunContext``.
"""

from .model import (
    GuardConfig,
    Intent,
    MemberConfig,
    TeamConfig,
    TeamConfigError,
)

__all__ = [
    "GuardConfig",
    "Intent",
    "MemberConfig",
    "TeamConfig",
    "TeamConfigError",
]
