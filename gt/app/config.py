"""Client configuration and command-line endpoint parsing."""

from __future__ import annotations

from dataclasses import dataclass

DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 8090
DEFAULT_SERVER = f"{DEFAULT_HOST}:{DEFAULT_PORT}"

DEFAULT_CLIENT_ID = "trader-01"
DEFAULT_STRATEGY = "default"

#: The client pings every 5 s; the server drops a session after 15 s of
#: silence, so three pings may be missed before the connection is reaped.
DEFAULT_PING_INTERVAL_MS = 5_000

#: Reconnect delay after a disconnect, a refused connection, or a protocol
#: error. The server treats every reconnect as a fresh session.
DEFAULT_RECONNECT_INTERVAL_MS = 2_000


def _parse_port(text: str) -> int:
    """Parse a TCP port in the range 1..65535."""
    try:
        port = int(text, 10)
    except (TypeError, ValueError) as exc:
        raise ValueError(f"invalid port: {text!r}") from exc
    if not 1 <= port <= 65_535:
        raise ValueError(f"port out of range: {port}")
    return port


def parse_server(value: str, default_port: int = DEFAULT_PORT) -> tuple[str, int]:
    """Parse ``HOST:PORT`` (or ``HOST``) into a ``(host, port)`` tuple.

    Loopback operation is assumed by the protocol, so plain IPv4/hostnames
    and bracketed IPv6 literals are supported; an unbracketed IPv6 literal
    is rejected because its port would be ambiguous.
    """
    if not isinstance(value, str):
        raise ValueError("server address must be a string")

    text = value.strip()
    if not text:
        raise ValueError("server address must not be empty")

    if text.startswith("["):
        # Bracketed IPv6, for example [::1]:8090.
        closing = text.find("]")
        if closing < 0:
            raise ValueError("missing ']' in IPv6 address")
        host = text[1:closing]
        remainder = text[closing + 1 :]
        if not remainder:
            port = default_port
        elif remainder.startswith(":"):
            port = _parse_port(remainder[1:])
        else:
            raise ValueError("unexpected text after IPv6 address")
    else:
        if text.count(":") > 1:
            raise ValueError("IPv6 addresses must be bracketed, e.g. [::1]:8090")
        if ":" in text:
            host, port_text = text.rsplit(":", 1)
            port = _parse_port(port_text)
        else:
            host = text
            port = default_port

    host = host.strip()
    if not host:
        raise ValueError("host must not be empty")
    return host, port


@dataclass(frozen=True, slots=True)
class ClientConfig:
    """Immutable runtime configuration for :class:`app.ipc_client.IpcClient`."""

    host: str = DEFAULT_HOST
    port: int = DEFAULT_PORT
    client_id: str = DEFAULT_CLIENT_ID
    strategy: str = DEFAULT_STRATEGY
    ping_interval_ms: int = DEFAULT_PING_INTERVAL_MS
    reconnect_interval_ms: int = DEFAULT_RECONNECT_INTERVAL_MS

    def __post_init__(self) -> None:
        if not isinstance(self.host, str) or not self.host.strip():
            raise ValueError("host must be a non-empty string")
        if isinstance(self.port, bool) or not isinstance(self.port, int):
            raise ValueError("port must be an integer")
        if not 1 <= self.port <= 65_535:
            raise ValueError(f"port out of range: {self.port}")
        if not isinstance(self.client_id, str) or not self.client_id:
            raise ValueError("client_id must be a non-empty string")
        if not isinstance(self.strategy, str) or not self.strategy:
            raise ValueError("strategy must be a non-empty string")
        if self.ping_interval_ms <= 0:
            raise ValueError("ping_interval_ms must be positive")
        if self.reconnect_interval_ms <= 0:
            raise ValueError("reconnect_interval_ms must be positive")

    @property
    def endpoint(self) -> str:
        """``host:port`` rendering used in the UI and log lines."""
        return f"{self.host}:{self.port}"
