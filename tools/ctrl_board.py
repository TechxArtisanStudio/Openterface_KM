#!/usr/bin/env python3
"""
Control Board Tool for Openterface KM Dev Kit.

Controls the target's BOOT pin and power via the control board (USB Serial).
Uses 460800 baud serial commands. Runs on Linux (udevadm/lsusb) and macOS
(ioreg); the board acknowledges every frame, so each command is verified
instead of assumed. Frames go out over raw termios, so pyserial is only
needed to auto-detect the port on macOS.

Requires control-board firmware >= v1.5 (2026-12-15, unified 0x1A GPIO
command): 57 AB 00 1A 02 <pin> <level> <sum>, with pin 0x00 = PC6 (BOOT /
flash control) and 0x01 = PA13 (target power). Normal replies are
`cmd | 0x80` with status 0x00; error replies are `cmd | 0xC0` with a status
byte (e.g. 0xE5 = STATUS_ERR_PARAM).

Usage:
    python3 tools/ctrl_board.py power off
    python3 tools/ctrl_board.py power on
    python3 tools/ctrl_board.py boot high
    python3 tools/ctrl_board.py boot low
    python3 tools/ctrl_board.py isp on          # BOOT HIGH + power ON
    python3 tools/ctrl_board.py isp off         # BOOT LOW + power cycle
    python3 tools/ctrl_board.py flash <firmware.bin>  # full ISP flash cycle
    python3 tools/ctrl_board.py status          # show USB devices
    python3 tools/ctrl_board.py verify          # verify firmware is running
    python3 tools/ctrl_board.py recover         # retry a wedged board, no replug

A whole sequence (e.g. `isp on` = power off, BOOT high, power on) is sent over
ONE port open instead of one open per frame. See run_plan() for why.

Exit codes: 0 ok, 1 command failed, 2 control board wedged (replug its USB).
"""

import argparse
import fcntl
import glob
import json
import os
import platform
import re
import select
import shutil
import struct
import subprocess
import sys
import termios
import time

try:
    import serial                                    # only for port discovery
except ImportError:
    serial = None                                     # frames use raw termios

IS_MAC = platform.system() == "Darwin"


# ── Command frames ──────────────────────────────────────────────────────────
# Unified 0x1A GPIO command (control firmware >= v1.5, 2026-12-15):
#   57 AB 00 1A 02 <pin> <level> <checksum>
#   pin 0x00 = PC6 (BOOT / flash control), 0x01 = PA13 (target power)
#   level 0x00 = LOW, 0x01 = HIGH
# The old 0x19 BOOT and 1-byte-payload 0x1A POWER frames are rejected.
GPIO_CMD          = 0x1A
GPIO_PIN_PC6_BOOT = 0x00
GPIO_PIN_PA13_PWR = 0x01


def gpio_frame(pin, level):
    """Build a 2-byte-payload 0x1A GPIO frame (pin, level) with checksum."""
    head = bytes([0x57, 0xAB, 0x00, GPIO_CMD, 0x02, pin, level])
    return head + bytes([sum(head) & 0xFF])


CMD_BOOT_HIGH  = gpio_frame(GPIO_PIN_PC6_BOOT, 1)   # 57AB001A0200011F
CMD_BOOT_LOW   = gpio_frame(GPIO_PIN_PC6_BOOT, 0)   # 57AB001A0200001E
CMD_POWER_ON   = gpio_frame(GPIO_PIN_PA13_PWR, 1)   # 57AB001A02010120
CMD_POWER_OFF  = gpio_frame(GPIO_PIN_PA13_PWR, 0)   # 57AB001A0201001F

# The dev-kit control board firmware listens at 460800, not 115200.
# At 115200 it silently ignores frames, so power/BOOT commands appear to
# succeed (the tool prints the label) but never take effect.
BAUD = 460800

# macOS has no B460800 in termios; the speed is set with this ioctl instead.
IOSSIOSPEED = 0x80045402

# A wedged control board re-enumerates on every open() and never returns, and
# no timeout can interrupt that syscall in-process. A whole command sequence is
# therefore exchanged in one child process that can be killed.
OPEN_TIMEOUT = 4.0

# Extra slack on top of the plan's own delays before the child is killed.
SESSION_SLACK = 6.0

# Last successfully applied output state, so `recover` can re-assert it after
# the control board restarts (its GPIOs come back at their defaults).
STATE_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                          ".ctrl_state.json")


# ── Helpers ─────────────────────────────────────────────────────────────────

def find_control_port():
    """Find the control board serial port by model name."""
    if IS_MAC:
        # macOS: no udevadm. pyserial's IOKit backend reports the USB product
        # string, and the control board enumerates as "Openterface control".
        # The target itself exposes NCM (not a tty), so there is normally just
        # one USB serial port on the bus.
        if serial is None:
            print("  (pyserial missing: run .venv/bin/python, or pass --port)",
                  file=sys.stderr)
            return None
        from serial.tools import list_ports
        usb = [p for p in list_ports.comports() if (p.hwid or "").startswith("USB VID:PID")]
        for p in usb:
            if "control" in (p.product or p.description or "").lower():
                return p.device
        return usb[0].device if len(usb) == 1 else None

    for dev in sorted(glob.glob("/dev/ttyACM*")):
        try:
            result = subprocess.run(
                ["udevadm", "info", "-q", "property", "-n", dev],
                capture_output=True, text=True, timeout=2,
            )
            props = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
            model = props.get("ID_MODEL", "")
            # "USB_Serial" is what older control-board firmware reported;
            # current boards report "Openterface_control". Match the same way
            # the macOS branch does, so udev and IOKit agree on the board.
            if model == "USB_Serial" or "control" in model.lower():
                return dev
        except Exception:
            continue
    return None


def open_raw(port, baud=BAUD):
    """Open the port raw at `baud` without touching modem lines.

    pyserial's Serial() asserts DTR/RTS on open, and on this dev kit that can
    make the control board re-enumerate mid-configure. Plain termios leaves
    the lines alone.
    """
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0                                          # iflag: no translation
    attrs[1] = 0                                          # oflag: raw output
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0                                          # lflag: no echo, non-canonical
    attrs[4] = attrs[5] = termios.B9600                   # placeholder speed
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    if IS_MAC:
        fcntl.ioctl(fd, IOSSIOSPEED, struct.pack("I", baud))
    else:
        attrs = termios.tcgetattr(fd)
        attrs[4] = attrs[5] = getattr(termios, "B%d" % baud)
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def _read_resp(fd, wait=0.6):
    """Collect everything the board sends for `wait` seconds.

    Must NOT stop at a fixed byte count: the firmware pushes an unsolicited
    14-byte GET_INFO frame every 500 ms, so a 7-byte cut-off reliably captured
    half a heartbeat and none of the ack that follows it.  Idle the whole
    window instead and let the caller scan for the frame it wants.
    """
    resp = b""
    deadline = time.monotonic() + wait
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            break
        r, _, _ = select.select([fd], [], [], left)
        if not r:
            continue          # keep waiting, do not cut the window short
        try:
            chunk = os.read(fd, 512)
        except BlockingIOError:
            continue
        if not chunk:
            break
        resp += chunk
    return resp


def exchange(port, frame, wait=0.6):
    """One-shot open/write/read. Kept for ad-hoc probing; see run_plan()."""
    fd = open_raw(port)
    try:
        termios.tcflush(fd, termios.TCIOFLUSH)
        os.write(fd, frame)
        return _read_resp(fd, wait)
    finally:
        os.close(fd)


class PortWedged(RuntimeError):
    """The control board's USB side stopped answering the open() call."""


class Step:
    """One frame of a plan: what to send, its label, and the delay before it."""

    __slots__ = ("cmd", "label", "gap_ms")

    def __init__(self, cmd, label="", gap_ms=0):
        self.cmd, self.label, self.gap_ms = cmd, label, gap_ms


def _session_child(port):
    """Child entry point: send a whole plan over ONE open, print JSON results.

    Opening the port once per sequence instead of once per frame is the whole
    point. Linux's cdc_acm sends SET_LINE_CODING and SET_CONTROL_LINE_STATE on
    every open() (and drops DTR on close); the control board firmware does not
    handle those requests cleanly and cannot recover from a stalled endpoint.
    A `isp on` used to open/close ten-plus times, so each run was ten-plus
    chances to wedge the board. One open for the sequence removes nearly all
    of them.
    """
    plan = json.load(sys.stdin)
    try:
        fd = open_raw(port)
    except OSError as exc:
        json.dump({"open_error": "%s: %s" % (exc.__class__.__name__, exc)},
                  sys.stdout)
        return

    results = []
    try:
        for step in plan:
            if step.get("gap_ms"):
                time.sleep(step["gap_ms"] / 1000.0)
            try:
                termios.tcflush(fd, termios.TCIOFLUSH)
                os.write(fd, bytes.fromhex(step["frame"]))
                results.append({"resp": _read_resp(fd, step.get("wait", 1.1)).hex()})
            except OSError as exc:
                results.append({"resp": "", "err": str(exc)})
    finally:
        os.close(fd)
    json.dump({"results": results}, sys.stdout)


def _split_frames(buf):
    """Yield every complete 57 AB frame found in buf."""
    i = 0
    while i + 6 <= len(buf):
        if buf[i] != 0x57 or buf[i + 1] != 0xAB:
            i += 1
            continue
        # 57 AB 00 cmd len | payload[len] | sum  ->  len + 6 bytes
        total = 5 + buf[i + 4] + 1
        if i + total > len(buf):
            break
        yield buf[i:i + total]
        i += total


def _find_ack(resp, cmd):
    """Scan resp for a checksum-valid response frame for `cmd`.

    Returns (ok, status, frame):
      * normal response `cmd | 0x80`, status in payload[0] (0x00 = success)
      * error response  `cmd | 0xC0`, status in payload[0] (e.g. 0xE5 = param)
      * (None, None, None) if no valid response frame was found

    The board pushes an unsolicited 14-byte GET_INFO telemetry frame every
    500 ms, so the ack is usually NOT the first frame in the buffer.
    """
    ok_cmd, err_cmd = cmd | 0x80, cmd | 0xC0
    for f in _split_frames(resp):
        if len(f) < 7 or (sum(f[:-1]) & 0xFF) != f[-1]:
            continue
        if f[3] == ok_cmd:
            return (f[5] == 0x00, f[5], f)
        if f[3] == err_cmd:
            return (False, f[5], f)
    return (None, None, None)


def _acked(step, resp):
    """True if resp contains a successful ack frame for step."""
    ok, _, _ = _find_ack(resp, step.cmd[3])
    return ok is True


def run_plan(port, steps, retries=2):
    """Apply `steps` over a single port open; return True if all were acked.

    Silence and a garbled frame are both detectable: earlier versions wrote
    the frame and printed the label unconditionally, so at the wrong baud rate
    the board ignored the frame and the tool still reported success.

    Retries replay the whole plan rather than single frames -- one extra open
    per retry, and re-applying an idempotent power/BOOT sequence is harmless.
    """
    timeout = OPEN_TIMEOUT + SESSION_SLACK + sum(s.gap_ms for s in steps) / 1000.0
    payload = json.dumps([{"frame": s.cmd.hex(), "gap_ms": s.gap_ms}
                          for s in steps])

    for attempt in range(1, retries + 1):
        try:
            proc = subprocess.run(
                [sys.executable, os.path.abspath(__file__), "--session", port],
                input=payload, capture_output=True, text=True, timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            raise PortWedged(port)

        try:
            data = json.loads(proc.stdout or "{}")
        except ValueError:
            data = {}
        if data.get("open_error"):
            print(f"    open failed: {data['open_error']}")
            data = {}

        results = data.get("results") or []
        if len(results) != len(steps):
            tail = (proc.stderr or "").strip().splitlines()
            print(f"    session lost (attempt {attempt}): "
                  f"{tail[-1][:110] if tail else 'no output'}")
            time.sleep(0.3)
            continue

        ok = True
        for step, res in zip(steps, results):
            if step.label:
                print(f"  {step.label}")
            resp = bytes.fromhex(res.get("resp") or "")
            ack_ok, status, frm = _find_ack(resp, step.cmd[3])
            detail = resp.hex().upper() if resp else (res.get("err") or "-")
            if ack_ok is True:
                print(f"    ack {frm.hex().upper()}")
            elif frm is not None:
                print(f"    error ack {frm.hex().upper()} "
                      f"(status 0x{status:02X}, full {detail})")
                ok = False
            else:
                print(f"    no ack (attempt {attempt}, got {detail})")
                ok = False
        if ok:
            return True
        time.sleep(0.2 * attempt)
    return False


def _load_state():
    try:
        with open(STATE_PATH) as fh:
            return json.load(fh)
    except Exception:
        return {}


def _save_state(**kw):
    """Remember the applied output state so `recover` can restore it."""
    state = _load_state()
    state.update({k: v for k, v in kw.items() if v is not None})
    try:
        with open(STATE_PATH, "w") as fh:
            json.dump(state, fh)
    except OSError:
        pass


def usb_devices():
    """[(vid, pid, product, serial)] -- ioreg on macOS, lsusb on Linux."""
    devs = []
    if IS_MAC:
        out = subprocess.run(["ioreg", "-p", "IOUSB", "-w0", "-l"],
                             capture_output=True, text=True).stdout
        for block in out.split("+-o ")[1:]:
            vid = re.search(r'"idVendor" = "?(\d+)', block)
            pid = re.search(r'"idProduct" = "?(\d+)', block)
            if not (vid and pid):
                continue
            name = re.search(r'"USB Product Name" = "([^"]*)"', block)
            serial = re.search(r'"USB Serial Number" = "([^"]*)"', block)
            devs.append((int(vid.group(1)), int(pid.group(1)),
                         name.group(1) if name else "",
                         serial.group(1) if serial else ""))
        return devs

    try:
        out = subprocess.check_output(["lsusb"], text=True)
    except Exception:
        return devs
    for line in out.splitlines():
        m = re.search(r"ID ([0-9a-f]{4}):([0-9a-f]{4})\s*(.*)", line)
        if m:
            devs.append((int(m.group(1), 16), int(m.group(2), 16), m.group(3).strip(), ""))
    return devs


def usb_filter(patterns):
    """Return printable lines for devices matching any substring."""
    hits = []
    for vid, pid, name, serial in usb_devices():
        line = ("%04x:%04x %s %s" % (vid, pid, name, serial)).strip()
        if any(p.lower() in line.lower() for p in patterns):
            hits.append(line)
    return hits


# ── Commands ────────────────────────────────────────────────────────────────

def cmd_power(port, state):
    """Power the target on or off."""
    on = state == "on"
    step = Step(CMD_POWER_ON if on else CMD_POWER_OFF,
                "Power %s" % ("ON" if on else "OFF"))
    ok = run_plan(port, [step])
    if ok:
        _save_state(power=state)
    return ok


def cmd_boot(port, state):
    """Set BOOT pin high or low."""
    step = Step(CMD_BOOT_HIGH if state == "high" else CMD_BOOT_LOW,
                "BOOT → %s" % state.upper())
    ok = run_plan(port, [step])
    if ok:
        _save_state(boot=state)
    return ok


def _wait_usb(patterns, timeout):
    """Poll for a matching USB device; return its line or None."""
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        hits = usb_filter(patterns)
        if hits:
            return hits[0]
        time.sleep(0.4)
    return None


def cmd_isp_on(port):
    """Enter ISP mode: power OFF → BOOT HIGH → power ON, over one port open."""
    print("Entering ISP mode...")
    ok = run_plan(port, [
        Step(CMD_POWER_OFF, "1. Power OFF"),
        Step(CMD_BOOT_HIGH, "2. BOOT → HIGH", gap_ms=1000),
        Step(CMD_POWER_ON, "3. Power ON"),
    ])
    if ok:
        _save_state(power="on", boot="high")

    dev = _wait_usb(["55e0"], 8)
    if dev:
        print(f"  ✓ ISP device found: {dev}")
        return ok
    print("  ✗ ISP device NOT found")
    print("  Current USB devices:")
    for d in usb_filter(["1a86", "4348"]):
        print(f"    {d}")
    return False


def cmd_isp_off(port):
    """Exit ISP mode: BOOT LOW → power cycle, over one port open."""
    print("Exiting ISP mode...")
    ok = run_plan(port, [
        Step(CMD_BOOT_LOW, "1. BOOT → LOW"),
        Step(CMD_POWER_OFF, "2. Power OFF", gap_ms=1000),
        Step(CMD_POWER_ON, "3. Power ON", gap_ms=1000),
    ])
    if ok:
        _save_state(power="on", boot="low")

    # NCM builds report 0xfe0c, the HID-only build 0xfe00; the product string
    # is the same in both, and is what distinguishes the target from the
    # control board (which also uses 1a86:fe0c).
    dev = _wait_usb(["Openterface Host", "fe00"], 10)
    if dev:
        print(f"  ✓ Target running: {dev}")
        return ok
    print("  ✗ Target NOT found")
    for d in usb_filter(["1a86", "4348"]):
        print(f"    {d}")
    return False


def verify_firmware():
    """Verify firmware is running by checking USB device descriptors."""
    dev = _wait_usb(["Openterface Host", "fe00"], 2)
    if not dev:
        print("  ✗ Openterface Target not found")
        return False
    print(f"  ✓ Target device found: {dev}")

    # bcdDevice carries the firmware version; only lsusb -v exposes it.
    if not IS_MAC:
        try:
            result = subprocess.run(
                ["lsusb", "-d", "1a86:fe00", "-v"],
                capture_output=True, text=True, timeout=5,
            )
            for line in result.stdout.splitlines():
                line = line.strip()
                if "bcdDevice" in line:
                    print(f"  Firmware version: {line.split()[-1]}")
        except Exception:
            pass

    return True


def cmd_flash(port, firmware):
    """Full flash cycle: enter ISP → flash → exit ISP → verify."""
    print(f"Firmware: {firmware}")

    # Step 1: enter ISP
    if not cmd_isp_on(port):
        print("\nFailed to enter ISP mode. Aborting.")
        return False

    # Step 2: flash
    print("\nFlashing...")
    wchisp = shutil.which("wchisp") or os.path.expanduser("~/.cargo/bin/wchisp")
    try:
        result = subprocess.run(
            [wchisp, "flash", firmware],
            capture_output=True, text=True, timeout=120,
        )
        print(result.stdout)
        if result.returncode != 0:
            print(f"wchisp failed: {result.stderr}", file=sys.stderr)
            # BOOT is still HIGH, so the chip would sit in ISP forever.
            print("\nLeaving ISP mode so the old firmware boots again...")
            cmd_isp_off(port)
            return False
    except FileNotFoundError:
        print("Error: wchisp not found in PATH or ~/.cargo/bin", file=sys.stderr)
        cmd_isp_off(port)
        return False

    # Step 3: exit ISP
    cmd_isp_off(port)

    # Step 4: verify firmware is running
    print("\nVerifying firmware...")
    ok = verify_firmware()
    print("  ✓ Firmware is running" if ok else "  ✗ Firmware verification failed")
    return ok


def cmd_status():
    """Show current USB device status."""
    print("USB devices:")
    for d in usb_filter(["1a86", "4348"]):
        print(f"  {d}")

    print("\nSerial ports:")
    if IS_MAC:
        if serial is None:
            print("  (pyserial missing: run .venv/bin/python, or pass --port)")
            return
        from serial.tools import list_ports
        for p in list_ports.comports():
            if (p.hwid or "").startswith("USB VID:PID"):
                print(f"  {p.device} -> {p.product or p.description}")
        return

    for dev in sorted(glob.glob("/dev/ttyACM*")):
        try:
            result = subprocess.run(
                ["udevadm", "info", "-q", "property", "-n", dev],
                capture_output=True, text=True, timeout=2,
            )
            props = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
            model = props.get("ID_MODEL", "unknown")
            print(f"  {dev} -> {model}")
        except Exception:
            print(f"  {dev} -> (unknown)")


def cmd_verify():
    """Verify firmware is running."""
    print("Verifying firmware...")
    if verify_firmware():
        print("\n✓ Firmware is running correctly")
    else:
        print("\n✗ Firmware verification failed")
        sys.exit(1)


def cmd_recover(port, attempts=5):
    """Try to un-wedge the board without a physical replug.

    Only opening the port is retried first: a failing open() is the symptom
    that hides everything else, so there is no point sending frames into it.
    Once the port opens, the last known output state is re-asserted (the
    board's GPIOs come back at their defaults after it restarts), which also
    doubles as the liveness check -- its acks are the proof.
    """
    print(f"Probing {port} ...")
    for attempt in range(1, attempts + 1):
        if not os.path.exists(port):
            print(f"  attempt {attempt}/{attempts}: {port} not present")
            time.sleep(0.3 * attempt)
            continue
        try:
            proc = subprocess.run(
                [sys.executable, os.path.abspath(__file__), "--session", port],
                input="[]", capture_output=True, text=True, timeout=OPEN_TIMEOUT,
            )
        except subprocess.TimeoutExpired:
            print(f"  attempt {attempt}/{attempts}: open() hung (port wedged)")
            time.sleep(0.4 * attempt)
            continue

        try:
            data = json.loads(proc.stdout or "{}")
        except ValueError:
            data = {}
        if data.get("open_error"):
            print(f"  attempt {attempt}/{attempts}: {data['open_error']}")
            time.sleep(0.4 * attempt)
            continue

        print(f"  port reopened on attempt {attempt}")
        state = _load_state()
        steps = []
        if state.get("boot"):
            steps.append(Step(
                CMD_BOOT_HIGH if state["boot"] == "high" else CMD_BOOT_LOW,
                f"re-assert BOOT {state['boot'].upper()}"))
        if state.get("power"):
            steps.append(Step(
                CMD_POWER_ON if state["power"] == "on" else CMD_POWER_OFF,
                f"re-assert power {state['power'].upper()}"))
        if not steps:
            print("  no saved state to re-assert: liveness unverified.")
            print("  Run `boot high` or `power on` to check the link.")
            return True

        print("Re-asserting last known state...")
        return run_plan(port, steps)

    wedged_hint(port)
    return False


# ── Main ────────────────────────────────────────────────────────────────────

def wedged_hint(port):
    print(f"""
Control board serial port is wedged: {port} did not answer open() within
{OPEN_TIMEOUT:.0f}s. The device node is being re-enumerated on every attempt,
so no baud rate or retry can get through.

Fix: unplug and replug the CONTROL BOARD's USB cable (the target board can stay
as it is), then re-run the same command. `status` keeps working meanwhile --
it only reads ioreg and never opens the port.
""", file=sys.stderr)


def main():
    # Internal: apply a whole frame plan over one open, so a wedged port
    # cannot hang the caller. See run_plan().
    if len(sys.argv) >= 3 and sys.argv[1] == "--session":
        _session_child(sys.argv[2])
        return

    # Internal: one frame exchange, kept for ad-hoc probing.
    if len(sys.argv) > 3 and sys.argv[1] == "--exchange":
        sys.stdout.write(exchange(sys.argv[2], bytes.fromhex(sys.argv[3])).hex())
        return

    parser = argparse.ArgumentParser(
        description="Openterface KM Dev Kit Control Board Tool",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    sub = parser.add_subparsers(dest="command")

    # power
    p_power = sub.add_parser("power", help="Control target power")
    p_power.add_argument("state", choices=["on", "off"])

    # boot
    p_boot = sub.add_parser("boot", help="Control BOOT pin")
    p_boot.add_argument("state", choices=["high", "low"])

    # isp
    p_isp = sub.add_parser("isp", help="Enter/exit ISP mode")
    p_isp.add_argument("action", choices=["on", "off"])

    # flash
    p_flash = sub.add_parser("flash", help="Full ISP flash cycle")
    p_flash.add_argument("firmware", help="Path to firmware .bin file")

    # status
    sub.add_parser("status", help="Show USB device status")

    # verify
    sub.add_parser("verify", help="Verify firmware is running")

    # recover
    p_recover = sub.add_parser("recover", help="Retry a wedged board without replugging")
    p_recover.add_argument("--attempts", type=int, default=5,
                           help="open() attempts before giving up (default 5)")

    # port override
    parser.add_argument("--port", "-p", help="Serial port (auto-detect if omitted)")

    args = parser.parse_args()

    if not args.command:
        parser.print_help()
        sys.exit(1)

    if args.command == "status":
        cmd_status()
        return

    if args.command == "verify":
        cmd_verify()
        return

    # Find control port
    port = args.port or find_control_port()
    if not port:
        print("Error: control board not found. Use --port to specify.", file=sys.stderr)
        sys.exit(1)
    print(f"Control board: {port}")

    try:
        if args.command == "power":
            sys.exit(0 if cmd_power(port, args.state) else 1)
        elif args.command == "boot":
            sys.exit(0 if cmd_boot(port, args.state) else 1)
        elif args.command == "isp":
            ok = cmd_isp_on(port) if args.action == "on" else cmd_isp_off(port)
            sys.exit(0 if ok else 1)
        elif args.command == "flash":
            ok = cmd_flash(port, args.firmware)
            sys.exit(0 if ok else 1)
        elif args.command == "recover":
            sys.exit(0 if cmd_recover(port, args.attempts) else 1)
    except PortWedged:
        wedged_hint(port)
        sys.exit(2)


if __name__ == "__main__":
    main()
