#!/usr/bin/env python3
"""
Control Board Tool for Openterface KM Dev Kit.

Controls the target's BOOT pin and power via the control board (USB Serial).
Uses 460800 baud serial commands. Runs on Linux (udevadm/lsusb) and macOS
(ioreg); the board acknowledges every frame, so each command is verified
instead of assumed. Frames go out over raw termios, so pyserial is only
needed to auto-detect the port on macOS.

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

Exit codes: 0 ok, 1 command failed, 2 control board wedged (replug its USB).
"""

import argparse
import fcntl
import glob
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
CMD_BOOT_HIGH  = bytes.fromhex("57AB001901011D")
CMD_BOOT_LOW   = bytes.fromhex("57AB001901001C")
CMD_POWER_ON   = bytes.fromhex("57AB001A01011E")
CMD_POWER_OFF  = bytes.fromhex("57AB001A01001D")

# The dev-kit control board firmware listens at 460800, not 115200.
# At 115200 it silently ignores frames, so power/BOOT commands appear to
# succeed (the tool prints the label) but never take effect.
BAUD = 460800

# macOS has no B460800 in termios; the speed is set with this ioctl instead.
IOSSIOSPEED = 0x80045402

# A wedged control board re-enumerates on every open() and never returns, and
# no timeout can interrupt that syscall in-process. Each frame is therefore
# exchanged in a child process that can be killed.
OPEN_TIMEOUT = 4.0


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


def exchange(port, frame, wait=0.6):
    """Write `frame`, read up to 7 bytes or until `wait` seconds pass."""
    fd = open_raw(port)
    try:
        termios.tcflush(fd, termios.TCIOFLUSH)
        os.write(fd, frame)
        resp = b""
        deadline = time.monotonic() + wait
        while len(resp) < 7:
            left = deadline - time.monotonic()
            if left <= 0:
                break
            r, _, _ = select.select([fd], [], [], left)
            if not r:
                break
            try:
                resp += os.read(fd, 32)
            except BlockingIOError:
                continue
    finally:
        os.close(fd)
    return resp


class PortWedged(RuntimeError):
    """The control board's USB side stopped answering the open() call."""


def send_cmd(port, cmd, label="", retries=3):
    """Send a command frame and require the board's ACK.

    The board answers `57 AB 00 <cmd|0x80> 01 <state> <sum>`, so silence and a
    garbled frame are both detectable. Earlier versions wrote the frame and
    printed the label unconditionally: at the wrong baud rate the board simply
    ignores the frame and the tool still reported success.

    The exchange runs in a child process: when the control board's USB side is
    wedged, opening the port never returns, and an in-process watchdog cannot
    interrupt that syscall. The child can be killed.
    """
    if label:
        print(f"  {label}")
    for attempt in range(1, retries + 1):
        try:
            proc = subprocess.run(
                [sys.executable, os.path.abspath(__file__), "--exchange", port, cmd.hex()],
                capture_output=True, text=True, timeout=OPEN_TIMEOUT,
            )
            resp = bytes.fromhex(proc.stdout.strip() or "")
            err = proc.stderr.strip()
        except subprocess.TimeoutExpired:
            raise PortWedged(port)

        ok = (len(resp) >= 7 and resp[0] == 0x57 and resp[1] == 0xAB
              and resp[3] == (cmd[3] | 0x80) and (sum(resp[:6]) & 0xFF) == resp[6])
        if ok:
            print(f"    ack {resp[:7].hex().upper()}")
            return resp
        detail = resp.hex().upper() if resp else (err.splitlines()[-1] if err else "-")
        print(f"    no ack (attempt {attempt}, got {detail})")
        time.sleep(0.2)
    return None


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
    if state == "on":
        return bool(send_cmd(port, CMD_POWER_ON, "Power ON"))
    return bool(send_cmd(port, CMD_POWER_OFF, "Power OFF"))


def cmd_boot(port, state):
    """Set BOOT pin high or low."""
    if state == "high":
        return bool(send_cmd(port, CMD_BOOT_HIGH, "BOOT → HIGH"))
    return bool(send_cmd(port, CMD_BOOT_LOW, "BOOT → LOW"))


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
    """Enter ISP mode: power OFF → BOOT HIGH → power ON."""
    print("Entering ISP mode...")
    ok = bool(send_cmd(port, CMD_POWER_OFF, "1. Power OFF"))
    time.sleep(1)
    ok = bool(send_cmd(port, CMD_BOOT_HIGH, "2. BOOT → HIGH")) and ok
    ok = bool(send_cmd(port, CMD_POWER_ON, "3. Power ON")) and ok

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
    """Exit ISP mode: BOOT LOW → power cycle."""
    print("Exiting ISP mode...")
    ok = bool(send_cmd(port, CMD_BOOT_LOW, "1. BOOT → LOW"))
    time.sleep(1)
    ok = bool(send_cmd(port, CMD_POWER_OFF, "2. Power OFF")) and ok
    time.sleep(1)
    ok = bool(send_cmd(port, CMD_POWER_ON, "3. Power ON")) and ok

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
    # Internal: one frame exchange, run as a child so a wedged port cannot hang.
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
    except PortWedged:
        wedged_hint(port)
        sys.exit(2)


if __name__ == "__main__":
    main()
