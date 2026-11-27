"""Layer E — MSS and receive-window invariants.

These are the assertions that would have caught both 2026-11-27 bugs, and they
are the reason this suite exists in this shape:

  * the device advertised MSS 1460 but the first fix forgot to read the peer's
    MSS, so a 536-byte peer was answered with 1460-byte segments (`eaf6516`);
  * the receive window was priced per 1460-byte segment whatever the peer sent,
    so 14 TX slots were promised as 2 920 B — 17 fragments of 536-byte segments,
    which is an intermittent `0x16 push_fail` (`0095ab7`);
  * a segment that found the NCM endpoint busy was dropped silently, because
    `local_seq` only advanced for queued frames (`0095ab7`).

Everything here reads the device's own counters over `0x33`, so it needs no
packet capture and no host-side model of the connection.
"""
from __future__ import annotations

from dataclasses import dataclass

import pytest
import pytest_asyncio

from benchkit import (
    DATA_SLOTS,
    DEFAULT_MSS,
    TCP_MSS,
    echo_roundtrip,
    open_echo,
    pattern,
    seg_cost,
    window_for_free_chunks,
)

pytestmark = [pytest.mark.ble]

TRANSFER_SIZE = 16384


@dataclass
class Measured:
    payload: bytes
    echo: bytes
    elapsed: float
    mss: int
    tx: dict
    window: dict
    uplink: dict


ESTABLISHED = 3


def _active_slot(slots: list[dict]) -> dict:
    """The one ESTABLISHED slot.

    Filtered on state, not just `active`: two slots exist and a connect that is
    still retrying (state 2, SYN_SENT) is `active` too, so a suite run that had
    a refused connect earlier would otherwise compare two slots and fail with a
    message about slots instead of about the MSS.
    """
    live = [s for s in slots if s["active"] and s["state"] == ESTABLISHED]
    assert len(live) == 1, f"expected exactly one established slot, got {slots}"
    return live[0]


def _peer_mss(slots: list[dict]) -> int:
    mss = _active_slot(slots)["mss"]
    assert DEFAULT_MSS <= mss <= TCP_MSS, f"implausible MSS in snapshot: {mss}"
    return mss


@pytest_asyncio.fixture(scope="module", loop_scope="session")
async def measured(ble, bench, echo_server) -> Measured:
    """One 16 KiB round trip with the counters zeroed immediately before it.

    Cached for the module because the transfer takes ~7 s and every assertion
    below reads a different counter out of the same run. The loop scope must
    follow `pytest.ini` (session) — a fixture parked on another loop cannot
    receive the `0x33` replies it asks for.
    """
    conn, banner = await open_echo(ble.client, bench.target, bench.echo_port)
    assert banner, "no echo banner"

    slots = await ble.diag.slots()
    mss = _peer_mss(slots)

    # Reset *after* the handshake: the SYN/ACK adverts are priced at our own
    # MSS and would otherwise set win_max before the peer's MSS is known.
    await ble.diag.reset()

    payload = pattern(TRANSFER_SIZE)
    echo, elapsed = await echo_roundtrip(ble.client, conn, payload, timeout=60.0)

    result = Measured(
        payload=payload,
        echo=echo,
        elapsed=elapsed,
        mss=mss,
        tx=await ble.diag.tx(),
        window=await ble.diag.window(),
        uplink=await ble.diag.uplink(),
    )
    await ble.client.close_tunnel(conn)
    return result


async def test_snapshot_reports_the_peer_mss(ble, tunnel, bench):
    """`0x12` slot [14] carries the MSS taken from the SYN-ACK (never 0)."""
    mss = _peer_mss(await ble.diag.slots())
    if bench.expect_mss:
        assert mss == bench.expect_mss, (
            f"snapshot says MSS {mss}, expected {bench.expect_mss}: the SYN-ACK "
            f"option list was not parsed (NOP/SACK/timestamp ahead of the MSS?)"
        )


async def test_transfer_is_intact(measured):
    """The measured 16 KiB round trip is byte-exact."""
    assert len(measured.echo) == TRANSFER_SIZE, (
        f"{len(measured.echo)} of {TRANSFER_SIZE} B came back: a segment was "
        f"dropped without the peer noticing"
    )
    assert measured.echo == measured.payload


async def test_window_peak_prices_the_whole_queue(measured):
    """`win_max` is what all 14 slots buy at the peer's MSS, not at ours.

    At a 1 460 B peer that is exactly 2 x MSS (the "two segments" shorthand in
    the docs); at 536 it is 2 614 B, i.e. four segments and two fragments. The
    bug was advertising 2 x *our* 1 460 for both.
    """
    expect = window_for_free_chunks(DATA_SLOTS, measured.mss)
    assert measured.window["win_max"] == expect, (
        f"win_max={measured.window['win_max']}, expected {expect} "
        f"({DATA_SLOTS} chunks at MSS {measured.mss})"
    )
    if measured.mss == TCP_MSS:
        assert expect == 2 * measured.mss


async def test_window_never_over_commits(measured):
    """The largest advertised window must fit the 14 data slots."""
    win = measured.window["win_max"]
    cost = seg_cost(win, measured.mss)
    assert cost <= DATA_SLOTS, (
        f"{win} B of {measured.mss}-byte segments costs {cost} fragments, "
        f"the queue holds {DATA_SLOTS}: the window over-commits"
    )


async def test_window_obeys_the_formula(measured):
    """The reported (free_now, win_now) pair re-derives exactly."""
    win = measured.window
    expect = window_for_free_chunks(win["free_now"], measured.mss)
    assert win["win_now"] == expect, (
        f"advertised {win['win_now']} B with {win['free_now']} free chunks at "
        f"MSS {measured.mss}, formula says {expect}"
    )
    assert win["win_min"] <= win["win_now"] <= win["win_max"]


async def test_no_packet_was_dropped_or_refused(measured):
    """`0x16 push_fail` and the `0x1A` drop counter stay at zero."""
    assert measured.tx["push_fail"] == 0, (
        f"push_fail={measured.tx['push_fail']}: a fragment was refused, so the "
        f"window promised more than the queue could hold"
    )
    assert measured.uplink.get("drop", 0) == 0, (
        f"uplink drop={measured.uplink['drop']}: a segment was abandoned because "
        f"the NCM endpoint stayed busy"
    )
    assert measured.tx["fill_max"] <= DATA_SLOTS


async def test_counters_advanced(measured):
    """Sanity: the transfer actually went through the instrumented path."""
    assert measured.tx["chunks_out"] > 0
    assert measured.window["adverts"] > 0
    assert measured.tx["push_calls"] > 0


async def test_uplink_boundary_size_is_not_truncated(ble, tunnel):
    """3 x MSS in one send: the size that reproduced the silent drop.

    1 476 B at a 536 B peer is three segments in a single `0x10` frame run; the
    second and third used to hit a busy NCM ring and vanish while `local_seq`
    stood still, so the peer saw a contiguous 1 072 B stream.
    """
    mss = _peer_mss(await ble.diag.slots())
    size = 3 * mss
    before = await ble.diag.uplink()

    payload = pattern(size)
    echo, _ = await echo_roundtrip(ble.client, tunnel, payload, timeout=25.0)
    after = await ble.diag.uplink()

    assert len(echo) == size, f"{size} B sent, {len(echo)} B echoed"
    assert echo == payload
    assert after.get("drop", 0) == before.get("drop", 0), (
        "the uplink drop counter advanced: a segment was abandoned"
    )
