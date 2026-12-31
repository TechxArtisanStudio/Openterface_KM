#!/usr/bin/env python3
"""Post-link workaround for LL "Instant Passed" (0x28) terminations caused by
a central that announces LL_CHANNEL_MAP_IND / LL_PHY_UPDATE_IND with an
Instant that has already elapsed when the PDU reaches the slave.

Normal library behaviour (checked at every connection event in
ll_connect_action_in_connintervaltimeout):
    if (pending_instant - conn_counter < 0)  -> terminate with 0x28

The central has already applied its new map/PHY at that instant, so instead
of killing the link the slave should apply the pending update immediately
at the next connection event. The check/apply code is:

    0x28344: bltz a2, 0x284e0   ; (chmap)  negative -> terminate 0x28
    0x28348: bne  a4, a5, skip  ; not equal -> wait
    0x2834c: <apply channel map>
    ...
    0x28396: bltz a1, 0x284e0   ; (phy)    negative -> terminate 0x28
    0x2839a: bne  a3, a4, skip
    0x2839e: <apply phy update>

We retarget both bltz branches to the corresponding apply block (+8 bytes)
so an elapsed instant is applied instead of terminating the connection.
Offsets are relative to the start of the library function and are stable
for the prebuilt libwchble.a; the function's linked address shifts with the
rest of the image, so it is looked up from the symbol table.

build.sh runs this automatically on every BLE image after linking (before
the ELF is turned into the output .bin/.elf); a manual run is only needed
after relinking without going through build.sh. CI runs it too (build.yml).
Pass --verify to check that an image is already patched without modifying it:
    python3 tools/patch_ll_instant.py --verify path/to/openterface-km-firmware.elf
The image is patched in place and the unpatched ELF is kept as
<elf>.pre_instant_fix.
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

CHMAP_OFF = 0x1C4   # bltz a2, terminate   (after slli a2,a3,16)
CHMAP_ORIG = 0x18064E63
CHMAP_FIXED = 0x00064463   # blt a2, x0, +8 -> apply block
PHY_OFF = 0x216     # bltz a1, terminate   (after slli a1,a2,16)
PHY_ORIG = 0x1405C563
PHY_FIXED = 0x0005C463     # blt a1, x0, +8 -> apply block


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
        if self.data[:4] != b"\x7fELF":
            raise SystemExit("not ELF: " + path)
        e_phoff = struct.unpack_from("<I", self.data, 0x1C)[0]
        e_phentsize = struct.unpack_from("<H", self.data, 0x2A)[0]
        e_phnum = struct.unpack_from("<H", self.data, 0x2C)[0]
        self.segs = []
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = \
                struct.unpack_from("<IIIIIIII", self.data, off)
            if p_type == 1:
                self.segs.append((p_vaddr, p_offset, p_filesz))

    def v2o(self, va):
        for vaddr, offset, filesz in self.segs:
            if vaddr <= va < vaddr + filesz:
                return offset + (va - vaddr)
        raise SystemExit("vaddr %08x not mapped" % va)

    def rd32(self, va):
        return struct.unpack_from("<I", self.data, self.v2o(va))[0]

    def wr32(self, va, val):
        struct.pack_into("<I", self.data, self.v2o(va), val)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    verify = "--verify" in sys.argv[1:]
    elf_path = args[0] if args else \
        os.path.join(ROOT, "build", "openterface-km-firmware.elf")
    syms = nm_syms(elf_path)
    if "ll_connect_action_in_connintervaltimeout" not in syms:
        raise SystemExit("missing symbol ll_connect_action_in_connintervaltimeout")
    fn = syms["ll_connect_action_in_connintervaltimeout"]
    e = Elf32(elf_path)

    chm = fn + CHMAP_OFF
    phy = fn + PHY_OFF
    cur_chm = e.rd32(chm)
    cur_phy = e.rd32(phy)
    if cur_chm == CHMAP_FIXED and cur_phy == PHY_FIXED:
        print("already patched (ll_connect_action %08x)" % fn)
        return
    if verify:
        raise SystemExit("FAIL: ll_connect_action_in_connintervaltimeout @ %08x is not "
                         "patched (chmap=%08x phy=%08x)" % (fn, cur_chm, cur_phy))
    if cur_chm != CHMAP_ORIG:
        raise SystemExit("chmap check @ %08x unexpected: %08x (want %08x)" %
                         (chm, cur_chm, CHMAP_ORIG))
    if cur_phy != PHY_ORIG:
        raise SystemExit("phy check @ %08x unexpected: %08x (want %08x)" %
                         (phy, cur_phy, PHY_ORIG))
    # verify the original branch targets the terminate block right after
    # (just sanity: bltz immediate should be positive)
    for va, insn, rs1 in ((chm, cur_chm, 12), (phy, cur_phy, 11)):
        # bltz aN, target  ==  blt aN, x0, target  (funct3=4, rs2=0)
        if (insn & 0x7F) != 0x63 or ((insn >> 12) & 7) != 4 or \
                ((insn >> 20) & 0x1F) != 0 or ((insn >> 15) & 0x1F) != rs1:
            raise SystemExit("not bltz a%d at %08x: %08x" % (rs1 - 10, va, insn))

    bak = elf_path + ".pre_instant_fix"
    if not os.path.exists(bak):
        open(bak, "wb").write(open(elf_path, "rb").read())
    e.wr32(chm, CHMAP_FIXED)
    e.wr32(phy, PHY_FIXED)
    open(elf_path, "wb").write(e.data)
    e2 = Elf32(elf_path)
    if e2.rd32(chm) != CHMAP_FIXED or e2.rd32(phy) != PHY_FIXED:
        raise SystemExit("FAIL: patch verification failed on " + elf_path)

    print("patched ll_connect_action_in_connintervaltimeout @ %08x" % fn)
    print("  chmap bltz @ %08x: %08x -> %08x (apply instead of 0x28)" %
          (chm, cur_chm, CHMAP_FIXED))
    print("  phy   bltz @ %08x: %08x -> %08x (apply instead of 0x28)" %
          (phy, cur_phy, PHY_FIXED))


if __name__ == "__main__":
    main()
