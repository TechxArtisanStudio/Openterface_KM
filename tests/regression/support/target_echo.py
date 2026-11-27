#!/usr/bin/env python3
"""TCP echo server for the bench target (Windows, stdlib only).

Started by `tests/regression/conftest.py` over ssh; runs hidden. Behaviour is
fixed on purpose:

  * a banner line first, so a tunnel test can tell "connected" from "connected
    to something else";
  * 512 B writes, because that is the segment size the 2026-11-27 window
    measurements were taken against — the firmware prices the receive window
    per segment and cannot see a sender that writes less than its MSS
    (docs/ble-eth-receive-window.md §5, §7). Changing the chunk size changes
    `0x16 chunks_out` and invalidates those baselines.

Usage: python target_echo.py [port] [chunk]
"""
import socket
import sys
import threading

BANNER = b"OPENTERFACE-BLE-ETH-TUNNEL-ECHO-OK\n"
DEFAULT_PORT = 9000
DEFAULT_CHUNK = 512


def serve(conn, chunk):
    with conn:
        # Nagle would hold each 512 B write until the previous one is ACKed,
        # which caps an echo at one chunk per RTT (~0.3 MB/s through this
        # bridge) and makes the throughput floor unreachable for reasons that
        # have nothing to do with the firmware. NODELAY keeps the segment size
        # at 512 B — the pattern the window measurements were taken against —
        # while removing that artificial serialisation.
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        conn.sendall(BANNER)
        while True:
            data = conn.recv(chunk)
            if not data:
                return
            conn.sendall(data)


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_PORT
    chunk = int(sys.argv[2]) if len(sys.argv) > 2 else DEFAULT_CHUNK

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    # On Windows SO_REUSEADDR lets a second process bind a port that is already
    # listening, so two servers silently share the traffic; SO_EXCLUSIVEADDRUSE
    # makes the second one fail loudly, which is what a test harness wants.
    if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
    else:
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", port))
    srv.listen(16)
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=serve, args=(conn, chunk), daemon=True).start()


if __name__ == "__main__":
    main()
