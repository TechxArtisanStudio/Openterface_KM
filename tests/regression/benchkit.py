"""Shared helpers for the regression suite (no pytest dependency).

Imported by `conftest.py` and by the test modules. Kept separate from conftest
so a test can call `pattern()` / `window_for_free_chunks()` without importing
pytest internals.
"""
from __future__ import annotations

import asyncio
import socket
import subprocess
import time

ECHO_BANNER = b"OPENTERFACE-BLE-ETH-TUNNEL-ECHO-OK"

# Per-slot stride of the 0x33/0x12 connection snapshot (ble_eth_protocol.c).
SNAP_SLOT = 16

# The window formula's two constants: payload per fragment and the number of
# TX slots the data path may promise (16 - 2 reserved).
FRAG_DATA = 235
DATA_SLOTS = 14
TCP_MSS = 1460
DEFAULT_MSS = 536


def ch9329(cmd: int, payload: bytes = b"", addr: int = 0) -> bytes:
    frame = bytes([0x57, 0xAB, addr, cmd, len(payload)]) + payload
    return frame + bytes([sum(frame) & 0xFF])


def pattern(size: int) -> bytes:
    """Deterministic non-constant pattern: a fill would hide reordering."""
    return bytes((i * 7 + 13) & 0xFF for i in range(size))


def window_for_free_chunks(free_chunks: int, seg_size: int) -> int:
    """Independent re-derivation of the firmware's `win_for_free_chunks()`.

    Deliberately a second implementation: the assertions compare the firmware's
    reported (free_now, win_now) pair against this arithmetic, so a change that
    updates one branch of the formula and not the other is caught.
    """
    if seg_size <= 0:
        seg_size = DEFAULT_MSS
    seg_size = min(seg_size, TCP_MSS)
    frags_per_seg = -(-seg_size // FRAG_DATA)
    full, rem = divmod(free_chunks, frags_per_seg)
    return full * seg_size + rem * FRAG_DATA


def seg_cost(window: int, seg_size: int) -> int:
    """Fragments a window of `window` bytes occupies at `seg_size` segments."""
    frags_per_seg = -(-seg_size // FRAG_DATA)
    full, rem = divmod(window, seg_size)
    return full * frags_per_seg + (-(-rem // FRAG_DATA) if rem else 0)


def ssh_run(dest: str, command: str, timeout: float = 30.0) -> str:
    """Run a command on the target; '' on failure."""
    try:
        proc = subprocess.run(
            ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=6",
             "-o", "StrictHostKeyChecking=no", dest, command],
            capture_output=True, timeout=timeout,
        )
    except (subprocess.TimeoutExpired, OSError):
        return ""
    out = proc.stdout.decode("utf-8", "replace")
    if proc.returncode != 0 and not out:
        out = proc.stderr.decode("utf-8", "replace")
    return out


def port_open(host: str, port: int, timeout: float = 1.0) -> bool:
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True
    except OSError:
        return False


def wait_port(host: str, port: int, timeout: float = 10.0) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if port_open(host, port, timeout=0.5):
            return True
        time.sleep(0.3)
    return False


async def recv_at_least(client, conn: int, size: int, timeout: float = 20.0) -> bytes:
    """Accumulate tunnel bytes until `size` arrive or the deadline passes."""
    got = bytearray()
    deadline = time.time() + timeout
    while len(got) < size and time.time() < deadline:
        try:
            got.extend(await client.recv_data(
                conn, timeout=max(0.2, deadline - time.time())))
        except (asyncio.TimeoutError, TimeoutError):
            break
    return bytes(got)


async def open_echo(client, host: str, port: int, timeout: float = 20.0):
    """Open a tunnel to the echo server and consume its banner."""
    conn = await client.open_tunnel(host, port, timeout=timeout)
    banner = await recv_at_least(client, conn, len(ECHO_BANNER), timeout=8.0)
    return conn, banner


async def echo_roundtrip(client, conn: int, payload: bytes,
                         timeout: float = 25.0):
    """Send `payload`; return (echoed bytes, seconds).

    The clock starts after the send returns, so the number is the device's
    turnaround rather than the host's own BLE write time.
    """
    loop = asyncio.get_running_loop()
    await client.send_data(conn, payload)
    started = loop.time()
    got = await recv_at_least(client, conn, len(payload), timeout=timeout)
    return got, loop.time() - started
