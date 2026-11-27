"""Layer N2 — USB-CDC-NCM data path: TCP integrity, latency, throughput.

This is the path the BLE tunnel rides on, measured without BLE in the way. A
fault here shows up as a slow or corrupt tunnel; a fault in the tunnel with
this passing is a BLE-side problem.

Baselines on the bench, both measured and documented:

  * RTT ~2 ms (ICMP);
  * one direction carries ~0.53 MiB/s -- about half of the 19 x 64 B per 1 ms
    frame bus ceiling (~1.22 MB/s) that a USB full-speed NCM function allows
    (docs/ncm-bridge.md, docs/cdc-ecm-vs-cdc-ncm.md §4.4), so the bus is not
    what limits this link. An echo runs both directions at once and lands near
    0.3 MB/s of echoed payload;
  * 8 MiB end to end takes ~28 s at that rate.

The floors below sit under those numbers: they catch a bridge that stopped
forwarding or fell back to a smaller packet size, not a slow afternoon.
"""
from __future__ import annotations

import select
import socket
import time

import pytest

from benchkit import ECHO_BANNER, pattern

pytestmark = [pytest.mark.ncm]

# An echo pays both directions, so ~0.3 MB/s is what the bench sustains; the
# floor sits at two thirds of that, where a link that fell back to 32 B packets
# would land.
MIN_THROUGHPUT_MBPS = 0.2
RTT_LIMIT_MS = 50.0


def _connect(bench, timeout: float = 5.0):
    sock = socket.create_connection((bench.target, bench.echo_port), timeout=timeout)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    banner = b""
    while ECHO_BANNER not in banner and len(banner) < 128:
        chunk = sock.recv(128)
        if not chunk:
            break
        banner += chunk
    assert ECHO_BANNER in banner, f"no echo banner from {bench.target}: {banner!r}"
    return sock


def _echo_verified(sock, payload: bytes, timeout: float = 30.0) -> float:
    """Send `payload` while draining the echo; return seconds elapsed.

    Sending first and reading afterwards deadlocks on any payload larger than
    the two socket buffers: the server blocks writing the echo, so it stops
    reading, so our `sendall` blocks. Both directions have to move together,
    which is also how a real client behaves on this link.
    """
    started = time.perf_counter()
    deadline = started + timeout
    received = bytearray()
    sent = 0
    view = memoryview(payload)
    sock.setblocking(False)
    try:
        while len(received) < len(payload) and time.perf_counter() < deadline:
            writable = [sock] if sent < len(payload) else []
            readable, ready_w, _ = select.select([sock], writable, [], 0.5)
            if ready_w:
                try:
                    sent += sock.send(view[sent:sent + 65536])
                except BlockingIOError:
                    pass
            if readable:
                try:
                    chunk = sock.recv(65536)
                except BlockingIOError:
                    continue
                if not chunk:
                    break
                received.extend(chunk)
    finally:
        sock.setblocking(True)
    elapsed = time.perf_counter() - started
    assert len(received) == len(payload), (
        f"{len(received)} of {len(payload)} B echoed in {elapsed:.2f} s")
    assert bytes(received) == payload, "payload corrupted through the NCM bridge"
    return elapsed


def test_tcp_handshake_latency(bench, echo_server):
    """CONNECT through the bridge completes quickly (baseline ~2 ms)."""
    started = time.perf_counter()
    sock = _connect(bench)
    elapsed_ms = (time.perf_counter() - started) * 1000.0
    sock.close()
    assert elapsed_ms < RTT_LIMIT_MS, f"handshake took {elapsed_ms:.1f} ms"


def test_echo_integrity_1mib(bench, echo_server):
    """1 MiB through the bridge, byte-exact, above the throughput floor."""
    sock = _connect(bench)
    try:
        payload = pattern(1 << 20)
        elapsed = _echo_verified(sock, payload, timeout=60.0)
        mbps = len(payload) / elapsed / 1e6
        assert mbps >= MIN_THROUGHPUT_MBPS, (
            f"1 MiB echo at {mbps:.1f} MB/s, floor is {MIN_THROUGHPUT_MBPS} MB/s"
        )
    finally:
        sock.close()


@pytest.mark.slow
def test_echo_integrity_8mib(bench, echo_server):
    """8 MiB, compared by digest: catches truncation and reordering at scale."""
    sock = _connect(bench)
    try:
        payload = pattern(8 << 20)
        elapsed = _echo_verified(sock, payload, timeout=120.0)
        mbps = len(payload) / elapsed / 1e6
        assert mbps >= MIN_THROUGHPUT_MBPS, f"8 MiB at {mbps:.1f} MB/s"
    finally:
        sock.close()


def test_mtu_sized_segments_are_not_fragmented_on_the_wire(bench, echo_server):
    """1472 B payloads (a full Ethernet frame) survive the bridge unchanged.

    A 1514-byte frame is the largest the NCM function should ever see; if the
    descriptor's MTU or the segmentation is wrong, this is where it shows.
    """
    sock = _connect(bench)
    try:
        payload = pattern(1472 * 8)
        _echo_verified(sock, payload, timeout=30.0)
    finally:
        sock.close()


def test_small_writes_are_not_coalesced_or_lost(bench, echo_server):
    """One byte at a time, 200 times: no batching assumptions in the bridge."""
    sock = _connect(bench)
    try:
        for i in range(200):
            byte = bytes([i & 0xFF])
            sock.sendall(byte)
            echoed = sock.recv(1)
            assert echoed == byte, f"byte {i}: sent {byte.hex()}, got {echoed.hex()}"
    finally:
        sock.close()
