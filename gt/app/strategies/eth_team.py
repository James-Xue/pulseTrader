"""ETH futures members: the gold team's rules applied to ETH_USDT.

The operator asked the ETH team to mirror the GT Python member set instead of
the C++ momentum/mean-reversion pack. These subclasses keep every rule and
indicator from the gold strategies untouched; only the identity changes:

    symbol      = "ETH_USDT"
    market_type = "futures"

The contract unit is ETH_USDT's 0.01 ETH per contract, so the team config
carries integer contract counts and the leader's futures branch skips the CFD
0.01-lot grid and the exchange-native sl/tp fields. The rules still compute
their structural stop/target levels; futures exits are the strategies' own
software exits plus the paper venue's catastrophe stop.
"""

from .xau_15m_trend import Xau15mTrend
from .xau_bouncy import XauBouncy
from .xau_bouncy_v2 import XauBouncyV2
from .xau_sunny import XauSunny
from .xau_supertrend import XauSuperTrend
from .xau_supertrend_v2 import XauSuperTrendV2
from .xau_v10 import XauV10
from .xau_v13 import XauV13


class EthSuperTrend(XauSuperTrend):
    symbol = "ETH_USDT"
    market_type = "futures"


class EthSupertrendV2(XauSuperTrendV2):
    symbol = "ETH_USDT"
    market_type = "futures"


class Eth15mTrend(Xau15mTrend):
    symbol = "ETH_USDT"
    market_type = "futures"


class EthSunny(XauSunny):
    symbol = "ETH_USDT"
    market_type = "futures"


class EthBouncy(XauBouncy):
    symbol = "ETH_USDT"
    market_type = "futures"


class EthBouncyV2(XauBouncyV2):
    symbol = "ETH_USDT"
    market_type = "futures"


class EthV10(XauV10):
    symbol = "ETH_USDT"
    market_type = "futures"


class EthV13(XauV13):
    symbol = "ETH_USDT"
    market_type = "futures"
