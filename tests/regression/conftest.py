"""Fixtures for the hardware regression suite (`tests/regression/`).

Everything here is bench-facing: one BLE connection per module, an echo server
on the target, and a `Diag` helper that speaks the `0x33/<sub>` diagnostic
channel. Nothing in this file touches the firmware.

Run `python tests/run_regression.py --help` for the entry point, or pytest
directly:

    ./.venv/bin/python -m pytest tests/regression -m ble -v
    KM_BLE_ADDR=1CC44426-... ./.venv/bin/python -m pytest tests/regression -m ncm -v

Environment (all optional):

    KM_BLE_ADDR      BLE address; omit to auto-detect by advertised name
    KM_BLE_NAME      advertised name to look for ("KeyMod")
    KM_TARGET        target IPv4 reached through the tunnel ("192.168.20.2")
    KM_ECHO_PORT     echo server TCP port on the target ("9000")
    KM_SSH           ssh destination for target-side checks ("admin@192.168.20.2")
    KM_EXPECT_MSS    pin the peer MSS (e.g. 536 after lowering the target MTU);
                     0 = derive it from the connection snapshot instead
    KM_NCM_IFACE     host interface on the 192.168.20.0/24 link; auto-detected
    KM_REFUSE_PORT   target port kept open in the firewall but with no listener,
                     used to exercise the board's RST-during-connect path ("9099")
"""
from __future__ import annotations

import asyncio
import os
import pathlib
import subprocess
import sys
from dataclasses import dataclass
from typing import Optional

import pytest
import pytest_asyncio

HERE = pathlib.Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
for path in (str(REPO_ROOT), str(HERE)):
    if path not in sys.path:
        sys.path.insert(0, path)

try:
    from tools.ble_eth_tunnel import BleEthClient  # noqa: E402
except Exception:  # noqa: BLE001 - no bleak on this machine (CI)
    BleEthClient = None

from benchkit import (  # noqa: E402
    ECHO_BANNER,
    SNAP_SLOT,
    ch9329,
    open_echo,
    port_open,
    ssh_run,
    wait_port,
)

from tools.ble_uuids import WRITE_UUID as TX_UUID  # noqa: E402


# ---------------------------------------------------------------- configuration


@dataclass
class Bench:
    ble_addr: Optional[str]
    ble_name: str
    target: str
    echo_port: int
    ssh: str
    expect_mss: int
    ncm_iface: Optional[str]
    refuse_port: int = 9099


def _env(key: str, default: str) -> str:
    value = os.environ.get(key)
    return value if value else default


@pytest.fixture(scope="session")
def bench() -> Bench:
    return Bench(
        ble_addr=os.environ.get("KM_BLE_ADDR") or None,
        ble_name=_env("KM_BLE_NAME", "KeyMod"),
        target=_env("KM_TARGET", "192.168.20.2"),
        echo_port=int(_env("KM_ECHO_PORT", "9000")),
        ssh=_env("KM_SSH", "admin@192.168.20.2"),
        expect_mss=int(_env("KM_EXPECT_MSS", "0")),
        ncm_iface=os.environ.get("KM_NCM_IFACE") or None,
        refuse_port=int(_env("KM_REFUSE_PORT", "9099")),
    )


# --------------------------------------------------------------- echo server


@dataclass
class EchoServer:
    host: str
    port: int
    started_by_us: bool
    pid: Optional[int] = None


def _install_target_echo(bench: Bench) -> None:
    src = HERE / "support" / "target_echo.py"
    remote = "C:/Users/admin/km_bench_echo.py"
    subprocess.run(
        ["scp", "-o", "BatchMode=yes", "-o", "ConnectTimeout=6",
         "-o", "StrictHostKeyChecking=no", str(src), f"{bench.ssh}:{remote}"],
        check=True, capture_output=True, timeout=60,
    )


def _python_on_target(bench: Bench) -> str:
    out = ssh_run(bench.ssh, "where python")
    for line in out.splitlines():
        line = line.strip()
        if line.lower().endswith("python.exe") and "WindowsApps" not in line:
            return line
    return "python"


def _firewall_open(bench: Bench, port: int) -> None:
    """Allow inbound TCP `port` on the target, idempotently.

    Without this the host sees a *timeout*, not a refusal: Windows drops the
    SYN silently, which reads like a dead bridge. The rule is named after the
    port so a leftover one is replaced rather than duplicated.
    """
    name = f"km-regression-{port}"
    ssh_run(bench.ssh, f'netsh advfirewall firewall delete rule name="{name}"')
    ssh_run(bench.ssh,
            f'netsh advfirewall firewall add rule name="{name}" dir=in '
            f'action=allow protocol=TCP localport={port}')


def _firewall_close(bench: Bench, port: int) -> None:
    ssh_run(bench.ssh,
            f'netsh advfirewall firewall delete rule name="km-regression-{port}"')


def _kill_stale_echo(bench: Bench) -> None:
    """Stop any echo server this suite started in an earlier run.

    The server is a child of an ssh session, and on Windows killing the ssh
    process does not always kill the child: left alone, several instances
    accumulate, all bound to the same port (SO_REUSEADDR on Windows allows it)
    and the bench is served by whichever one the stack picked — which is how a
    stale, pre-NODELAY server made the throughput floor unreachable.
    """
    ssh_run(bench.ssh,
            'wmic process where "name=\'python.exe\' and commandline like '
            '\'%km_bench_echo%\'" call terminate')


def _target_listener_pid(bench: Bench, port: int) -> Optional[int]:
    out = ssh_run(
        bench.ssh,
        'powershell -NoProfile -Command "'
        f"(Get-NetTCPConnection -State Listen -LocalPort {port} "
        '-ErrorAction SilentlyContinue | Select-Object -First 1 '
        '-ExpandProperty OwningProcess)"',
    )
    for token in out.split():
        if token.isdigit():
            return int(token)
    return None


def _start_target_echo(bench: Bench) -> Optional[subprocess.Popen]:
    """Run the server as a child of an ssh session we keep open.

    `Start-Process` does not survive the ssh session on Windows: the child is
    placed in a job object that is torn down when the session ends, so the
    listener appears to start and then vanishes. Keeping the ssh process alive
    ties the server's lifetime to the fixture instead, and makes teardown a
    `terminate()` rather than a pid hunt.
    """
    python = _python_on_target(bench)
    remote = "C:/Users/admin/km_bench_echo.py"
    proc = subprocess.Popen(
        ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=6",
         "-o", "StrictHostKeyChecking=no", "-T", bench.ssh,
         f'"{python}" "{remote}" {bench.echo_port}'],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if not wait_port(bench.target, bench.echo_port, timeout=10.0):
        proc.terminate()
        return None
    return proc


@pytest.fixture(scope="session")
def echo_server(bench: Bench) -> EchoServer:
    """A TCP echo server on the target, started on demand.

    The banner and the 512 B write pattern are deliberately those of the
    listener the 2026-11-27 window measurements were taken against: the
    receive window is priced per segment and cannot know that the sender
    writes less than its MSS (docs/ble-eth-receive-window.md §5, §7).
    """
    _kill_stale_echo(bench)

    if port_open(bench.target, bench.echo_port, timeout=2.0):
        # Somebody else's listener is already there: use it as-is, but say so,
        # because its write pattern decides whether the window tests are
        # exercising the 512 B case they were written for.
        yield EchoServer(bench.target, bench.echo_port, started_by_us=False)
        return

    _firewall_open(bench, bench.echo_port)
    _install_target_echo(bench)
    proc = _start_target_echo(bench)

    if not wait_port(bench.target, bench.echo_port, timeout=10.0):
        if proc:
            proc.terminate()
        pytest.skip(
            f"no echo server on {bench.target}:{bench.echo_port} and it could not "
            f"be started over ssh ({bench.ssh}); start one or set KM_ECHO_PORT"
        )
    try:
        yield EchoServer(bench.target, bench.echo_port, started_by_us=True)
    finally:
        if proc:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        _kill_stale_echo(bench)
        _firewall_close(bench, bench.echo_port)


# ------------------------------------------------------------- diagnostic link


class Diag:
    """`0x33/<sub>` diagnostic reader for the connected device.

    The notification hook must be installed *before* connect(): start_notify()
    binds the bound method at connect time, so replacing the attribute later
    captures nothing.
    """

    def __init__(self, client: BleEthClient):
        self.client = client
        self.capture = bytearray()

    def hook(self) -> None:
        original = self.client._notification_handler

        def wrapped(sender, data):
            original(sender, data)
            self.capture.extend(data)

        self.client._notification_handler = wrapped

    async def cmd(self, cmd: int, payload: bytes = b"", expect: int = 0,
                  wait: float = 0.9) -> Optional[bytes]:
        """Send one CH9329 frame; return the expected reply's payload.

        `expect` is the response command byte; 0 means `cmd | 0x80`, the byte
        the device echoes for every command it understands.
        """
        self.capture.clear()
        async with self.client._tx_lock:
            await self.client._bleak_client.write_gatt_char(
                TX_UUID, ch9329(cmd, payload), response=False
            )
        await asyncio.sleep(wait)
        buf = bytes(self.capture)
        want = expect if expect else (cmd | 0x80)
        i = 0
        while i + 6 <= len(buf):
            if buf[i] == 0x57 and buf[i + 1] == 0xAB:
                length = buf[i + 4]
                if i + 6 + length > len(buf):
                    return None
                frame = buf[i:i + 6 + length]
                if buf[i + 3] == want and (sum(frame[:-1]) & 0xFF) == frame[-1]:
                    return frame[5:5 + length]
            i += 1
        return None

    async def sub(self, sub: int, wait: float = 0.9) -> Optional[bytes]:
        """`0x33/<sub>` diagnostic read (the reply always comes back as 0xB3)."""
        return await self.cmd(0x33, bytes([sub]), expect=0xB3, wait=wait)

    async def reset(self) -> None:
        """`0x33/0x18`: zero the TCP/TX/window/uplink counters."""
        await self.sub(0x18)

    async def info(self) -> dict:
        """CH9329 GET_INFO (0x01): firmware version and capability bits."""
        p = await self.cmd(0x01, expect=0x81, wait=1.0)
        return {"raw": p.hex(), "len": len(p)} if p else {}

    async def slots(self) -> list[dict]:
        payload = await self.sub(0x12)
        if not payload:
            return []
        out = []
        for s in range(len(payload) // SNAP_SLOT):
            b = payload[s * SNAP_SLOT:(s + 1) * SNAP_SLOT]
            u16 = lambda o: b[o] | (b[o + 1] << 8)  # noqa: E731
            out.append({
                "slot": s,
                "active": bool(b[0]),
                "state": b[1],
                "lport": u16(2),
                "rport": u16(4),
                "mss": u16(14),
            })
        return out

    async def tx(self) -> dict:
        p = await self.sub(0x16)
        if not p or len(p) < 32:
            return {}
        u16 = lambda o: p[o] | (p[o + 1] << 8)  # noqa: E731
        return {
            "fill_max": p[3],
            "pump_calls": u16(4),
            "push_calls": u16(8),
            "push_fail": u16(10),
            "chunks_out": u16(12),
            "residence_max_ms": u16(18),
        }

    async def window(self) -> dict:
        p = await self.sub(0x19)
        if not p or len(p) < 24:
            return {}
        u16 = lambda o: p[o] | (p[o + 1] << 8)  # noqa: E731
        u32 = lambda o: u16(o) | (u16(o + 2) << 16)  # noqa: E731
        return {
            "flags": p[1],
            "free_now": p[3],
            "win_now": u16(4),
            "win_min": u16(6),
            "win_max": u16(8),
            "adverts": u16(10),
            "pure_acks": u16(12),
            "lt_mss": u16(14),
            "floor_hits": u16(16),
            "updates": u16(18),
            "thr_max_ms": u16(20),
            "free_min": p[22],
            "thr_sum_ms": u32(24),
            "win_sum": u32(28),
        }

    async def uplink(self) -> dict:
        p = await self.sub(0x1A)
        if not p or len(p) < 6:
            return {}
        return {"retry": p[2] | (p[3] << 8), "drop": p[4] | (p[5] << 8)}

    async def tcp(self) -> dict:
        """`0x11` tunnel counters (payload is clamped to 58 B by CH9329)."""
        p = await self.sub(0x11)
        if not p or len(p) < 58:
            return {}
        u16 = lambda o: p[o] | (p[o + 1] << 8)  # noqa: E731
        return {
            "no_match": u16(37),
            "seq_mismatch": u16(43),
            "fwd_fail": u16(45),
            "fwd_ok": u16(47),
            "synack": u16(49),
            "rst_rx": u16(53),
            "win_update": u16(55),
        }


# --------------------------------------------------------------- BLE session


@dataclass
class Session:
    client: BleEthClient
    diag: Diag


@pytest_asyncio.fixture(scope="session", loop_scope="session")
async def ble(bench: Bench):
    """One connected BLE client for the session, with the diag hook installed.

    The scope is `session` and the loop scope matches `pytest.ini`'s
    `asyncio_default_test_loop_scope`. That pairing is load-bearing: bleak
    dispatches notifications on the loop the client was created on, so a
    client living in a different loop from the test body silently receives
    nothing — see the comment in pytest.ini. Connecting once for the whole
    run also keeps `-m ble` to a single ~5 s handshake instead of one per
    module.
    """
    if BleEthClient is None:
        pytest.skip("bleak is not installed; the BLE-ETH layer cannot run")

    client = BleEthClient(device_name=bench.ble_name, ble_address=bench.ble_addr)
    diag = Diag(client)
    diag.hook()

    last: Optional[Exception] = None
    for _ in range(4):
        try:
            await client.connect()
            if await client.get_info():  # verifies it is a BLE-Eth device
                break
        except Exception as exc:  # noqa: BLE001 - report and retry
            last = exc
            try:
                await client.disconnect()
            except Exception:  # noqa: BLE001
                pass
            await asyncio.sleep(3.0)
    else:
        pytest.skip(
            f"could not connect to BLE device {bench.ble_addr or bench.ble_name}: "
            f"{last}; set KM_BLE_ADDR to disambiguate"
        )

    yield Session(client=client, diag=diag)

    try:
        await client.disconnect()
    except Exception:  # noqa: BLE001
        pass


# ------------------------------------------------------------- tunnel fixture


@pytest_asyncio.fixture
async def tunnel(ble: Session, bench: Bench, echo_server):
    """A tunnel to the echo server, opened and closed around one test."""
    client = ble.client
    conn, banner = await open_echo(client, bench.target, bench.echo_port)
    if ECHO_BANNER not in banner:
        await client.close_tunnel(conn, force=True)
        pytest.skip(
            f"no echo banner (got {banner[:40]!r}); is {bench.target}:"
            f"{bench.echo_port} the echo server?"
        )
    try:
        yield conn
    finally:
        try:
            await client.close_tunnel(conn, force=True)
        except Exception:  # noqa: BLE001
            pass
