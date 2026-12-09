"""Receive-only desktop client for the pulseTrader market-data feed.

The package implements DATA IPC PROTOCOL v1: a newline-delimited JSON-RPC
2.0 stream over a loopback TCP socket. It intentionally contains no login,
no exchange credentials and no order-placement code.
"""

__version__ = "0.1.0"
