"""Hardware-free OTA contract checks (formula layer).

Three parties have to agree on one set of numbers: the bootloader, the APP and
the host tools (``tools/ota_pack.py`` / ``tools/ota_upload.py``). The tools are
Python, the consumers are C — a constant changed on one side only is silent
until an update is already half-way through STAGING.

This file pins the contract without touching a board:

* ``APP/include/ota.h`` constants against the Python tools (partition map,
  64-byte header, CH9329 OTA command bytes, status codes, reply sizes);
* the partition arithmetic itself — APP ends exactly where STAGING starts and
  STAGING stops before the pair-config page at 0x6A000 (the bug fixed in
  79e8fab: a 168K map that reached 0x6BFFF would overwrite it);
* package round trip and tamper rejection (header CRC, compressed-payload
  CRC32, payload SHA-512, Ed25519 signature, signed flag, truncation);
* the development key committed to the repo is *not* the release key embedded
  in ``boot/ota_pubkey.h``, and a package it signs is refused by the
  bootloader's public key.
"""
from __future__ import annotations

import hashlib
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path

import pytest

from tools import ota_pack, ota_upload

pytestmark = pytest.mark.formula

ROOT = Path(__file__).resolve().parents[2]
OTA_H = ROOT / "APP" / "include" / "ota.h"
PUBKEY_H = ROOT / "boot" / "ota_pubkey.h"
DEV_SEED = ROOT / "tools" / "ota_devkey.seed"
OTA_PACK_PY = ROOT / "tools" / "ota_pack.py"


# --------------------------------------------------------------------------
# helpers
# --------------------------------------------------------------------------

def _c_defines() -> dict:
    """Numeric ``#define OTA_*`` macros from APP/include/ota.h.

    Simple enough for this header: literals with a UL/u suffix and arithmetic
    over earlier macros. Function-like macros (OTA_FLASH_PHYS(addr)) and the
    empty include guard are skipped by the pattern.
    """
    env: dict = {}
    for line in OTA_H.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^\s*#define\s+((?:OTA|CMD_OTA)_[A-Z0-9_]+)\s+(\S.*)$", line)
        if not m:
            continue
        name, expr = m.group(1), m.group(2)
        expr = re.sub(r"/\*.*?\*/", "", expr)
        expr = re.sub(r"//.*$", "", expr).strip()
        expr = re.sub(r"([0-9a-fA-Fx]+)[uUlL]+\b", r"\1", expr)
        try:
            env[name] = int(eval(expr, {"__builtins__": {}}, dict(env)))
        except Exception:  # noqa: BLE001 - a macro we do not need (e.g. casts)
            continue
    return env


def _pubkey_from_header(path: Path) -> bytes:
    text = path.read_text(encoding="utf-8")
    return bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})u", text))


def _seed() -> bytes:
    return ota_pack._load_seed(str(DEV_SEED))


def _pattern(size: int) -> bytes:
    return bytes((i * 7 + 13) & 0xFF for i in range(size))


C = _c_defines()
PUBKEY = _pubkey_from_header(PUBKEY_H)


# --------------------------------------------------------------------------
# C header vs Python tools
# --------------------------------------------------------------------------

def test_partition_constants_match_python_tool():
    """The packer's layout constants are the C header's, number for number."""
    pairs = [
        ("OTA_BOOT_BASE", ota_pack.OTA_BOOT_BASE),
        ("OTA_BOOT_SIZE", ota_pack.OTA_BOOT_SIZE),
        ("OTA_META_BASE", ota_pack.OTA_META_BASE),
        ("OTA_META_SIZE", ota_pack.OTA_META_SIZE),
        ("OTA_APP_BASE", ota_pack.OTA_APP_BASE),
        ("OTA_APP_SIZE", ota_pack.OTA_APP_SIZE),
        ("OTA_STAGING_BASE", ota_pack.OTA_STAGING_BASE),
        ("OTA_STAGING_SIZE", ota_pack.OTA_STAGING_SIZE),
        ("OTA_MAX_COMP_SIZE", ota_pack.OTA_MAX_COMP_SIZE),
        ("OTA_HDR_MAGIC", ota_pack.OTA_HDR_MAGIC),
        ("OTA_HDR_VERSION", ota_pack.OTA_HDR_VERSION),
        ("OTA_HDR_FLAG_SIGNED", ota_pack.OTA_HDR_FLAG_SIGNED),
        ("OTA_HDR_SIZE", ota_pack.OTA_HDR_SIZE),
        ("OTA_SIG_SIZE", ota_pack.OTA_SIG_SIZE),
    ]
    mismatches = [
        "%s: ota.h=0x%x ota_pack=0x%x" % (name, C[name], py)
        for name, py in pairs if C.get(name) != py
    ]
    assert not mismatches, "; ".join(mismatches)


def test_partition_arithmetic_has_no_overlap_and_no_gap():
    """The map is a chain: BOOT|META|APP|STAGING, then the config pages.

    STAGING must end before 0x6A000 (BLE pair config page) — the 168K layout
    that reached 0x6BFFF would have let an update overwrite the ECM IP pages.
    """
    boot_end = C["OTA_BOOT_BASE"] + C["OTA_BOOT_SIZE"]
    meta_end = C["OTA_META_BASE"] + C["OTA_META_SIZE"]
    app_end = C["OTA_APP_BASE"] + C["OTA_APP_SIZE"]
    staging_end = C["OTA_STAGING_BASE"] + C["OTA_STAGING_SIZE"]

    assert boot_end == C["OTA_META_BASE"]
    assert meta_end == C["OTA_APP_BASE"]
    assert app_end == C["OTA_STAGING_BASE"], (
        "APP ends at 0x%x, STAGING starts at 0x%x — a gap or overlap"
        % (app_end, C["OTA_STAGING_BASE"]))
    assert staging_end <= 0x6A000, (
        "STAGING ends at 0x%x, past the BLE pair-config page at 0x6A000"
        % staging_end)
    assert C["OTA_MAX_COMP_SIZE"] == C["OTA_STAGING_SIZE"] - C["OTA_HDR_SIZE"] - C["OTA_SIG_SIZE"]
    assert C["OTA_HDR_SIZE"] + C["OTA_SIG_SIZE"] + C["OTA_MAX_COMP_SIZE"] == C["OTA_STAGING_SIZE"]


def test_ota_command_bytes_match_host_tool():
    """CH9329 OTA commands 0x40..0x44 are one contract shared with the App."""
    pairs = [
        ("CMD_OTA_INFO", ota_upload.CMD_OTA_INFO),
        ("CMD_OTA_START", ota_upload.CMD_OTA_START),
        ("CMD_OTA_DATA", ota_upload.CMD_OTA_DATA),
        ("CMD_OTA_APPLY", ota_upload.CMD_OTA_APPLY),
        ("CMD_OTA_ABORT", ota_upload.CMD_OTA_ABORT),
    ]
    assert [C[n] for n, _ in pairs] == [0x40, 0x41, 0x42, 0x43, 0x44]
    mismatches = [
        "%s: ota.h=0x%02x ota_upload=0x%02x" % (name, C[name], py)
        for name, py in pairs if C.get(name) != py
    ]
    assert not mismatches, "; ".join(mismatches)
    assert C["OTA_PROTO_VERSION"] == 1


def test_status_codes_match_host_tool():
    """Every C status code has a name in the host tool, with the same value."""
    c_status = {
        name: val for name, val in C.items()
        if name.startswith("OTA_STATUS_")
    }
    assert c_status["OTA_STATUS_OK"] == 0x00
    assert c_status["OTA_STATUS_ERR_HASH"] == 0x0C, "status codes are a wire contract"
    missing = sorted(
        "%s=0x%02x" % (name, val) for name, val in c_status.items()
        if val not in ota_upload.OTA_STATUS_NAMES
    )
    assert not missing, "host tool has no name for: " + ", ".join(missing)
    # 0x00..0x0C must be contiguous: the host prints them by value.
    for value in range(0x00, 0x0D):
        assert value in ota_upload.OTA_STATUS_NAMES, "status 0x%02x unnamed" % value


def test_data_frame_and_reply_sizes():
    """MTU math and reply parsers agree with the reply lengths in ota.h.

    ATT MTU 247 gives 244 B per GATT write; the CH9329 frame header+checksum is
    6 B and DATA carries a 4 B offset, so the most a single frame could hold is
    234 B. OTA_DATA_MAX must stay under that and under the 255 B frame limit.
    """
    frame_overhead = 6
    mtu_payload = 247 - 3
    max_data = mtu_payload - frame_overhead - C["OTA_DATA_HDR_LEN"]
    assert max_data == 234
    assert 1 <= C["OTA_DATA_MAX"] <= max_data
    assert C["OTA_DATA_HDR_LEN"] + C["OTA_DATA_MAX"] + frame_overhead <= 255

    # parse_info() expects the 32-byte reply ota.h documents.
    assert C["OTA_INFO_REPLY_LEN"] == 32
    assert C["OTA_DATA_REPLY_LEN"] == 5
    reply = struct.pack(
        "<4B5I4BI",
        0x00, C["OTA_PROTO_VERSION"], 3, 0x01,
        1234, 1234, C["OTA_MAX_COMP_SIZE"], C["OTA_APP_SIZE"], 4096,
        C["OTA_STATE_OK"], 0, C["OTA_STATE_OK"], 0, 42,
    )
    assert len(reply) == C["OTA_INFO_REPLY_LEN"] == 32
    info = ota_upload.parse_info(reply)
    assert info["status_name"] == "OK"
    assert info["upload_active"] is True
    assert info["installed_version"] == info["rollback_floor"] == 1234
    assert info["max_comp_size"] == C["OTA_MAX_COMP_SIZE"]
    assert info["received"] == 4096
    assert info["meta_state_name"] == "OK" and info["meta_seq"] == 42


# --------------------------------------------------------------------------
# package build / parse / verify
# --------------------------------------------------------------------------

def test_package_roundtrip_and_signature():
    raw = _pattern(4096)
    seed = _seed()
    pkg = ota_pack.build_package(raw, hw_id=3, fw_version=42, seed=seed)

    d = ota_pack.parse_package(pkg)
    assert d["hdr_ver"] == 1 and d["hw_id"] == 3 and d["fw_version"] == 42
    assert d["flags"] & ota_pack.OTA_HDR_FLAG_SIGNED
    assert d["raw_size"] == len(raw)
    assert d["comp_size"] == len(d["comp"])
    assert len(pkg) == 64 + d["comp_size"] + 64
    assert d["raw_crc32"] == zlib.crc32(raw) & 0xFFFFFFFF
    assert d["comp_crc32"] == zlib.crc32(d["comp"]) & 0xFFFFFFFF
    assert d["payload_hash"] == hashlib.sha512(d["comp"]).digest()[:32]
    assert ota_pack.decompress(d["comp"], d["raw_size"]) == raw

    verified = ota_pack.verify_package(pkg, ota_pack.ed25519_public(seed))
    assert verified["sig"] == d["sig"]
    # Deterministic signature: same inputs -> same bytes (no nonce RNG).
    assert ota_pack.build_package(raw, hw_id=3, fw_version=42, seed=seed) == pkg


def _corrupt(pkg: bytes, where: str) -> bytes:
    b = bytearray(pkg)
    if where == "magic":
        b[0] ^= 0xFF
    elif where == "header_crc":
        b[28] ^= 0x01                      # hdr_crc32 field
    elif where == "version":
        b[8] ^= 0x01                       # fw_version, header CRC no longer matches
    elif where == "payload":
        b[64] ^= 0x01                      # first compressed byte
    elif where == "signature":
        b[-1] ^= 0x01
    elif where == "truncate":
        b = b[:-1]
    elif where == "append":
        b += b"\x00"
    elif where == "unsigned":
        # Clear the signed flag and repair hdr_crc32 so only the flag check can
        # reject it: a package without a signature must never be accepted.
        b[6] = 0
        b[7] = 0
        crc = zlib.crc32(bytes(b[:28])) & 0xFFFFFFFF
        b[28:32] = struct.pack("<I", crc)
    else:                                  # pragma: no cover
        raise AssertionError("unknown corruption %r" % where)
    return bytes(b)


@pytest.mark.parametrize("where,needle", [
    ("magic", "bad magic"),
    ("header_crc", "header CRC mismatch"),
    ("version", "header CRC mismatch"),
    ("payload", "CRC mismatch"),
    ("signature", "signature mismatch"),
    ("truncate", "package length"),
    ("append", "package length"),
    ("unsigned", "not signed"),
])
def test_tampered_package_is_rejected(where, needle):
    seed = _seed()
    pkg = ota_pack.build_package(_pattern(512), hw_id=3, fw_version=7, seed=seed)
    bad = _corrupt(pkg, where)
    with pytest.raises(ValueError) as exc:
        ota_pack.verify_package(bad, ota_pack.ed25519_public(seed))
    assert needle in str(exc.value), "%s: got %r" % (where, str(exc.value))


def test_payload_change_with_matching_crc_still_fails_signature():
    """Even a payload edit that also repairs comp_crc32 must trip the signature."""
    seed = _seed()
    pkg = bytearray(ota_pack.build_package(_pattern(512), hw_id=3, fw_version=7, seed=seed))
    comp = bytes(pkg[64:64 + ota_pack.parse_package(bytes(pkg))["comp_size"]])
    new_comp = comp[:10] + bytes([comp[10] ^ 0x01]) + comp[11:]
    pkg[64:64 + len(comp)] = new_comp
    crc = zlib.crc32(new_comp) & 0xFFFFFFFF
    pkg[24:28] = struct.pack("<I", crc)        # comp_crc32 now matches the edit
    crc_hdr = zlib.crc32(bytes(pkg[:28])) & 0xFFFFFFFF
    pkg[28:32] = struct.pack("<I", crc_hdr)    # header CRC repaired too
    with pytest.raises(ValueError) as exc:
        ota_pack.verify_package(bytes(pkg), ota_pack.ed25519_public(seed))
    assert "Ed25519 signature mismatch" in str(exc.value) or "SHA-512 mismatch" in str(exc.value)


def test_packer_refuses_images_that_do_not_fit():
    seed = _seed()
    with pytest.raises(ValueError):
        ota_pack.build_package(b"", hw_id=3, fw_version=1, seed=seed)
    with pytest.raises(ValueError):
        ota_pack.build_package(_pattern(ota_pack.OTA_APP_SIZE + 1), hw_id=3, fw_version=1, seed=seed)
    # Random data does not compress: the STAGING limit must bite before the
    # package can be constructed.
    import random
    rnd = random.Random(7)
    incompressible = bytes(rnd.randrange(256) for _ in range(ota_pack.OTA_MAX_COMP_SIZE + 1024))
    assert len(incompressible) <= ota_pack.OTA_APP_SIZE
    with pytest.raises(ValueError):
        ota_pack.build_package(incompressible, hw_id=3, fw_version=1, seed=seed)


def test_full_image_layout():
    boot = b"\x11" * 128
    app = b"\x22" * 256
    img = ota_pack.build_full_image(boot, app)
    assert len(img) == ota_pack.OTA_STAGING_BASE
    assert img[:128] == boot
    assert img[ota_pack.OTA_APP_BASE:ota_pack.OTA_APP_BASE + 256] == app
    # META is erased and the gap between APP and STAGING is left blank.
    assert img[ota_pack.OTA_META_BASE:ota_pack.OTA_APP_BASE] == b"\xff" * ota_pack.OTA_META_SIZE
    assert img[ota_pack.OTA_APP_BASE + 256:] == b"\xff" * (ota_pack.OTA_STAGING_BASE - ota_pack.OTA_APP_BASE - 256)
    with pytest.raises(ValueError):
        ota_pack.build_full_image(b"\x00" * (ota_pack.OTA_BOOT_SIZE + 1), app)
    with pytest.raises(ValueError):
        ota_pack.build_full_image(boot, b"\x00" * (ota_pack.OTA_APP_SIZE + 1))


# --------------------------------------------------------------------------
# key hygiene
# --------------------------------------------------------------------------

def test_dev_key_is_not_the_release_key():
    """A package signed with the committed dev key must fail the release key.

    This is the trust boundary the bootloader's embedded public key draws; if
    tools/ota_devkey.seed ever matched boot/ota_pubkey.h, CI builds would ship
    with a signing key that is public in git.
    """
    dev_pub = ota_pack.ed25519_public(_seed())
    assert len(PUBKEY) == 32
    assert dev_pub != PUBKEY, "tools/ota_devkey.seed signs for the release pubkey"

    pkg = ota_pack.build_package(_pattern(256), hw_id=3, fw_version=1, seed=_seed())
    with pytest.raises(ValueError) as exc:
        ota_pack.verify_package(pkg, PUBKEY)
    assert "Ed25519 signature mismatch" in str(exc.value)


def test_keycheck_gate_accepts_matching_header_and_rejects_release_header():
    """CI gates release packaging on `ota_pack.py keycheck --header`.

    Run it once against a header generated from the dev key (must say OK) and
    once against the release header (must refuse), so the gate itself cannot
    silently invert.
    """
    import tempfile
    seed = _seed()
    pub = ota_pack.ed25519_public(seed)
    lines = ["static const uint8_t ota_pubkey[32] = {"]
    lines.append("    " + ", ".join("0x%02xu" % b for b in pub[:16]) + ",")
    lines.append("    " + ", ".join("0x%02xu" % b for b in pub[16:]))
    lines.append("};")
    tmp = tempfile.mkdtemp(prefix="km-ota-")
    dev_header = Path(tmp) / "dev_pubkey.h"
    dev_header.write_text("\n".join(lines), encoding="utf-8")

    ok = subprocess.run(
        [sys.executable, str(OTA_PACK_PY), "keycheck", "--seed", str(DEV_SEED), "--header", str(dev_header)],
        capture_output=True, text=True, timeout=60,
    )
    assert ok.returncode == 0 and ok.stdout.startswith("OK:"), ok.stdout + ok.stderr

    bad = subprocess.run(
        [sys.executable, str(OTA_PACK_PY), "keycheck", "--seed", str(DEV_SEED), "--header", str(PUBKEY_H)],
        capture_output=True, text=True, timeout=60,
    )
    assert bad.returncode == 1 and "MISMATCH" in bad.stdout, bad.stdout + bad.stderr


def test_pack_selftest_passes():
    """Ed25519 RFC 8032 vector and DEFLATE round trip, as CI ships them."""
    proc = subprocess.run([sys.executable, str(OTA_PACK_PY), "selftest"],
                          capture_output=True, text=True, timeout=120)
    assert proc.returncode == 0 and "selftest OK" in proc.stdout, proc.stdout + proc.stderr
