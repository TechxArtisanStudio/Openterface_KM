"""OTA protocol regression on the real board (CH9329 0x40..0x44 over USB CDC).

The OTA layer (marker ``ota``) talks to the device's host-side ACM port with
the same primitives the release tools use (``tools/ota_upload.py``): raw tty,
CH9329 frames, per-command timeouts. It runs on the host the KeyMod is plugged
into; on any other machine the fixture skips with the reason, so the rest of
the suite still works from a laptop.

What is pinned here — the contract APP/ota.c (0x40..0x44), the shared header
validator (APP/ota_shared.c) and the host tools expose to each other:

  * OTA_INFO reports the layout the host tools were built for (protocol 1,
    STAGING limit 159616, APP limit 245760, installed == rollback floor, no
    stale session);
  * OTA_START validates the 64-byte header field by field and answers the
    documented status code, never opening a session on a rejected header;
  * OTA_DATA is strictly in-order, refuses gaps / oversize / past-the-end
    frames without advancing ``received``;
  * OTA_APPLY refuses an incomplete upload (session kept) and a CRC mismatch
    (session dropped) without touching META or the installed firmware;
  * OTA_ABORT resets the session.

Two opt-in tests exercise the destructive paths and are skipped unless asked:

  KM_OTA_BOOT_REJECT=1      upload a package with a dummy signature: APP
                            accepts it, BOOT must refuse it, record FAIL and
                            boot the installed APP (META grows a FAIL record;
                            set KM_OTA_XHCI_REBIND=0000:00:15.0 on the bench
                            host if the controller needs a rebind);
  KM_OTA_PKG=/path/fw.ota   full signed update: APPLY -> BOOT verify + inflate
                            -> device comes back on the package's fw_version
                            with META OK.
"""
from __future__ import annotations

import os
import pathlib
import struct
import time
import zlib

import pytest

try:
    from tools import ota_pack, ota_upload
    OTA_IMPORT_ERROR = None
except ImportError as exc:  # non-POSIX host: termios is not there (Windows)
    ota_pack = None
    ota_upload = None
    OTA_IMPORT_ERROR = exc

pytestmark = pytest.mark.ota

# Wire constants that are themselves asserted against APP/include/ota.h by
# test_ota_contract.py; repeated here so this file reads as one protocol.
OTA_DATA_MAX = 128
STATUS_OK = 0x00
STATUS_ERR_STATE = 0x01
STATUS_ERR_PARAM = 0x02
STATUS_ERR_HDR = 0x03
STATUS_ERR_HW = 0x04
STATUS_ERR_ROLLBACK = 0x05
STATUS_ERR_SIZE = 0x06
STATUS_ERR_OFFSET = 0x07
STATUS_ERR_CRC = 0x09
STATUS_ERR_SIG = 0x0A
META_PENDING = 1
META_OK = 2
META_FAIL = 3


# --------------------------------------------------------------------------
# bench handle
# --------------------------------------------------------------------------

class OtaBench:
    """Session wrapper around tools/ota_upload.py's serial primitives."""

    def __init__(self, ser, path):
        self.ser = ser
        self.path = path
        self.preferred = path

    def close(self):
        if self.ser is not None:
            self.ser.close()
            self.ser = None

    def reopen(self, timeout=5.0):
        self.close()
        hint = os.environ.get("KM_OTA_PORT") or self.preferred
        self.ser, self.path, info = ota_upload.find_ota_port(hint, timeout=timeout)
        self.preferred = self.path
        return info

    def info(self, timeout=2.0, retries=1):
        return ota_upload.cmd_info(self.ser, 0, timeout=timeout, retries=retries)

    def cmd(self, cmd, payload=b"", timeout=2.0, retries=0):
        return ota_upload.transact(self.ser, 0, cmd, payload, timeout=timeout, retries=retries)

    def abort(self):
        r = self.cmd(ota_upload.CMD_OTA_ABORT)
        return r[0] if r else 0xFF


def _ensure_open(ota):
    if ota.ser is not None:
        try:
            return ota.info()
        except Exception:  # noqa: BLE001 - stale tty after a device reset
            pass
    return ota.reopen(timeout=8.0)


@pytest.fixture(scope="session")
def _ota_bench():
    if ota_upload is None:
        pytest.skip("tools/ota_upload.py needs a POSIX tty (%s)" % OTA_IMPORT_ERROR)
    hint = os.environ.get("KM_OTA_PORT") or None
    try:
        ser, path, _info = ota_upload.find_ota_port(hint, timeout=4.0)
    except ota_upload.OtaError as exc:
        pytest.skip("no OTA-capable CDC-ACM port on this host (%s); run on the bench "
                    "host or set KM_OTA_PORT" % exc)
    bench = OtaBench(ser, path)
    yield bench
    bench.close()


@pytest.fixture
def dev(_ota_bench):
    """One test's view of the board: no stale session in, no session out."""
    ota = _ota_bench
    info = _ensure_open(ota)
    if info["upload_active"]:
        ota.abort()
    yield ota
    try:
        if ota.ser is None:
            ota.reopen(timeout=8.0)
        if ota.info()["upload_active"]:
            ota.abort()
    except Exception:  # noqa: BLE001 - teardown must not mask the test result
        pass


# --------------------------------------------------------------------------
# frame builders
# --------------------------------------------------------------------------

def make_header(hw_id, fw_version, comp_size=32, raw_size=32, *,
                magic=0x544F4D4B, hdr_ver=1, flags=0x0001,
                raw_crc32=0, comp_crc32=0, payload_hash=b"\x00" * 32,
                fix_crc=True):
    """A 64-byte OTA package header with the same layout as ota_header_t.

    Only the header validator's fields matter here: magic/version, hdr_crc32,
    signed flag, sizes, hw_id and fw_version. The payload hash and image CRCs
    are filled by the caller when the bytes behind the header matter.
    """
    head = struct.pack("<IBBHIIIII", magic, hdr_ver, hw_id & 0xFF, flags,
                       fw_version & 0xFFFFFFFF, raw_size, comp_size,
                       raw_crc32 & 0xFFFFFFFF, comp_crc32 & 0xFFFFFFFF)
    crc = zlib.crc32(head) & 0xFFFFFFFF
    if not fix_crc:
        crc ^= 0x00000001
    return head + struct.pack("<I", crc) + payload_hash


def _base_version(info):
    """A version START accepts: the rollback floor, or 1 on a factory image."""
    return max(info["rollback_floor"], 1)


def _start(dev, info, comp_size=32, raw_size=32, fw_version=None):
    ver = _base_version(info) if fw_version is None else fw_version
    hdr = make_header(info["hw_id"], ver, comp_size=comp_size, raw_size=raw_size)
    r = dev.cmd(ota_upload.CMD_OTA_START, hdr, timeout=2.0)
    st = r[0] if r else 0xFF
    assert st == STATUS_OK, "START refused: %s (0x%02x)" % (ota_upload.status_name(st), st)
    return hdr


def _data(dev, offset, payload, timeout=3.0):
    """One OTA_DATA frame; returns (status, received_after)."""
    r = dev.cmd(ota_upload.CMD_OTA_DATA, struct.pack("<I", offset) + payload, timeout=timeout)
    st = r[0] if r else 0xFF
    received = struct.unpack("<I", bytes(r[1:5]))[0] if len(r) >= 5 else None
    return st, received


# --------------------------------------------------------------------------
# OTA_INFO
# --------------------------------------------------------------------------

def test_info_reports_the_ota_contract(dev):
    info = dev.info()
    assert info["status"] == STATUS_OK, "OTA_INFO status=%s" % info["status_name"]
    assert info["proto"] == 1
    assert info["hw_id"] in (1, 2, 3), "unknown hw_id %r" % info["hw_id"]
    assert info["max_comp_size"] == ota_pack.OTA_MAX_COMP_SIZE, (
        "max_comp_size=%d, expected %d" % (info["max_comp_size"], ota_pack.OTA_MAX_COMP_SIZE))
    assert info["max_raw_size"] == ota_pack.OTA_APP_SIZE, (
        "max_raw_size=%d, expected %d" % (info["max_raw_size"], ota_pack.OTA_APP_SIZE))
    assert info["upload_active"] is False, "stale upload session (received=%d)" % info["received"]
    assert info["received"] == 0
    # OTA_INFO computes both from the newest OK record: they must agree, and a
    # non-zero installed version implies that record is OK.
    assert info["installed_version"] == info["rollback_floor"], (
        "installed=%d floor=%d" % (info["installed_version"], info["rollback_floor"]))
    if info["installed_version"]:
        assert info["ok_state"] == META_OK, "installed=%d but ok_state=%s" % (
            info["installed_version"], info["ok_state_name"])
    assert info["meta_state_name"] in ("NONE", "IDLE", "PENDING", "OK", "FAIL")


# --------------------------------------------------------------------------
# OTA_START: header validation
# --------------------------------------------------------------------------

def _hw_other(info):
    return (info["hw_id"] % 255) + 1


_HEADER_CASES = [
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i), magic=0x12345678),
                 STATUS_ERR_HDR, id="bad-magic"),
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i), hdr_ver=2),
                 STATUS_ERR_HDR, id="bad-header-version"),
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i), fix_crc=False),
                 STATUS_ERR_HDR, id="bad-header-crc"),
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i), flags=0),
                 STATUS_ERR_SIG, id="unsigned-flag-cleared"),
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i), comp_size=0, raw_size=32),
                 STATUS_ERR_SIZE, id="zero-comp-size"),
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i),
                                       comp_size=ota_pack.OTA_MAX_COMP_SIZE + 1,
                                       raw_size=ota_pack.OTA_APP_SIZE),
                 STATUS_ERR_SIZE, id="comp-too-large"),
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i), comp_size=32, raw_size=0),
                 STATUS_ERR_SIZE, id="zero-raw-size"),
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i), comp_size=32,
                                       raw_size=ota_pack.OTA_APP_SIZE + 1),
                 STATUS_ERR_SIZE, id="raw-too-large"),
    pytest.param(lambda i: make_header(i["hw_id"], _base_version(i), comp_size=128, raw_size=64),
                 STATUS_ERR_SIZE, id="comp-larger-than-raw"),
    pytest.param(lambda i: make_header(_hw_other(i), _base_version(i)),
                 STATUS_ERR_HW, id="wrong-hw-id"),
    pytest.param(lambda i: make_header(i["hw_id"], 0),
                 STATUS_ERR_PARAM, id="zero-fw-version"),
]


@pytest.mark.parametrize("build,expected", _HEADER_CASES)
def test_start_rejects_malformed_header(dev, build, expected):
    info = dev.info()
    r = dev.cmd(ota_upload.CMD_OTA_START, build(info), timeout=2.0)
    st = r[0] if r else 0xFF
    assert st == expected, "START expected %s (0x%02x), got %s (0x%02x)" % (
        ota_upload.status_name(expected), expected, ota_upload.status_name(st), st)
    after = dev.info()
    assert after["upload_active"] is False, "a rejected START left a session active"


def test_start_rejects_version_below_rollback_floor(dev):
    info = dev.info()
    floor = info["rollback_floor"]
    if floor == 0:
        pytest.skip("factory image: rollback floor is 0, no lower version exists")
    hdr = make_header(info["hw_id"], floor - 1)
    r = dev.cmd(ota_upload.CMD_OTA_START, hdr, timeout=2.0)
    st = r[0] if r else 0xFF
    assert st == STATUS_ERR_ROLLBACK, (
        "version %d against floor %d: got %s (0x%02x), expected ERR_ROLLBACK" % (
            floor - 1, floor, ota_upload.status_name(st), st))
    assert dev.info()["upload_active"] is False


@pytest.mark.parametrize("length", [0, 63, 65, 128])
def test_start_requires_exactly_64_header_bytes(dev, length):
    info = dev.info()
    hdr = make_header(info["hw_id"], _base_version(info))
    payload = hdr[:length] if length <= 64 else hdr + b"\x00" * (length - 64)
    r = dev.cmd(ota_upload.CMD_OTA_START, payload, timeout=2.0)
    st = r[0] if r else 0xFF
    assert st == STATUS_ERR_PARAM, (
        "START with %d bytes: expected ERR_PARAM, got %s (0x%02x)" % (
            length, ota_upload.status_name(st), st))
    assert dev.info()["upload_active"] is False


def test_second_start_while_active_is_state_error(dev):
    info = dev.info()
    hdr = make_header(info["hw_id"], _base_version(info))
    assert dev.cmd(ota_upload.CMD_OTA_START, hdr, timeout=2.0)[0] == STATUS_OK
    try:
        r = dev.cmd(ota_upload.CMD_OTA_START, hdr, timeout=2.0)
        assert r[0] == STATUS_ERR_STATE, "second START: got %s" % ota_upload.status_name(r[0])
        assert dev.info()["upload_active"] is True
    finally:
        dev.abort()
    assert dev.info()["upload_active"] is False


# --------------------------------------------------------------------------
# OTA_DATA / OTA_APPLY / OTA_ABORT state machine
# --------------------------------------------------------------------------

def test_data_before_start_is_state_error(dev):
    st, received = _data(dev, 0, b"x")
    assert st == STATUS_ERR_STATE, "DATA without START: got %s" % ota_upload.status_name(st)
    assert received == 0, "received=%r before a START" % received


def test_data_error_paths_do_not_advance_received(dev):
    """Gap, empty, oversized and past-the-end frames are refused by code."""
    info = dev.info()
    # comp=raw=32 -> package total is 64 + 32 + 64 = 160 bytes.
    _start(dev, info, comp_size=32, raw_size=32)
    try:
        st, received = _data(dev, 1, b"abcd")             # offset gap
        assert (st, received) == (STATUS_ERR_OFFSET, 0), (
            "gap: got %s received=%r" % (ota_upload.status_name(st), received))

        st, received = _data(dev, 0, b"")                 # no payload after the 4 B offset
        assert (st, received) == (STATUS_ERR_PARAM, 0), (
            "empty DATA: got %s received=%r" % (ota_upload.status_name(st), received))

        st, received = _data(dev, 0, b"\x00" * (OTA_DATA_MAX + 1))
        assert (st, received) == (STATUS_ERR_PARAM, 0), (
            "oversized DATA: got %s received=%r" % (ota_upload.status_name(st), received))

        st, received = _data(dev, 0, bytes(OTA_DATA_MAX))  # first 128 bytes: accepted
        assert (st, received) == (STATUS_OK, OTA_DATA_MAX), (
            "in-order DATA: got %s received=%r" % (ota_upload.status_name(st), received))

        st, received = _data(dev, OTA_DATA_MAX, bytes(64))  # 128 + 64 > 160
        assert (st, received) == (STATUS_ERR_SIZE, OTA_DATA_MAX), (
            "past-the-end DATA: got %s received=%r" % (ota_upload.status_name(st), received))

        st, received = _data(dev, 0, b"abcd")             # still at received=128: stale offset
        assert (st, received) == (STATUS_ERR_OFFSET, OTA_DATA_MAX), (
            "rewind: got %s received=%r" % (ota_upload.status_name(st), received))

        mid = dev.info()
        assert mid["upload_active"] is True and mid["received"] == OTA_DATA_MAX, (
            "mid-session INFO: active=%s received=%d" % (mid["upload_active"], mid["received"]))
    finally:
        dev.abort()
    after = dev.info()
    assert after["upload_active"] is False and after["received"] == 0


def test_apply_with_incomplete_upload_keeps_session_and_firmware(dev):
    before = dev.info()
    _start(dev, before, comp_size=32, raw_size=32)        # 160-byte package
    try:
        st, received = _data(dev, 0, bytes(16))
        assert (st, received) == (STATUS_OK, 16), "DATA: %s received=%r" % (
            ota_upload.status_name(st), received)
        r = dev.cmd(ota_upload.CMD_OTA_APPLY, timeout=3.0)
        st = r[0] if r else 0xFF
        assert st == STATUS_ERR_SIZE, "APPLY on 16/160 bytes: got %s (0x%02x)" % (
            ota_upload.status_name(st), st)
        alive = dev.info()
        assert alive["upload_active"] is True, "APPLY refusal must keep the session"
        assert alive["received"] == 16
        assert alive["installed_version"] == before["installed_version"]
        assert alive["meta_seq"] == before["meta_seq"]
    finally:
        r = dev.cmd(ota_upload.CMD_OTA_ABORT, timeout=2.0)
        assert r[0] == STATUS_OK
    after = dev.info()
    assert after["upload_active"] is False and after["received"] == 0


def test_apply_rejects_crc_mismatch_without_touching_meta(dev):
    """A complete package whose payload CRC disagrees with its header.

    This is the APP-side gate that must fire before META is touched: APPLY
    answers ERR_CRC, drops the session, leaves installed_version / meta_seq /
    meta_state exactly as they were, and the device keeps running.
    """
    before = dev.info()
    comp = bytes((i * 7 + 13) & 0xFF for i in range(300))
    good_crc = zlib.crc32(comp) & 0xFFFFFFFF
    hdr = make_header(before["hw_id"], _base_version(before),
                      comp_size=len(comp), raw_size=len(comp),
                      raw_crc32=good_crc ^ 0xFFFFFFFF,     # mismatch too
                      comp_crc32=good_crc ^ 0xFFFFFFFF)    # broken on purpose
    pkg = hdr + comp + bytes(64)                           # APP does not check the signature
    assert len(pkg) == 64 + 300 + 64

    r = dev.cmd(ota_upload.CMD_OTA_START, hdr, timeout=2.0)
    assert r[0] == STATUS_OK, "START: %s" % ota_upload.status_name(r[0])
    try:
        offset = 0
        while offset < len(pkg):
            chunk = pkg[offset:offset + OTA_DATA_MAX]
            st, received = _data(dev, offset, chunk)
            assert (st, received) == (STATUS_OK, offset + len(chunk)), (
                "DATA at %d: got %s received=%r" % (offset, ota_upload.status_name(st), received))
            offset += len(chunk)
        r = dev.cmd(ota_upload.CMD_OTA_APPLY, timeout=3.0)
        st = r[0] if r else 0xFF
        assert st == STATUS_ERR_CRC, "APPLY with bad payload CRC: got %s (0x%02x)" % (
            ota_upload.status_name(st), st)
    finally:
        dev.abort()

    after = dev.info()
    assert after["status"] == STATUS_OK, "device stopped answering OTA_INFO"
    assert after["upload_active"] is False and after["received"] == 0
    assert after["installed_version"] == before["installed_version"], (
        "installed_version moved %d -> %d" % (before["installed_version"], after["installed_version"]))
    assert after["meta_seq"] == before["meta_seq"], "a CRC failure appended a META record"
    assert (after["meta_state"], after["meta_flags"]) == (before["meta_state"], before["meta_flags"])


# --------------------------------------------------------------------------
# opt-in: bootloader rejection (device resets, META gains a FAIL record)
# --------------------------------------------------------------------------

@pytest.mark.slow
def test_bootloader_rejects_bad_signature_and_boots_installed_app(dev):
    if os.environ.get("KM_OTA_BOOT_REJECT") != "1":
        pytest.skip("opt-in: set KM_OTA_BOOT_REJECT=1 (device resets; appends a FAIL record to META)")
    before = dev.info()
    version = _base_version(before) + 1
    comp = bytes((i * 11 + 5) & 0xFF for i in range(300))
    crc = zlib.crc32(comp) & 0xFFFFFFFF
    hdr = make_header(before["hw_id"], version, comp_size=len(comp), raw_size=len(comp),
                      raw_crc32=crc, comp_crc32=crc)
    pkg = hdr + comp + bytes([0xA5]) * 64      # deliberately not an Ed25519 signature

    r = dev.cmd(ota_upload.CMD_OTA_START, hdr, timeout=2.0)
    assert r[0] == STATUS_OK, "START: %s" % ota_upload.status_name(r[0])
    offset = 0
    while offset < len(pkg):
        chunk = pkg[offset:offset + OTA_DATA_MAX]
        st, received = _data(dev, offset, chunk)
        assert (st, received) == (STATUS_OK, offset + len(chunk)), (
            "DATA at %d: got %s received=%r" % (offset, ota_upload.status_name(st), received))
        offset += len(chunk)
    r = dev.cmd(ota_upload.CMD_OTA_APPLY, timeout=3.0)
    assert r and r[0] == STATUS_OK, "APP-side APPLY should accept (CRC matches): got %r" % (r,)

    # APPLY schedules the reset 500 ms out so its reply can drain. Anything
    # that answers before then is still the old APP showing the PENDING record
    # it just wrote — the bootloader's verdict is only there after the reset.
    time.sleep(1.0)
    rebind = os.environ.get("KM_OTA_XHCI_REBIND") or None
    started = time.time()
    next_rebind = started + 4.0 if rebind else None
    after = None
    while time.time() - started < 60.0:
        t = time.time() - started
        try:
            info = dev.reopen(timeout=2.0)
        except Exception:  # noqa: BLE001 - port still re-enumerating
            # Rebind can land while the board is still early in its reset and
            # the controller wedges again, so keep retrying while the port
            # stays silent instead of rebinding only once.
            if next_rebind is not None and time.time() >= next_rebind:
                next_rebind = time.time() + 10.0
                print("boot-reject: port silent for %.1fs, rebinding xHCI %s" % (t, rebind))
                if not ota_upload.rebind_xhci(rebind):
                    print("  xHCI rebind failed (needs passwordless sudo)")
            time.sleep(0.2)
            continue
        if (info["installed_version"] == before["installed_version"]
                and info["meta_state"] != META_PENDING):
            after = info
            break
        time.sleep(0.3)

    assert after is not None, (
        "device did not come back on installed_version=%d after a bad-signature package"
        % before["installed_version"])
    # Rejecting the package must not produce a new OK record: ok_state stays
    # what it was before (OK on a board that already completed an update,
    # NONE on a factory-blank META left by an ISP full-image flash).
    assert after["ok_state"] == before["ok_state"], (
        "bootloader rejection changed the newest OK record: ok_state %s -> %s"
        % (before["ok_state_name"], after["ok_state_name"]))
    assert after["meta_state"] == META_FAIL, (
        "BOOT should record FAIL for an unsigned package, got %s" % after["meta_state_name"])
    assert after["meta_flags"] == 0, "APP must not be erased before the signature check"
    assert after["meta_seq"] == before["meta_seq"] + 2, (
        "META seq %d -> %d, expected a PENDING record and a FAIL record"
        % (before["meta_seq"], after["meta_seq"]))
    # The fallback APP is alive on the CH9329 channel as well.
    r = dev.cmd(0x01, timeout=2.0)
    assert r and len(r) >= 8, "APP did not answer GET_INFO after the fallback boot"


# --------------------------------------------------------------------------
# opt-in: full signed update
# --------------------------------------------------------------------------

@pytest.mark.slow
def test_signed_package_end_to_end(dev):
    pkg_path = os.environ.get("KM_OTA_PKG")
    if not pkg_path:
        pytest.skip("opt-in: set KM_OTA_PKG=/path/to/signed.ota (bench board flashes and reboots)")
    pkg_bytes = pathlib.Path(pkg_path).read_bytes()
    d = ota_pack.parse_package(pkg_bytes)
    before = dev.info()
    assert d["hw_id"] == before["hw_id"], (
        "package hw_id=%d, device hw_id=%d" % (d["hw_id"], before["hw_id"]))
    assert d["fw_version"] >= before["rollback_floor"], (
        "package version %d is below the device rollback floor %d"
        % (d["fw_version"], before["rollback_floor"]))

    dev.close()                    # one reader on the tty: do_upload owns it now
    import types
    args = types.SimpleNamespace(
        pkg=str(pkg_path), pubkey=None, chunk=128, port=dev.preferred, addr=0,
        timeout=3.0, wait=ota_upload.PROBE_TIMEOUT, reboot_timeout=ota_upload.REBOOT_TIMEOUT,
        xhci_rebind=os.environ.get("KM_OTA_XHCI_REBIND") or None,
    )
    rc = ota_upload.do_upload(args)
    assert rc == 0, "ota_upload.do_upload returned %r" % (rc,)

    after = dev.reopen(timeout=10.0)
    assert after["installed_version"] == d["fw_version"], (
        "device reports installed=%d, package fw_version=%d"
        % (after["installed_version"], d["fw_version"]))
    assert after["ok_state"] == META_OK and after["meta_state"] == META_OK, (
        "META after a successful update: state=%s ok_state=%s flags=0x%02x"
        % (after["meta_state_name"], after["ok_state_name"], after["meta_flags"]))
    assert after["upload_active"] is False and after["received"] == 0
