"""Layer F — the pre-existing comprehensive tunnel script, unchanged.

`tests/test_tunnel_full.py` predates this suite and covers layers A-D of the
BLE-ETH tunnel in one pass (PING boundary sweep, per-fragment boundaries, ICMP
through the target, TCP tunnel, reconnect cycles, garbage injection). Rather
than re-implement it in pytest and end up with two sources of truth, the suite
runs it as a subprocess and reports its exit code.

It is slow (a minute or more, several reconnects) and marked accordingly:
`python tests/run_regression.py --with-legacy`.

A failure here is not a duplicate of anything else in this folder: the pytest
layers assert *invariants* (window arithmetic, counters), this one asserts the
*behaviour* the project has kept working since 2026-11-24.

Two couplings are why it takes fixtures rather than just `bench`:

  * `echo_server` — the script's TCP checks connect to `<target>:<port>`, so the
    listener has to be up or two checks fail with `CONNECT timed out`, which
    looks like a tunnel regression and is not;
  * `ble` — only one connection to the peripheral can exist, so the session
    client is parked for the duration and re-established afterwards. Without
    this the script connects only because it happens to run first
    alphabetically, which is not a property worth depending on.
"""
from __future__ import annotations

import asyncio
import pathlib
import subprocess
import sys

import pytest

pytestmark = [pytest.mark.ble, pytest.mark.full, pytest.mark.slow]

TIMEOUT_S = 900


def _repo() -> pathlib.Path:
    return pathlib.Path(__file__).resolve().parents[2]


async def test_legacy_tunnel_suite(ble, bench, echo_server):
    cmd = [
        sys.executable,
        str(_repo() / "tests" / "test_tunnel_full.py"),
        "--target", bench.target,
        "--port", str(bench.echo_port),
        "--device-name", bench.ble_name,
    ]
    if bench.ble_addr:
        cmd += ["--ble-addr", bench.ble_addr]

    await ble.client.disconnect()
    try:
        # Out of the loop: the script runs for minutes and must not stall the
        # event loop the BLE stack lives on.
        proc = await asyncio.to_thread(
            subprocess.run, cmd, capture_output=True, text=True, timeout=TIMEOUT_S
        )
    finally:
        await ble.client.connect()

    tail = "\n".join((proc.stdout or "").splitlines()[-40:])
    assert proc.returncode == 0, (
        f"test_tunnel_full.py exited {proc.returncode}\n--- tail ---\n{tail}\n"
        f"--- stderr ---\n{(proc.stderr or '')[-2000:]}"
    )
