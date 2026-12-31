#!/usr/bin/env python3
"""Route I OTA uploader: CH9329 OTA commands (0x40..0x44) over the host ACM port.

Standard-library only (raw termios + select); no pyserial needed.  The device
side is APP/ota.c, the package format is tools/ota_pack.py's.

Usage:
    ota_upload.py --port /dev/ttyACM1 info
    ota_upload.py --port /dev/ttyACM1 upload build/fw.ota [--chunk 128]
    ota_upload.py --port /dev/ttyACM1 abort

Flow (upload): OTA_INFO -> OTA_START(header) -> OTA_DATA(offset,data)* ->
OTA_APPLY -> device records PENDING and resets -> bootloader verifies the
Ed25519 signature, decrypts... inflates the payload into APP and resets into
the new firmware -> this tool waits for the port to come back and checks
OTA_INFO.installed_version == package fw_version.
"""
import argparse
import glob
import json
import os
import select
import struct
import sys
import termios
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ota_pack  # noqa: E402

FRAME_HEAD = b"\x57\xab"

CMD_OTA_INFO = 0x40
CMD_OTA_START = 0x41
CMD_OTA_DATA = 0x42
CMD_OTA_APPLY = 0x43
CMD_OTA_ABORT = 0x44

OTA_STATUS_NAMES = {
    0x00: "OK",
    0x01: "ERR_STATE",
    0x02: "ERR_PARAM",
    0x03: "ERR_HDR",
    0x04: "ERR_HW",
    0x05: "ERR_ROLLBACK",
    0x06: "ERR_SIZE",
    0x07: "ERR_OFFSET",
    0x08: "ERR_FLASH",
    0x09: "ERR_CRC",
    0x0A: "ERR_SIG",
    0x0B: "ERR_STATE_META",
    0x0C: "ERR_HASH",
    0xE7: "STATUS_ERR_DENIED",
    0xE3: "STATUS_ERR_CMD",
    0xE5: "STATUS_ERR_PARAM",
}


class OtaError(RuntimeError):
    pass


def status_name(st):
    return OTA_STATUS_NAMES.get(st, "0x%02x" % st)


class SerialPort:
    """Minimal raw tty wrapper for CDC-ACM (stdlib only)."""

    def __init__(self, path):
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            tty.setraw(self.fd)
            attrs = termios.tcgetattr(self.fd)
            attrs[2] |= termios.CLOCAL | termios.CREAD
            attrs[2] &= ~termios.CRTSCTS
            attrs[6][termios.VMIN] = 0
            attrs[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
            termios.tcflush(self.fd, termios.TCIOFLUSH)
        except termios.error:
            pass
        self.rx = bytearray()

    def close(self):
        try:
            os.close(self.fd)
        except OSError:
            pass

    def drain(self, wait=0.0):
        deadline = time.time() + wait
        while True:
            r, _, _ = select.select([self.fd], [], [], 0 if wait == 0 else max(0.0, deadline - time.time()))
            if not r:
                break
            try:
                chunk = os.read(self.fd, 1024)
            except BlockingIOError:
                break
            except OSError:
                break
            if not chunk:
                break
            del self.rx[:]
        self.rx = bytearray()

    def write_all(self, data, timeout=2.0):
        view = memoryview(data)
        deadline = time.time() + timeout
        while view:
            _, w, _ = select.select([], [self.fd], [], max(0.0, deadline - time.time()))
            if not w:
                raise OtaError("serial write timeout on %s" % self.path)
            try:
                n = os.write(self.fd, view)
            except BlockingIOError:
                continue
            except OSError as e:
                raise OtaError("serial write failed on %s: %s" % (self.path, e))
            view = view[n:]

    def read_frame(self, cmd, timeout):
        """Return payload bytes of the next reply frame matching cmd."""
        deadline = time.time() + timeout
        while True:
            idx = self.rx.find(FRAME_HEAD)
            if idx < 0:
                # keep a trailing 0x57 that may start a split header
                if len(self.rx) > 1:
                    del self.rx[:-1]
            elif idx > 0:
                del self.rx[:idx]
            if len(self.rx) >= 5:
                total = 6 + self.rx[4]
                if len(self.rx) >= total:
                    frame = bytes(self.rx[:total])
                    if (sum(frame[:-1]) & 0xFF) == frame[-1] and \
                            (frame[3] & 0x3F) == (cmd & 0x3F):
                        del self.rx[:total]
                        return frame[5:total - 1]
                    # Not ours (stale reply / bad checksum): drop one byte and resync
                    del self.rx[:1]
                    continue
            remaining = deadline - time.time()
            if remaining <= 0:
                raise TimeoutError("no reply to cmd 0x%02x on %s within %.1fs"
                                   % (cmd, self.path, timeout))
            r, _, _ = select.select([self.fd], [], [], remaining)
            if not r:
                continue
            try:
                chunk = os.read(self.fd, 1024)
            except BlockingIOError:
                continue
            except OSError as e:
                raise OtaError("serial read failed on %s: %s" % (self.path, e))
            if chunk:
                self.rx += chunk


def build_frame(addr, cmd, payload=b""):
    if len(payload) > 255:
        raise ValueError("payload too long for one CH9329 frame")
    head = bytes([0x57, 0xAB, addr & 0xFF, cmd & 0xFF, len(payload)]) + bytes(payload)
    return head + bytes([sum(head) & 0xFF])


def transact(ser, addr, cmd, payload=b"", timeout=2.0, retries=0):
    frame = build_frame(addr, cmd, payload)
    last = None
    for _ in range(retries + 1):
        ser.drain(0.02)
        ser.write_all(frame)
        try:
            return ser.read_frame(cmd, timeout)
        except TimeoutError as e:
            last = e
    raise last


META_STATE_NAMES = {0xFF: "NONE", 0: "IDLE", 1: "PENDING", 2: "OK", 3: "FAIL"}


def parse_info(payload):
    if len(payload) < 32:
        raise OtaError("short OTA_INFO reply (%d bytes)" % len(payload))
    (st, proto, hw, flags, installed, floor, max_comp, max_raw,
     received) = struct.unpack("<BBBBIIIII", bytes(payload[:24]))
    meta_state, meta_flags, ok_state = payload[24], payload[25], payload[26]
    meta_seq = struct.unpack("<I", bytes(payload[28:32]))[0]
    return {
        "status": st, "status_name": status_name(st), "proto": proto, "hw_id": hw,
        "upload_active": bool(flags & 1), "installed_version": installed,
        "rollback_floor": floor, "max_comp_size": max_comp, "max_raw_size": max_raw,
        "received": received, "meta_state": meta_state, "meta_flags": meta_flags,
        "meta_state_name": META_STATE_NAMES.get(meta_state, str(meta_state)),
        "ok_state": ok_state, "ok_state_name": META_STATE_NAMES.get(ok_state, str(ok_state)),
        "meta_seq": meta_seq,
    }


def cmd_info(ser, addr=0, timeout=2.0, retries=1):
    return parse_info(transact(ser, addr, CMD_OTA_INFO, b"", timeout=timeout, retries=retries))


def looks_like_device(payload):
    if len(payload) < 32:
        return None
    st, proto, hw = payload[0], payload[1], payload[2]
    if st == 0 and proto == 1 and hw in (1, 2, 3):
        return parse_info(payload)
    return None


def find_ota_port(preferred=None, timeout=20.0):
    """Return a SerialPort that answers OTA_INFO with a valid reply.

    After the OTA_APPLY reset the tty may come back under a different
    /dev/ttyACM index, so (re)scan every ACM node and pick the one that
    speaks the OTA_INFO reply.
    """
    deadline = time.time() + timeout
    last_err = None
    while time.time() < deadline:
        candidates = []
        if preferred:
            candidates.append(preferred)
        for p in sorted(glob.glob("/dev/ttyACM*")):
            if p not in candidates:
                candidates.append(p)
        for p in candidates:
            if not os.path.exists(p):
                continue
            try:
                ser = SerialPort(p)
            except OSError as e:
                last_err = e
                continue
            try:
                info = cmd_info(ser, 0, timeout=0.6, retries=0)
                if info["status"] == 0 and info["proto"] == 1 and info["hw_id"] in (1, 2, 3):
                    return ser, p, info
            except (TimeoutError, OtaError, struct.error):
                pass
            ser.close()
        time.sleep(0.3)
    raise OtaError("no OTA-capable port found%s"
                   % ((" (%s)" % last_err) if last_err else ""))


def do_info(args):
    ser, path, info = find_ota_port(args.port, timeout=3.0)
    ser.close()
    if args.json:
        print(json.dumps(info))
    else:
        print("OTA_INFO: %s proto=%d hw_id=%d upload_active=%s"
              % (info["status_name"], info["proto"], info["hw_id"], info["upload_active"]))
        print("  installed_version=%d rollback_floor=%d"
              % (info["installed_version"], info["rollback_floor"]))
        print("  max_comp_size=%d max_raw_size=%d received=%d"
              % (info["max_comp_size"], info["max_raw_size"], info["received"]))
        print("  meta: state=%s flags=0x%02x seq=%d ok_state=%s"
              % (info["meta_state_name"], info["meta_flags"], info["meta_seq"],
                 META_STATE_NAMES.get(info["ok_state"], str(info["ok_state"]))))
    return 0 if info["status"] == 0 else 1


def do_abort(args):
    ser, path, _info = find_ota_port(args.port, timeout=3.0)
    try:
        r = transact(ser, args.addr, CMD_OTA_ABORT, b"", timeout=2.0, retries=1)
    finally:
        ser.close()
    st = r[0] if r else 0xFF
    print("OTA_ABORT: %s" % status_name(st))
    return 0 if st == 0 else 1


def do_upload(args):
    with open(args.pkg, "rb") as f:
        pkg = f.read()
    d = ota_pack.parse_package(pkg)
    if args.pubkey:
        ota_pack.verify_package(pkg, bytes.fromhex(args.pubkey))
    hdr = d["hdr"]
    fw_version = d["fw_version"]
    chunk = args.chunk
    if chunk < 1 or chunk > 128:
        raise OtaError("--chunk must be 1..128")

    ser, path, info = find_ota_port(args.port, timeout=5.0)
    args.port = path
    try:
        if info["status"] != 0:
            raise OtaError("OTA_INFO failed: %s" % info["status_name"])
        print("device: hw_id=%d installed_version=%d rollback_floor=%d max_comp=%d"
              % (info["hw_id"], info["installed_version"], info["rollback_floor"],
                 info["max_comp_size"]))
        if info["hw_id"] != d["hw_id"]:
            raise OtaError("hw_id mismatch: package %d, device %d" % (d["hw_id"], info["hw_id"]))
        if d["comp_size"] > info["max_comp_size"]:
            raise OtaError("package comp_size %d exceeds staging limit %d"
                           % (d["comp_size"], info["max_comp_size"]))
        if fw_version <= info["installed_version"]:
            print("warning: package version %d is not newer than installed %d "
                  "(device allows >= floor, boot re-checks)"
                  % (fw_version, info["installed_version"]))
        if info["upload_active"]:
            print("device had a stale upload session; aborting it")
            r = transact(ser, args.addr, CMD_OTA_ABORT, b"", timeout=2.0, retries=1)
            if not r or r[0] != 0:
                raise OtaError("OTA_ABORT failed")

        r = transact(ser, args.addr, CMD_OTA_START, hdr, timeout=3.0, retries=0)
        if not r or r[0] != 0:
            raise OtaError("OTA_START rejected: %s" % status_name(r[0] if r else 0xFF))
        print("START accepted: version=%d raw=%d comp=%d (%.1f%%)"
              % (fw_version, d["raw_size"], d["comp_size"], 100.0 * d["ratio"]))

        # Stream the whole package verbatim: [hdr 64][comp][sig 64].  STAGING
        # must end up holding exactly what the bootloader verifies.
        total = len(pkg)
        t0 = time.time()
        offset = 0
        next_report = 0
        retries_left = 5
        while offset < total:
            n = min(chunk, total - offset)
            payload = struct.pack("<I", offset) + pkg[offset:offset + n]
            try:
                r = transact(ser, args.addr, CMD_OTA_DATA, payload, timeout=args.timeout, retries=1)
            except TimeoutError:
                # Ambiguous: reply lost or frame dropped.  Re-send the same
                # offset; if the device already has it, it answers ERR_OFFSET
                # with received == offset+n and we move on.
                retries_left -= 1
                if retries_left < 0:
                    raise OtaError("DATA offset %d: no reply after retries" % offset)
                continue
            st = r[0] if r else 0xFF
            received = struct.unpack("<I", bytes(r[1:5]))[0] if len(r) >= 5 else 0
            if (st == 0 or st == 7) and received == offset + n:
                # OK, or ERR_OFFSET meaning our frame had already been applied
                # and only the reply was lost.
                offset += n
                retries_left = 5
                if offset >= next_report:
                    el = time.time() - t0
                    print("  %6d / %d bytes (%.1f%%) %.0f B/s"
                          % (offset, total, 100.0 * offset / total,
                             offset / el if el > 0 else 0.0))
                    next_report = offset + max(chunk, total // 10)
                continue
            if st == 7 and received < offset:
                print("  device expects offset %d, rewinding" % received)
                offset = received
                continue
            raise OtaError("OTA_DATA at %d rejected: %s (device received=%d)"
                           % (offset, status_name(st), received))

        el = time.time() - t0
        print("uploaded %d bytes (%d payload + 128 header/sig) in %.1fs (%.0f B/s)"
              % (total, d["comp_size"], el, total / el))

        try:
            r = transact(ser, args.addr, CMD_OTA_APPLY, b"", timeout=5.0, retries=0)
            st = r[0] if r else 0xFF
        except (TimeoutError, OtaError) as e:
            # The reply can be lost when the device resets right away.
            print("APPLY reply lost (%s); polling for the new firmware" % e)
            st = None
        if st is not None and st != 0:
            raise OtaError("OTA_APPLY rejected: %s" % status_name(st))
        print("APPLY accepted; device resets into the bootloader (verify + inflate)...")
    finally:
        ser.close()

    # Wait for the bootloader to verify/apply and the new app to enumerate.
    t1 = time.time()
    last = None
    rebind_done = False
    while time.time() - t1 < args.reboot_timeout:
        try:
            ser2, path, info = find_ota_port(args.port, timeout=3.0)
        except OtaError as e:
            last = e
            # Bench-only workaround: some xHCI host controllers get stuck
            # ("Timeout while waiting for setup device command") when the
            # full-speed device resets in the middle of transfers.  Rebinding
            # the controller recovers enumeration.
            if args.xhci_rebind and not rebind_done and time.time() - t1 > 4.0:
                rebind_done = True
                print("port did not come back; rebinding xHCI %s" % args.xhci_rebind)
                os.system("sudo -n sh -c 'echo %s > /sys/bus/pci/drivers/xhci_hcd/unbind; "
                          "sleep 1; echo %s > /sys/bus/pci/drivers/xhci_hcd/bind' "
                          ">/dev/null 2>&1" % (args.xhci_rebind, args.xhci_rebind))
                time.sleep(3.0)
            continue
        ser2.close()
        if info["installed_version"] == fw_version:
            print("OK: device back on %s, installed_version=%d (after %.1fs)"
                  % (path, info["installed_version"], time.time() - t1))
            return 0
        last = "device on %s still reports installed_version=%d" % (path, info["installed_version"])
        time.sleep(0.5)
    raise OtaError("new firmware did not come up within %.0fs (%s)"
                   % (args.reboot_timeout, last or "no port"))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", default="/dev/ttyACM1", help="host ACM tty of the device")
    ap.add_argument("--addr", type=int, default=0, help="CH9329 address byte (default 0)")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("info")
    p.add_argument("--json", action="store_true")
    p.set_defaults(func=do_info)

    p = sub.add_parser("abort")
    p.set_defaults(func=do_abort)

    p = sub.add_parser("upload")
    p.add_argument("pkg")
    p.add_argument("--chunk", type=int, default=128, help="DATA payload bytes per frame (1..128)")
    p.add_argument("--timeout", type=float, default=3.0, help="per-frame reply timeout (s)")
    p.add_argument("--reboot-timeout", type=float, default=25.0)
    p.add_argument("--xhci-rebind", default=None, metavar="PCI",
                   help="bench only: rebind this xHCI PCI address (e.g. 0000:00:15.0) if "
                        "the port does not re-enumerate after the OTA reset")
    p.add_argument("--pubkey", default=None, help="verify package signature locally (hex pubkey)")
    p.set_defaults(func=do_upload)

    args = ap.parse_args(argv)
    try:
        return args.func(args) or 0
    except (OtaError, TimeoutError, ValueError) as e:
        print("ERROR: %s" % e, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
