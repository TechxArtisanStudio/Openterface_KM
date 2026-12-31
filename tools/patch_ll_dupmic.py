#!/usr/bin/env python3
"""Post-link workaround for LL "MIC Failure" (0x3d) terminations caused by
retransmitted PDUs being decrypted with the next RX counter.

WCH libwchble.a validates the received PDU in ble_ll_chkcrc() *before*
LL_ConnectFlowcontrolRx() gets a chance to notice that the PDU is a
retransmission (same SN as the last accepted packet).  When the slave's
empty-PDU ACK was lost, the central resends the same encrypted PDU; the AES
engine decrypts it with the already advanced RX counter, chkcrc() returns
0x0e (MIC failure) and ll_slave_process increments the consecutive
MIC-failure counter at conn+25.  Sixteen consecutive retransmissions make the
slave terminate the link with 0x3d; the central does the same when its own
RX reports two consecutive MIC failures.

A retransmission is not a MIC failure.  APP/ble_eth_protocol.c provides

    uint32_t ble_ll_rx_dupmic_fixup(uint32_t conn, uint32_t res)

which maps res==0x0e onto 0 when the PDU header SN still equals the SN
LL_ConnectFlowcontrolRx expects (bit2 of conn+12).  The library then follows
its normal duplicate path: discard, re-ACK, no RX-counter bump and no
MIC-failure count.  Genuine MIC failures and CRC/status errors pass through
unchanged.

The patch redirects the ble_ll_chkcrc call site in ll_slave_process:

    jal  ra, ble_ll_chkcrc
    auipc a5, hi          ; store result into gBleIPPara+6
    sb   a0, lo(a5)

to

    jal  x0, ble_ll_rx_dupmic_hook
    nop
    nop
    ; resume at the instruction after the original sb

and rewrites the resume-address literal in the hook's trampoline.  The
linked address of the call site shifts with the image, so it is located by
pattern (2-byte steps: the call site is 2-mod-4 aligned in RVC code).

build.sh runs this automatically on every BLE image after linking (after
patch_ll_instant.py); a manual run is only needed after relinking without
going through build.sh. CI runs it too (build.yml). Pass --verify to check
that an image is already patched without modifying it:
    python3 tools/patch_ll_dupmic.py --verify path/to/openterface-km-firmware.elf
The image is patched in place and the unpatched ELF is kept as
<elf>.pre_dupmic_fix.
"""
import os
import shutil
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_DEFAULT_TC = os.path.expanduser(
    "~/tools/MRS-linux-x64/resources/app/resources/linux/components/WCH/"
    "Toolchain/RISC-V Embedded GCC/bin")
NM = shutil.which("riscv-none-embed-nm") or os.path.join(_DEFAULT_TC, "riscv-none-embed-nm")

NOP = 0x00000013


def nm_syms(elf):
    out = subprocess.check_output([NM, "-n", elf], text=True)
    syms = {}
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3:
            try:
                syms[p[2]] = int(p[0], 16)
            except ValueError:
                pass
    return syms


class Elf32:
    def __init__(self, path):
        self.path = path
        self.data = bytearray(open(path, "rb").read())
        if self.data[:4] != b"\x7fELF" or self.data[4] != 1 or self.data[5] != 1:
            raise SystemExit("not an ELF32 LE file: " + path)
        e_phoff = struct.unpack_from("<I", self.data, 0x1C)[0]
        e_phentsize = struct.unpack_from("<H", self.data, 0x2A)[0]
        e_phnum = struct.unpack_from("<H", self.data, 0x2C)[0]
        self.segs = []
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = \
                struct.unpack_from("<IIIIIIII", self.data, off)
            if p_type == 1:  # PT_LOAD
                self.segs.append((p_vaddr, p_offset, p_filesz))

    def v2o(self, va):
        for vaddr, offset, filesz in self.segs:
            if vaddr <= va < vaddr + filesz:
                return offset + (va - vaddr)
        raise SystemExit("vaddr %08x not in any PT_LOAD segment" % va)

    def rd32(self, va):
        return struct.unpack_from("<I", self.data, self.v2o(va))[0]

    def wr32(self, va, val):
        struct.pack_into("<I", self.data, self.v2o(va), val)


def enc_jal(rd, pc, target):
    off = target - pc
    if off & 1 or not (-(1 << 20) <= off < (1 << 20)):
        raise SystemExit("jal offset out of range: %08x -> %08x" % (pc, target))
    u = off & 0x1FFFFF
    return (((u >> 20) & 1) << 31) | (((u >> 1) & 0x3FF) << 21) | \
           (((u >> 11) & 1) << 20) | (((u >> 12) & 0xFF) << 12) | \
           (rd & 0x1F) << 7 | 0x6F


def jal_target(insn, pc):
    if (insn & 0x7F) != 0x6F:
        return None
    imm = (((insn >> 31) & 1) << 20) | (((insn >> 12) & 0xFF) << 12) | \
          (((insn >> 20) & 1) << 11) | (((insn >> 21) & 0x3FF) << 1)
    if imm & 0x100000:
        imm -= 0x200000
    return (pc + imm) & 0xFFFFFFFF


def find_original_site(e, syms):
    """ll_slave_process RX path: `jal ra, ble_ll_chkcrc` immediately
    followed by `auipc a5,hi; sb a0,lo(a5)` storing to gBleIPPara+6."""
    func = syms["ble_ll_chkcrc"]
    tgt = syms["gBleIPPara"] + 6
    for vaddr, off, filesz in e.segs:
        # RVC: the call site may be 2-mod-4 aligned, scan every 2 bytes.
        for va in range(vaddr & ~1, vaddr + filesz - 12, 2):
            w = e.rd32(va)
            if (w & 0x7F) != 0x6F or ((w >> 7) & 0x1F) != 1:  # rd = ra
                continue
            if jal_target(w, va) != func:
                continue
            w1 = e.rd32(va + 4)
            w2 = e.rd32(va + 8)
            if (w1 & 0xFFF) != 0x797:                          # auipc a5
                continue
            if (w2 & 0x7F) != 0x23 or ((w2 >> 12) & 7) != 0:   # sb
                continue
            if ((w2 >> 15) & 0x1F) != 15:                      # rs1 = a5
                continue
            if ((w2 >> 20) & 0x1F) != 10:                      # rs2 = a0
                continue
            hi = w1 & 0xFFFFF000
            if hi & 0x80000000:
                hi -= 0x100000000
            lo = ((w2 >> 7) & 0x1F) | (((w2 >> 25) & 0x7F) << 5)
            if lo & 0x800:
                lo -= 0x1000
            if ((va + 4 + hi + lo) & 0xFFFFFFFF) == tgt:
                return va
    return None


def find_patched_site(e, syms):
    hook = syms["ble_ll_rx_dupmic_hook"]
    for vaddr, off, filesz in e.segs:
        for va in range(vaddr & ~1, vaddr + filesz - 12, 2):
            w = e.rd32(va)
            if (w & 0x7F) == 0x6F and ((w >> 7) & 0x1F) == 0 and \
                    jal_target(w, va) == hook:
                return va
    return None


def find_aes_original(e, syms):
    """ll_slave_process TX path: `li a0,0; jal ra, AES_DevPktEnc` (the second
    instruction is 2-mod-4 aligned in RVC code)."""
    tgt = syms["AES_DevPktEnc"]
    for vaddr, off, filesz in e.segs:
        for va in range((vaddr & ~1) + 2, vaddr + filesz - 4, 2):
            w = e.rd32(va)
            if (w & 0x7F) != 0x6F or ((w >> 7) & 0x1F) != 1:
                continue
            if jal_target(w, va) != tgt:
                continue
            if (e.rd32(va - 2) & 0xFFFF) == 0x4501:   # c.li a0, 0
                return va
    return None


def find_aes_patched(e, syms):
    hook = syms.get("ble_ll_tx_enc_hook")
    if hook is None:
        return None
    for vaddr, off, filesz in e.segs:
        for va in range(vaddr & ~1, vaddr + filesz - 4, 2):
            w = e.rd32(va)
            if (w & 0x7F) == 0x6F and ((w >> 7) & 0x1F) == 0 and \
                    jal_target(w, va) == hook:
                return va
    return None


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    verify = "--verify" in sys.argv[1:]
    elf_path = args[0] if args else \
        os.path.join(ROOT, "build", "openterface-km-firmware.elf")
    syms = nm_syms(elf_path)
    for name in ("ble_ll_chkcrc", "gBleIPPara", "ll_slave_process",
                 "ble_ll_rx_dupmic_hook", "ble_ll_rx_dupmic_resume",
                 "AES_DevPktEnc", "ble_ll_tx_enc_hook",
                 "ble_ll_tx_enc_resume"):
        if name not in syms:
            raise SystemExit("missing symbol " + name)
    e = Elf32(elf_path)
    hook = syms["ble_ll_rx_dupmic_hook"]
    resume_sym = syms["ble_ll_rx_dupmic_resume"]

    bak = elf_path + ".pre_dupmic_fix"
    changed = False
    site = find_original_site(e, syms)
    if site is None:
        p = find_patched_site(e, syms)
        if p is not None and e.rd32(resume_sym) == p + 12:
            print("already patched (chkcrc call @ %08x -> hook %08x)" % (p, hook))
        else:
            raise SystemExit("ble_ll_chkcrc call site in ll_slave_process not found")
    elif verify:
        raise SystemExit("FAIL: ble_ll_chkcrc call site @ %08x is not patched" % site)
    else:
        resume = site + 12
        if e.rd32(resume_sym) not in (0, resume):
            raise SystemExit("unexpected resume literal at %08x: %08x" %
                             (resume_sym, e.rd32(resume_sym)))
        e.wr32(site, enc_jal(0, site, hook))
        e.wr32(site + 4, NOP)
        e.wr32(site + 8, NOP)
        e.wr32(resume_sym, resume)
        changed = True
        print("patched ll_slave_process chkcrc call @ %08x -> %08x, resume %08x" %
              (site, hook, resume))

    txh = syms["ble_ll_tx_enc_hook"]
    asite = find_aes_original(e, syms)
    if asite is None:
        p = find_aes_patched(e, syms)
        if p is not None:
            print("already patched (AES_DevPktEnc call @ %08x -> hook %08x)" % (p, txh))
        else:
            raise SystemExit("AES_DevPktEnc call site in ll_slave_process not found")
    elif verify:
        raise SystemExit("FAIL: AES_DevPktEnc call site @ %08x is not patched" % asite)
    elif os.environ.get("KM_SKIP_ENC_HOOK"):
        print("AES hook patch skipped by KM_SKIP_ENC_HOOK")
    else:
        eresume = asite + 4
        if e.rd32(syms["ble_ll_tx_enc_resume"]) not in (0, eresume):
            raise SystemExit("unexpected AES resume literal: %08x" %
                             e.rd32(syms["ble_ll_tx_enc_resume"]))
        e.wr32(asite, enc_jal(0, asite, txh))
        e.wr32(syms["ble_ll_tx_enc_resume"], eresume)
        changed = True
        print("patched ll_slave_process AES_DevPktEnc call @ %08x -> %08x, resume %08x" %
              (asite, txh, eresume))

    if changed:
        if not os.path.exists(bak):
            shutil.copyfile(elf_path, bak)
        open(elf_path, "wb").write(e.data)
        e2 = Elf32(elf_path)
        if find_original_site(e2, syms) is not None or find_aes_original(e2, syms) is not None:
            raise SystemExit("FAIL: patch verification failed on " + elf_path)


if __name__ == "__main__":
    main()
