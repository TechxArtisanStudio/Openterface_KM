"""Layer D — tunnel data path integrity.

Sizes are chosen around the fragment boundary (235 B per fragment) and around
the segment boundary at both MSS values, because those are the two places the
device has historically lost or duplicated bytes:

  1 B       smallest payload that must not be swallowed by reassembly
  235 B     exactly one fragment
  236 B     first size that needs two fragments
  1 023 B   just under the 1 024 B reassembly message
  1 476 B   3 x 492; at a 536 B peer MSS it is 3 segments, the shape that
            reproduced the silent upload drop (commit 0095ab7)
  4 096 B   multi-segment both ways
"""
from __future__ import annotations

import pytest

from benchkit import echo_roundtrip, pattern

pytestmark = [pytest.mark.ble]

SIZES = [1, 235, 236, 1023, 1476, 4096]


@pytest.mark.parametrize("size", SIZES)
async def test_echo_integrity(ble, tunnel, size):
    """Every byte comes back, in order, unchanged."""
    payload = pattern(size)
    got, elapsed = await echo_roundtrip(ble.client, tunnel, payload)
    assert len(got) == size, f"{size} B sent, {len(got)} B echoed"
    assert got == payload, f"{size} B payload corrupted"
    assert elapsed < 20.0, f"{size} B took {elapsed:.1f} s"


async def test_sequential_tunnels(ble, bench, tunnel):
    """Tunnels are opened and closed repeatedly without leaking slots."""
    from benchkit import ECHO_BANNER, open_echo

    for round_no in range(3):
        payload = pattern(512)
        got, _ = await echo_roundtrip(ble.client, tunnel, payload)
        assert got == payload, f"round {round_no}: corrupted"

        conn, banner = await open_echo(ble.client, bench.target, bench.echo_port)
        try:
            assert ECHO_BANNER in banner
            got, _ = await echo_roundtrip(ble.client, conn, payload)
            assert got == payload, f"round {round_no}: second tunnel corrupted"
        finally:
            await ble.client.close_tunnel(conn, force=True)


async def test_close_releases_the_slot(ble, bench):
    """After DISCONNECT the snapshot shows no active slot for that tunnel."""
    from benchkit import open_echo

    conn, _ = await open_echo(ble.client, bench.target, bench.echo_port)
    active_before = [s for s in await ble.diag.slots() if s["active"]]
    assert active_before, "0x12 shows no active slot while a tunnel is open"

    await ble.client.close_tunnel(conn, force=True)
    await ble.diag.sub(0x12)  # let the state settle

    active_after = [s for s in await ble.diag.slots() if s["active"]]
    assert not active_after, f"slot still active after close: {active_after}"


async def test_send_after_close_does_not_wedge(ble, bench, tunnel):
    """A write to a closed tunnel is dropped, and the link stays usable."""
    from benchkit import open_echo

    await ble.client.close_tunnel(tunnel, force=True)
    try:
        await ble.client.send_data(tunnel, pattern(300))
    except Exception:  # noqa: BLE001 - raising here is acceptable behaviour
        pass

    conn, banner = await open_echo(ble.client, bench.target, bench.echo_port)
    try:
        assert banner, "link wedged after writing to a closed tunnel"
        got, _ = await echo_roundtrip(ble.client, conn, pattern(256))
        assert got == pattern(256)
    finally:
        await ble.client.close_tunnel(conn, force=True)


@pytest.mark.slow
async def test_16k_echo(ble, tunnel):
    """16 KiB round trip: the size the window measurements are quoted at."""
    payload = pattern(16384)
    got, elapsed = await echo_roundtrip(ble.client, tunnel, payload, timeout=60.0)
    assert len(got) == 16384, f"got {len(got)} of 16384 B"
    assert got == payload, "16 KiB payload corrupted"
    assert elapsed < 30.0, f"16 KiB took {elapsed:.1f} s (baseline 6.3-6.9 s)"
