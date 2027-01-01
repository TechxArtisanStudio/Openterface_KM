#!/usr/bin/env python3
"""Route I OTA package tool: keygen, compress, sign, inspect.

Package layout (written verbatim to the STAGING partition):
    [ 64B header ][ comp_size bytes raw DEFLATE ][ 64B Ed25519 signature ]

The Ed25519 signature covers the 64-byte header.  The header carries the
SHA-512 digest of the compressed payload, CRC32s of payload and image and the
monotonic fw_version checked by the bootloader for anti-rollback.

Zero third-party dependencies: compression is standard raw DEFLATE (zlib,
wbits=-15; the bootloader has its own inflate) and Ed25519 (RFC 8032 reference
arithmetic) is implemented in pure Python so the packer runs anywhere.  Signing
is slow (a second or two), which is fine for a release tool.

Usage:
    ota_pack.py keygen --seed-out tools/ota_devkey.seed --header-out boot/ota_pubkey.h
    ota_pack.py pack --app app.bin --hw-id 3 --version 7 --seed tools/ota_devkey.seed -o fw.ota
    ota_pack.py info fw.ota
    ota_pack.py combine --boot boot.bin --app app.bin -o full.bin   # ROM ISP image
    ota_pack.py keycheck --seed release.seed --header boot/ota_pubkey.h
    ota_pack.py selftest
"""
import argparse
import hashlib
import os
import re
import struct
import sys
import zlib

# ---------------------------------------------------------------------------
# Shared constants (must match APP/include/ota.h)
# ---------------------------------------------------------------------------
OTA_HDR_MAGIC = 0x544F4D4B       # "KMOT"
OTA_HDR_VERSION = 1
OTA_HDR_FLAG_SIGNED = 0x0001
OTA_HDR_SIZE = 64
OTA_SIG_SIZE = 64
OTA_BOOT_BASE = 0x0000
OTA_BOOT_SIZE = 0x6000           # 24K
OTA_META_BASE = 0x6000           # 4K append-only update log
OTA_META_SIZE = 0x1000
OTA_APP_BASE = 0x7000            # application link/load address
OTA_APP_SIZE = 0x3C000           # 240K
OTA_STAGING_BASE = 0x43000       # 156K, ends at 0x69FFF; 0x6A000 is the BLE
                                 # pair config page and 0x6B000/0x6C000 are the
                                 # ECM IP config pages (never touched by OTA)
OTA_STAGING_SIZE = 0x27000
OTA_MAX_COMP_SIZE = OTA_STAGING_SIZE - OTA_HDR_SIZE - OTA_SIG_SIZE

HDR_FMT = "<IBBHIIIIII32s"    # magic, ver, hw, flags, ver, raw, comp, rawcrc, compcrc, hdrcrc, hash
assert struct.calcsize(HDR_FMT) == OTA_HDR_SIZE, struct.calcsize(HDR_FMT)


# ---------------------------------------------------------------------------
# Compression: raw DEFLATE (RFC 1951, zlib wbits=-15)
# ---------------------------------------------------------------------------
def _compress(data: bytes) -> bytes:
    """Raw DEFLATE stream, no zlib/gzip wrapper (decoded by boot/inflate.c)."""
    co = zlib.compressobj(9, zlib.DEFLATED, -15)
    return co.compress(data) + co.flush()


def decompress(comp: bytes, raw_size: int) -> bytes:
    out = zlib.decompress(comp, -15)
    if len(out) != raw_size:
        raise ValueError("decompressed size %d != expected %d" % (len(out), raw_size))
    return out


# ---------------------------------------------------------------------------
# Ed25519 (RFC 8032 reference arithmetic)
# ---------------------------------------------------------------------------
_Q = 2 ** 255 - 19
_L = 2 ** 252 + 27742317777372353535851937790883648493


def _inv(x: int) -> int:
    return pow(x, _Q - 2, _Q)


_D = (-121665 * _inv(121666)) % _Q
_I = pow(2, (_Q - 1) // 4, _Q)


def _xrecover(y: int) -> int:
    xx = (y * y - 1) * _inv(_D * y * y + 1) % _Q
    x = pow(xx, (_Q + 3) // 8, _Q)
    if (x * x - xx) % _Q != 0:
        x = (x * _I) % _Q
    if x % 2 != 0:
        x = _Q - x
    return x


_BY = 4 * _inv(5) % _Q
_B = [_xrecover(_BY) % _Q, _BY]


def _edwards(P, Q):
    x1, y1 = P
    x2, y2 = Q
    x3 = (x1 * y2 + x2 * y1) * _inv(1 + _D * x1 * x2 * y1 * y2) % _Q
    y3 = (y1 * y2 + x1 * x2) * _inv(1 - _D * x1 * x2 * y1 * y2) % _Q
    return [x3 % _Q, y3 % _Q]


def _scalarmult(P, e: int):
    if e == 0:
        return [0, 1]
    Q = _scalarmult(P, e // 2)
    Q = _edwards(Q, Q)
    if e & 1:
        Q = _edwards(Q, P)
    return Q


def _encodepoint(P) -> bytes:
    x, y = P
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def _decodepoint(s: bytes):
    y = int.from_bytes(s, "little") & ((1 << 255) - 1)
    x = _xrecover(y)
    if (x & 1) != (s[31] >> 7):
        x = _Q - x
    return [x, y]


def ed25519_public(seed: bytes) -> bytes:
    if len(seed) != 32:
        raise ValueError("seed must be 32 bytes")
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= (1 << 254)
    return _encodepoint(_scalarmult(_B, a))


def ed25519_sign(msg: bytes, seed: bytes) -> bytes:
    if len(seed) != 32:
        raise ValueError("seed must be 32 bytes")
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= (1 << 254)
    prefix = h[32:]
    r = int.from_bytes(hashlib.sha512(prefix + msg).digest(), "little") % _L
    R = _encodepoint(_scalarmult(_B, r))
    A = _encodepoint(_scalarmult(_B, a))
    k = int.from_bytes(hashlib.sha512(R + A + msg).digest(), "little") % _L
    S = (r + k * a) % _L
    return R + S.to_bytes(32, "little")


def ed25519_verify(sig: bytes, msg: bytes, public: bytes) -> bool:
    if len(sig) != 64 or len(public) != 32:
        return False
    try:
        R = _decodepoint(sig[:32])
        A = _decodepoint(public)
    except Exception:
        return False
    S = int.from_bytes(sig[32:], "little")
    if S >= _L:
        return False
    h = int.from_bytes(hashlib.sha512(sig[:32] + public + msg).digest(), "little") % _L
    return _scalarmult(_B, S) == _edwards(R, _scalarmult(A, h))


# ---------------------------------------------------------------------------
# Package build / parse
# ---------------------------------------------------------------------------
def build_package(app_bin: bytes, hw_id: int, fw_version: int, seed: bytes,
                  compress: bool = True) -> bytes:
    raw = bytes(app_bin)
    if not raw:
        raise ValueError("empty application image")
    if len(raw) > OTA_APP_SIZE:
        raise ValueError("application too large: %d > %d" % (len(raw), OTA_APP_SIZE))
    comp = _compress(raw) if compress else raw
    if len(comp) > OTA_MAX_COMP_SIZE:
        raise ValueError("compressed image too large: %d > %d (ratio %.1f%%)"
                         % (len(comp), OTA_MAX_COMP_SIZE, 100.0 * len(comp) / len(raw)))
    payload_hash = hashlib.sha512(comp).digest()[:32]
    head = struct.pack("<IBBHIIIII", OTA_HDR_MAGIC, OTA_HDR_VERSION, hw_id & 0xFF,
                       OTA_HDR_FLAG_SIGNED, fw_version & 0xFFFFFFFF, len(raw), len(comp),
                       zlib.crc32(raw) & 0xFFFFFFFF, zlib.crc32(comp) & 0xFFFFFFFF)
    hdr_crc = zlib.crc32(head) & 0xFFFFFFFF
    hdr = head + struct.pack("<I", hdr_crc) + payload_hash
    assert len(hdr) == OTA_HDR_SIZE
    sig = ed25519_sign(hdr, seed)
    pkg = hdr + comp + sig
    assert len(pkg) == OTA_HDR_SIZE + len(comp) + OTA_SIG_SIZE
    return pkg


def parse_package(pkg: bytes) -> dict:
    if len(pkg) < OTA_HDR_SIZE:
        raise ValueError("package too short")
    (magic, ver, hw, flags, fwver, raw_size, comp_size, raw_crc, comp_crc,
     hdr_crc, payload_hash) = struct.unpack(HDR_FMT, pkg[:OTA_HDR_SIZE])
    if magic != OTA_HDR_MAGIC:
        raise ValueError("bad magic 0x%08x" % magic)
    calc = zlib.crc32(pkg[:28]) & 0xFFFFFFFF
    if calc != hdr_crc:
        raise ValueError("header CRC mismatch")
    total = OTA_HDR_SIZE + comp_size + OTA_SIG_SIZE
    if len(pkg) != total:
        raise ValueError("package length %d != declared %d" % (len(pkg), total))
    comp = pkg[OTA_HDR_SIZE:OTA_HDR_SIZE + comp_size]
    sig = pkg[OTA_HDR_SIZE + comp_size:]
    return {
        "hdr_ver": ver, "hw_id": hw, "flags": flags, "fw_version": fwver,
        "raw_size": raw_size, "comp_size": comp_size, "raw_crc32": raw_crc,
        "comp_crc32": comp_crc, "hdr_crc32": hdr_crc,
        "payload_hash": payload_hash, "comp": comp, "sig": sig,
        "hdr": pkg[:OTA_HDR_SIZE], "ratio": comp_size / raw_size if raw_size else 0.0,
    }


def verify_package(pkg: bytes, public: bytes) -> dict:
    d = parse_package(pkg)
    if (zlib.crc32(d["comp"]) & 0xFFFFFFFF) != d["comp_crc32"]:
        raise ValueError("compressed payload CRC mismatch")
    if hashlib.sha512(d["comp"]).digest()[:32] != d["payload_hash"]:
        raise ValueError("payload SHA-512 mismatch")
    if d["flags"] & OTA_HDR_FLAG_SIGNED == 0:
        raise ValueError("package is not signed")
    if not ed25519_verify(d["sig"], d["hdr"], public):
        raise ValueError("Ed25519 signature mismatch")
    return d


# ---------------------------------------------------------------------------
# Full image for the ROM ISP (BOOT + erased META + APP)
# ---------------------------------------------------------------------------
def build_full_image(boot_bin: bytes, app_bin: bytes) -> bytes:
    """Lay out a full flash image for wchisp / the ROM ISP.

    BOOT at 0x0000, the META page left erased (0xFF: factory state, the
    bootloader then trusts APP), APP at OTA_APP_BASE.  The bootloader refuses
    to start an APP whose CRC does not match the newest OK record, so flashing
    a new APP over an old META log has to erase META - which is exactly what
    this layout does.
    """
    if not boot_bin or len(boot_bin) > OTA_BOOT_SIZE:
        raise ValueError("boot image size %d out of range (1..%d)" % (len(boot_bin), OTA_BOOT_SIZE))
    if not app_bin or len(app_bin) > OTA_APP_SIZE:
        raise ValueError("app image size %d out of range (1..%d)" % (len(app_bin), OTA_APP_SIZE))
    img = bytearray(b"\xff" * OTA_STAGING_BASE)
    img[OTA_BOOT_BASE:OTA_BOOT_BASE + len(boot_bin)] = boot_bin
    img[OTA_APP_BASE:OTA_APP_BASE + len(app_bin)] = app_bin
    return bytes(img)


def _cmd_combine(args):
    with open(args.boot, "rb") as f:
        boot_bin = f.read()
    with open(args.app, "rb") as f:
        app_bin = f.read()
    img = build_full_image(boot_bin, app_bin)
    with open(args.out, "wb") as f:
        f.write(img)
    print("combined %s (%d B) + %s (%d B) -> %s (%d B): boot 0x%x-0x%x, meta erased 0x%x-0x%x, "
          "app 0x%x-0x%x, %d B staging gap"
          % (args.boot, len(boot_bin), args.app, len(app_bin), args.out, len(img),
             OTA_BOOT_BASE, OTA_BOOT_BASE + len(boot_bin) - 1,
             OTA_META_BASE, OTA_META_BASE + OTA_META_SIZE - 1,
             OTA_APP_BASE, OTA_APP_BASE + len(app_bin) - 1,
             OTA_STAGING_BASE - (OTA_APP_BASE + len(app_bin))))


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def _cmd_keygen(args):
    seed = os.urandom(32)
    with open(args.seed_out, "w") as f:
        f.write(seed.hex() + "\n")
        f.write("# Route I OTA development signing seed (DEV ONLY -- production keys stay offline)\n")
    pub = ed25519_public(seed)
    print("seed:    %s" % args.seed_out)
    print("pubkey:  %s" % pub.hex())
    if args.header_out:
        lines = [
            "/* Generated by tools/ota_pack.py keygen -- do not edit. */",
            "#ifndef BOOT_OTA_PUBKEY_H",
            "#define BOOT_OTA_PUBKEY_H",
            "",
            "#include <stdint.h>",
            "",
            "/* Ed25519 public key that signs OTA headers */",
            "static const uint8_t ota_pubkey[32] = {",
            "    " + ", ".join("0x%02xu" % b for b in pub[:16]) + ",",
            "    " + ", ".join("0x%02xu" % b for b in pub[16:]),
            "};",
            "",
            "#endif /* BOOT_OTA_PUBKEY_H */",
            "",
        ]
        with open(args.header_out, "w") as f:
            f.write("\n".join(lines))
        print("header:  %s" % args.header_out)


def _load_seed(path: str) -> bytes:
    if path is None:
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ota_devkey.seed")
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                seed = bytes.fromhex(line)
                if len(seed) != 32:
                    raise ValueError("seed must be 32 bytes hex")
                return seed
    raise ValueError("no seed in %s" % path)


def _cmd_pack(args):
    with open(args.app, "rb") as f:
        app_bin = f.read()
    seed = _load_seed(args.seed)
    pkg = build_package(app_bin, args.hw_id, args.version, seed,
                        compress=not args.no_compress)
    with open(args.out, "wb") as f:
        f.write(pkg)
    d = parse_package(pkg)
    pub = ed25519_public(seed)
    verify_package(pkg, pub)
    print("packed %s -> %s: raw %d B, comp %d B (%.1f%%), version %d, hw %d"
          % (args.app, args.out, d["raw_size"], d["comp_size"], 100.0 * d["ratio"],
             d["fw_version"], d["hw_id"]))


def _cmd_info(args):
    with open(args.pkg, "rb") as f:
        pkg = f.read()
    try:
        d = parse_package(pkg)
        print("valid header: hdr_ver=%d hw_id=%d flags=0x%04x fw_version=%d"
              % (d["hdr_ver"], d["hw_id"], d["flags"], d["fw_version"]))
        print("raw_size=%d comp_size=%d (%.1f%%) raw_crc32=0x%08x comp_crc32=0x%08x"
              % (d["raw_size"], d["comp_size"], 100.0 * d["ratio"],
                 d["raw_crc32"], d["comp_crc32"]))
        print("payload_hash=%s sig=%s" % (d["payload_hash"].hex(), d["sig"].hex()))
    except ValueError as e:
        print("invalid: %s" % e)
        return 1
    if args.pubkey:
        pub = bytes.fromhex(args.pubkey)
        try:
            verify_package(pkg, pub)
            print("signature: OK")
        except ValueError as e:
            print("signature: %s" % e)
            return 1
    return 0


def _cmd_selftest(_args):
    # RFC 8032 test vector 1 (empty message)
    seed = bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
    pub = bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
    sig = bytes.fromhex(
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b")
    assert ed25519_public(seed) == pub, "pubkey vector mismatch"
    assert ed25519_sign(b"", seed) == sig, "signature vector mismatch"
    assert ed25519_verify(sig, b"", pub), "verify vector mismatch"
    assert not ed25519_verify(sig, b"x", pub), "verify should reject modified message"

    import random
    rnd = random.Random(1234)
    for size in (0, 1, 2, 3, 17, 255, 256, 257, 1000, 5000, 70000):
        data = bytes(rnd.randrange(256) for _ in range(size)) + bytes(size // 4)
        comp = _compress(data)
        assert decompress(comp, len(data)) == data, "roundtrip failed size=%d" % len(data)
    print("selftest OK")
    return 0


def _cmd_keycheck(args):
    seed = _load_seed(args.seed)
    pub = ed25519_public(seed)
    if args.header:
        text = open(args.header).read()
        hdr = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]{2})u", text))
        if hdr != pub:
            print("MISMATCH: seed public key %s != %s (%s)" % (pub.hex(), hdr.hex(), args.header))
            return 1
        print("OK: seed public key %s matches %s" % (pub.hex(), args.header))
    else:
        print("pubkey: %s" % pub.hex())
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("keygen")
    p.add_argument("--seed-out", default="tools/ota_devkey.seed")
    p.add_argument("--header-out", default=None)
    p.set_defaults(func=_cmd_keygen)

    p = sub.add_parser("pack")
    p.add_argument("--app", required=True, help="application .bin (linked at 0x7000)")
    p.add_argument("--hw-id", type=int, required=True, help="BOARD_VERSION (1 KVM-GO, 2 Mini-KVM, 3 KeyMod)")
    p.add_argument("--version", type=int, required=True, help="monotonic fw_version")
    p.add_argument("--seed", default=None, help="32-byte hex seed file (default tools/ota_devkey.seed)")
    p.add_argument("--no-compress", action="store_true")
    p.add_argument("-o", "--out", required=True)
    p.set_defaults(func=_cmd_pack)

    p = sub.add_parser("info")
    p.add_argument("pkg")
    p.add_argument("--pubkey", default=None, help="verify signature against hex pubkey")
    p.set_defaults(func=_cmd_info)

    p = sub.add_parser("combine")
    p.add_argument("--boot", required=True, help="bootloader .bin (boot/boot.bin)")
    p.add_argument("--app", required=True, help="application .bin (linked at 0x7000)")
    p.add_argument("-o", "--out", required=True)
    p.set_defaults(func=_cmd_combine)

    p = sub.add_parser("keycheck")
    p.add_argument("--seed", default=None, help="32-byte hex seed file (default tools/ota_devkey.seed)")
    p.add_argument("--header", default=None, help="boot/ota_pubkey.h to compare the derived public key against")
    p.set_defaults(func=_cmd_keycheck)

    p = sub.add_parser("selftest")
    p.set_defaults(func=_cmd_selftest)

    args = ap.parse_args(argv)
    return args.func(args) or 0


if __name__ == "__main__":
    sys.exit(main())
