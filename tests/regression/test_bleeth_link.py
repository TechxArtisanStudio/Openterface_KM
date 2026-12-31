"""Layer A — BLE link and control channel.

What this asserts: the board answers on the rawpass characteristic, reports a
sane capability block, and survives repeated connect/disconnect cycles. The
tunnel data path is `test_bleeth_tunnel.py`; the MSS/window invariants are
`test_bleeth_mss_window.py`.
"""
from __future__ import annotations

import asyncio

import pytest

from tools.ble_eth_tunnel import BleEthClient

from benchkit import port_open

pytestmark = [pytest.mark.ble]

# 5 x 10 s of SYN retries, one tick per second, before the board reports TIMEOUT
# and frees the slot (BLE_ETH_SYN_MAX_RETRIES x BLE_ETH_SYN_RETRY_TICKS).
SYN_WINDOW_S = 50.0


async def test_control_channel_answers(ble):
    """GET_INFO (0x01) comes back as 0x81 with a correct checksum."""
    info = await ble.diag.info()
    assert info, "no GET_INFO response on the write characteristic (checksum or response byte wrong)"
    raw = bytes.fromhex(info["raw"])
    assert len(raw) >= 4, f"short INFO payload: {info['raw']}"
    assert raw[0] != 0, "firmware version reads 0"


async def test_client_info_roundtrip(ble):
    """The high-level client's own INFO path works (separate from 0x33)."""
    info = await ble.client.get_info()
    assert info, "BleEthClient.get_info() returned nothing"
    assert isinstance(info, dict)


async def test_no_stale_connection_slots(ble):
    """With no tunnel open, every connection slot is inactive."""
    slots = await ble.diag.slots()
    assert slots, "0x12 returned no slots (stale firmware?)"
    active = [s for s in slots if s["active"]]
    assert not active, f"slots left open: {active}"


@pytest.mark.slow
async def test_reconnect_cycles(ble, bench):
    """Three full connect/disconnect cycles in a row.

    Advertising is paused while a connection is up, so this also covers the
    resume path: a board that fails here cannot be reconnected without a power
    cycle. A second connection to the same peripheral is impossible, so the
    shared session client is parked first and re-established at the end — with
    the *same* object, which also covers `connect()` being called on a client
    that has been disconnected before (`_bleak_client` is rebuilt and the
    notification hook re-registered).
    """
    await ble.client.disconnect()
    await asyncio.sleep(1.0)

    try:
        for cycle in range(3):
            client = BleEthClient(
                device_name=bench.ble_name, ble_address=bench.ble_addr
            )
            try:
                await client.connect()
                info = await client.get_info()
                assert info, f"cycle {cycle}: connected but INFO is empty"
            finally:
                try:
                    await client.disconnect()
                except Exception:  # noqa: BLE001
                    pass
            await asyncio.sleep(1.0)
    finally:
        await ble.client.connect()

    assert await ble.client.get_info(), "shared client did not come back"


@pytest.mark.slow
async def test_unanswered_connect_times_out_and_frees_the_slot(ble, bench):
    """A CONNECT nobody answers must fail, and must not hold the slot forever.

    Two things are asserted, because only the pair is useful: the client reports
    the failure instead of hanging, and the board gives the slot back.

    The slot is *not* released immediately, and that is the documented
    behaviour rather than a bug: with no answer, the board walks its SYN window
    (`BLE_ETH_SYN_MAX_RETRIES` 5 x `BLE_ETH_SYN_RETRY_TICKS` 10 s, one tick per
    second) before it reports TIMEOUT and clears `active`. Since
    `BLE_ETH_MAX_CONNECTIONS` is 2, an unanswered connect makes the next one
    fail with `0xE7 CONN_FULL` for the rest of that window — which is why this
    test is `slow`, and why it is the only place in the suite that opens a
    tunnel it knows nobody will answer.

    Bench note: the target here drops the SYN instead of resetting it (Windows
    firewall, even with an allow rule for an unbound port), so the `was_connecting`
    branch of the RST handler is not reachable from this bench. The assertion is
    therefore on the retry path, not on the RST path.
    """
    port = bench.refuse_port
    assert not port_open(bench.target, port, timeout=1.0), (
        f"{bench.target}:{port} has a listener; pick another with KM_REFUSE_PORT"
    )

    with pytest.raises((ConnectionError, TimeoutError, asyncio.TimeoutError)):
        await ble.client.open_tunnel(bench.target, port, timeout=8.0)

    loop = asyncio.get_running_loop()
    started = loop.time()
    deadline = started + SYN_WINDOW_S + 15.0
    active: list[dict] = []
    while loop.time() < deadline:
        active = [s for s in await ble.diag.slots() if s["active"]]
        if not active:
            break
        await asyncio.sleep(2.0)

    assert not active, (
        f"slot still held {loop.time() - started:.0f} s after an unanswered "
        f"connect: {active} — the SYN timeout no longer releases it, and with "
        f"only two slots the board would answer 0xE7 to everything"
    )
    # The link itself must still be usable.
    assert await ble.diag.info()
