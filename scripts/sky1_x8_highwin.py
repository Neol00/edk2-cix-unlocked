#!/usr/bin/env python3
"""Sky1: can the x8 PCIe slot be reached through a window above 0x20_00000000?

Background (RE of bootloader1's SE payload, drv_ci700_start @ 0x200288d4):
the CI-700 RN-SAMs decode PCIe space with non-hashed regions, each a 64-bit
register  base | size_code << 56 | 0x5  (size = 64 MB << size_code), target node
in non_hash_tgt_nodeid (4 x 11-bit fields at 12-bit stride per 64-bit register at +0xD80).
Stock: region 6 = 0x18_00000000, 16 GB -> node 0x068 (the x8 window).  Anything
not covered falls into the hashed DRAM region, which is why 0x1C_00000000 aliased
host RAM.  0x1C_80000000.. is the audio / STM syshub, so x8 cannot grow upward;
0x20_00000000-0x7F_FFFFFFFF is unused.

  read    dump RN-SAM regions + targets on every RN-SAM, and the x8 outbound ATU
  test    add (temporarily) RN-SAM region 0x20_00000000/16G -> x8 target node and
          an x8 outbound region CPU 0x20_00000000 -> PCI 0 (pass-through 34 bits),
          then read the GPU's BAR0 register 0 through 0x20_<BAR0>.  Compare it
          with the normal read.  Everything is undone afterwards.
  undo    remove what `test` added (if a previous run was interrupted)

Needs root.  RAM only; nothing is written to flash.  A wrong decode can raise an
SError (kernel panic), so run `sync` first.
"""
import mmap
import os
import struct
import subprocess
import sys

PAGE = 4096
# RN-SAM nodes as the SE programs them (chip rev 0xa29b >= 0x5bd5 path), AP physical
# address = node + 0x10000 (same convention as TF-A sky1_ci700.c).
RNSAM_NODES = [0x100a0000, 0x104a0000, 0x110a0000, 0x114a0000, 0x12080000,
               0x12480000, 0x12490000, 0x13200000, 0x13280000, 0x13680000, 0x13610000]
REGION0 = 0xC00
NREGIONS = 20                                  # CI-700 TRM: non_hash_mem_region_reg0..19
TGT0 = 0xD80
X8_OB = 0x0A010000 + 0x9000 + 0x1000          # outbound region 0 of the x8 controller
X8_OB_STRIDE = 0x80
X8_REGION = 6                                  # stock RN-SAM region of the x8 window
NEW_BASE = 0x20_0000_0000
NEW_SIZE_CODE = 8                              # 16 GB, enough for the test
NBITS = 34


class Mem:
    def __init__(self):
        self.fd = os.open("/dev/mem", os.O_RDWR | os.O_SYNC)
        self.maps = {}

    def _view(self, addr):
        page = addr & ~(PAGE - 1)
        if page not in self.maps:
            m = mmap.mmap(self.fd, PAGE, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=page)
            self.maps[page] = (m, memoryview(m).cast("I"))
        return self.maps[page][1], (addr - page) // 4

    def r32(self, addr):
        v, i = self._view(addr)
        return v[i]

    def w32(self, addr, val):
        v, i = self._view(addr)
        v[i] = val & 0xFFFFFFFF

    def r64(self, addr):
        return self.r32(addr) | self.r32(addr + 4) << 32

    def w64(self, addr, val):
        # high half first, so the valid bit in the low half goes in last
        self.w32(addr + 4, val >> 32)
        self.w32(addr, val)


def rnsam(node):
    return node + 0x10000


def tgt_get(mem, base, idx):
    reg = mem.r64(base + TGT0 + 8 * (idx // 4))
    return (reg >> (12 * (idx % 4))) & 0x7FF


def tgt_set(mem, base, idx, node):
    a = base + TGT0 + 8 * (idx // 4)
    sh = 12 * (idx % 4)
    reg = mem.r64(a)
    mem.w64(a, (reg & ~(0x7FF << sh)) | (node << sh))


def decode(reg):
    if not reg & 1:
        return "-"
    base = reg & 0x00FF_FFFF_FFF0_0000 & ~0xFFFFF
    code = (reg >> 56) & 0x3F
    size = (64 << 20) << code
    return f"{base:#014x}..{base + size - 1:#014x} ({size >> 20} MB)"


def gpu():
    out = subprocess.run(["lspci", "-D", "-n", "-d", "10de:"], capture_output=True, text=True).stdout.split()
    bdf = out[0] if out else None
    if not bdf:
        sys.exit("no NVIDIA device found")
    res = open(f"/sys/bus/pci/devices/{bdf}/resource").read().split("\n")[0].split()
    return bdf, int(res[0], 16)


def bar0_normal(bdf):
    fd = os.open(f"/sys/bus/pci/devices/{bdf}/resource0", os.O_RDONLY | os.O_SYNC)
    m = mmap.mmap(fd, PAGE, mmap.MAP_SHARED, mmap.PROT_READ)
    v = memoryview(m).cast("I")[0]
    m.close()
    os.close(fd)
    return v


def dump(mem):
    for node in RNSAM_NODES:
        b = rnsam(node)
        print(f"RN-SAM {node:#010x}")
        for i in range(NREGIONS):
            reg = mem.r64(b + REGION0 + 8 * i)
            if reg:
                print(f"  r{i:<2} {reg:#018x}  {decode(reg)}  -> node {tgt_get(mem, b, i):#05x}")
        print(f"  status(+0x1100) {mem.r64(b + 0x1100):#018x}")
    print("x8 outbound regions (CPU_ADDR0 CPU_ADDR1 DESC0 DESC1 PCI_ADDR0 PCI_ADDR1 CTRL0)")
    for r in range(16):
        a = X8_OB + r * X8_OB_STRIDE
        w = [mem.r32(a + o) for o in (0x0, 0x4, 0x8, 0xC, 0x10, 0x14, 0x18)]
        if any(w):
            print(f"  ob{r:<2} " + " ".join(f"{x:08x}" for x in w))


def free_ob(mem):
    # unused regions read CPU_ADDR0/1 = 0 (PCI_ADDR0 = 7 and CTRL0 = 0x06000000 are reset values)
    for r in range(4, 16):
        a = X8_OB + r * X8_OB_STRIDE
        if mem.r32(a) == 0 and mem.r32(a + 4) == 0:
            return r
    sys.exit("no free x8 outbound region")


def find_ours(mem):
    """RN-SAM index and OB region a previous `test` left behind."""
    want = NEW_BASE | NEW_SIZE_CODE << 56
    idx = None
    for i in range(NREGIONS):
        if mem.r64(rnsam(RNSAM_NODES[0]) + REGION0 + 8 * i) & ~0xF == want:
            idx = i
    ob = None
    for r in range(4, 16):
        a = X8_OB + r * X8_OB_STRIDE
        if mem.r32(a + 4) == NEW_BASE >> 32 and (mem.r32(a) & 0x3F) == NBITS - 1:
            ob = r
    return idx, ob


def remove(mem, idx, ob):
    if idx is not None:
        for node in RNSAM_NODES:
            mem.w64(rnsam(node) + REGION0 + 8 * idx, 0)
            tgt_set(mem, rnsam(node), idx, 0)
    if ob is not None:
        a = X8_OB + ob * X8_OB_STRIDE
        for o, v in ((0x0, 0), (0x4, 0), (0x8, 0), (0xC, 0), (0x10, 7), (0x14, 0), (0x18, 0x06000000)):
            mem.w32(a + o, v)
    print(f"removed RN-SAM region {idx}, x8 outbound region {ob}")


def test(mem):
    bdf, bar0 = gpu()
    if bar0 >= 1 << 32:
        sys.exit(f"BAR0 {bar0:#x} is above 4 GB; this test expects it in the 32-bit window")
    b0 = rnsam(RNSAM_NODES[0])
    x8 = mem.r64(b0 + REGION0 + 8 * X8_REGION)
    if decode(x8) == "-" or (x8 & 0x00FF_FFFF_FFF0_0000) != 0x18_0000_0000:
        sys.exit(f"RN-SAM region {X8_REGION} is {x8:#x}, not the stock x8 window; not touching it")
    node = tgt_get(mem, b0, X8_REGION)
    # first index that is empty on every RN-SAM
    idx = next((i for i in range(NREGIONS)
                if all(mem.r64(rnsam(n) + REGION0 + 8 * i) == 0 for n in RNSAM_NODES)), None)
    if idx is None:
        sys.exit("no RN-SAM region free on all RN-SAMs")
    ob = free_ob(mem)
    tmpl = X8_OB + 3 * X8_OB_STRIDE           # region 3 = the 64-bit memory window
    desc0, desc1, ctrl0 = mem.r32(tmpl + 0x8), mem.r32(tmpl + 0xC), mem.r32(tmpl + 0x18)
    print(f"GPU {bdf} BAR0 {bar0:#x}; x8 node {node:#x}; using RN-SAM region {idx}, x8 OB region {ob}")
    normal = bar0_normal(bdf)
    print(f"BAR0+0 via normal path        : {normal:#010x}")

    a = X8_OB + ob * X8_OB_STRIDE
    mem.w32(a + 0x14, 0)                          # PCI_ADDR1
    mem.w32(a + 0x10, NBITS - 1)                  # PCI_ADDR0: PCI 0 + low 34 bits pass through
    mem.w32(a + 0x8, desc0)
    mem.w32(a + 0xC, desc1)
    mem.w32(a + 0x18, ctrl0)
    mem.w32(a + 0x4, NEW_BASE >> 32)              # CPU_ADDR1
    mem.w32(a + 0x0, (NEW_BASE & 0xFFFFFF00) | (NBITS - 1))
    reg = NEW_BASE | NEW_SIZE_CODE << 56 | (x8 & 0xF)
    for n in RNSAM_NODES:
        tgt_set(mem, rnsam(n), idx, node)
        mem.w64(rnsam(n) + REGION0 + 8 * idx, reg)
    back = [mem.r64(rnsam(n) + REGION0 + 8 * idx) for n in RNSAM_NODES]
    print("RN-SAM read-back               :", "ok" if all(v == reg for v in back) else [hex(v) for v in back])
    if not all(v == reg for v in back):
        remove(mem, idx, ob)
        sys.exit("RN-SAM does not accept writes from Linux (needs por_rnsam_secure_register_groups_override.mem_range = 1, set by bl31); nothing tested")
    high = mem.r32(NEW_BASE + bar0)
    print(f"BAR0+0 via {NEW_BASE + bar0:#x}  : {high:#010x}")
    print("RESULT:", "HIGH WINDOW REACHES THE x8 SLOT" if high == normal else "mismatch: not routed to the slot")
    remove(mem, idx, ob)


def probe(mem):
    """node_info (+0x0) of CI-700 nodes: type[15:0] id[31:16] logical id[47:32].
    All zero = the config space is secure-only (reads as zero from Linux)."""
    for name, a in (("cfgm 0x10000000", 0x10000000), ("cfgm+0x10000", 0x10010000),
                    ("hnf nid2 (TF-A addr)", 0x10390000), ("hnf nid10", 0x10790000),
                    ("rnsam 0x100a0000", 0x100b0000), ("rnsam 0x12080000", 0x12090000)):
        print(f"{name:24} {a:#010x}: node_info {mem.r64(a):#018x}  +0x80 {mem.r64(a + 0x80):#018x}  +0x900 {mem.r64(a + 0x900):#018x}")


def main():
    if os.geteuid() != 0:
        sys.exit("run as root")
    cmd = sys.argv[1] if len(sys.argv) > 1 else "read"
    mem = Mem()
    if cmd == "read":
        dump(mem)
    elif cmd == "probe":
        probe(mem)
    elif cmd == "test":
        test(mem)
    elif cmd == "undo":
        remove(mem, *find_ours(mem))
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
