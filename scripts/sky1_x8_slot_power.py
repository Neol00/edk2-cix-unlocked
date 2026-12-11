#!/usr/bin/env python3
"""Sky1: make the x8 PCIe root port advertise a slot power limit.

Problem: CIX's PcieInitDxe (binary only) brings the root ports up with the
PCIe Capabilities "Slot Implemented" bit clear and Slot Capabilities = 0.
The port then never sends Set_Slot_Power_Limit, so a card in the x8 slot
captures 0 W.  Tesla cards (seen with a Tesla M40) treat that as an
underpowered slot and hold HW Slowdown permanently, at half clocks.

These fields are HwInit.  Writes from the OS (config space or the controller's
register window) are ignored.  A first version wrote them during the
ip_reg_init phase (hook at 0x2f80); flashed 2026-12-05, it had no effect.

This version writes them where CIX's own driver writes the other HwInit
root-port fields: at the end of each controller's setup, right after it sets
IP_REG+0x1170 |= 9 and writes Device Capabilities (+0xc4), Link Capabilities
(+0xcc) and Link Control (+0xd0).

RE of PcieInitDxe.efi (sha256 ad6bd71b...), PE file offset == RVA:
  0x29bc..0x2a3c  loop x26 = 0..4 over the controllers; x19 -> packed
          per-controller table at 0x6ed1 (stride 0x2c): [x19] = root-port config
          base (x8: 0x0a010000).  x8 is entry 0.  0x2a24 = next controller;
          x0/x1 are dead there.
  0x3324  IP_REG+0x1170 |= 9;  0x3348 RP+0xc4;  0x33f4 RP+0xcc;  0x3420 RP+0xd0
  0x3444  b 0x2a24             <- replaced by  b 0x4fdc
  0x4fdb..0x4fff  zero padding at the end of .text

  cave @ 0x4fdc:
        ldr   w0, [x19]            root-port config base
        cbnz  x26, 1f              x8 controller only
        ldr   w1, [x0, #0xc0]
        orr   w1, w1, #0x1000000   Slot Implemented
        str   w1, [x0, #0xc0]
        mov   w1, #(watts << 7)
        str   w1, [x0, #0xd4]      Slot Capabilities
     1: b     0x2a24               the replaced branch

  generate  write the patched driver to --out (what `make` does; the CIX
            binary in edk2-non-osi is never modified)
  status    check the CIX binary is the one this patch was made for

The build uses Platform/CIX/Sky1/Drivers/PcieInitDxeSlotPower/ when
PCIE_X8_SLOT_POWER_W (Makefile / DSC define, default 75) is not 0; the
Makefile generates its PcieInitDxe.efi with this script.  Verify from Linux:
  sudo lspci -vvv -s <gpu> | grep SlotPowerLimit      -> 75W
"""
import argparse
import hashlib
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EFI = os.path.join(HERE, "..", "edk2-non-osi", "Silicon", "CIX", "Sky1", "Drivers",
                   "PcieInitDxe", "PcieInitDxe.efi")
ORIG_SHA256 = "ad6bd71b5a84b450d573525102d2eee977dd1eff89835d47fc760d6b58c70624"

CALL_SITE = 0x3444
CAVE = 0x4FDC
CAVE_END = 0x5000
LOOP_NEXT = 0x2A24              # per-controller loop: next controller
ORIG_INSN = 0x17FFFD78          # b 0x2a24 (end of one controller's setup)


def movz_w1(imm16):
    return 0x52800001 | (imm16 << 5)


def b(src, dst):
    return 0x14000000 | (((dst - src) >> 2) & 0x3FFFFFF)


def cave(watts):
    return [
        0xB9400260,              # ldr  w0, [x19]          RP config base
        0xB50000DA,              # cbnz x26, +0x18          x8 controller only
        0xB940C001,              # ldr  w1, [x0, #0xc0]
        0x32080021,              # orr  w1, w1, #0x1000000  Slot Implemented
        0xB900C001,              # str  w1, [x0, #0xc0]
        movz_w1(watts << 7),     # mov  w1, #(watts << 7)
        0xB900D401,              # str  w1, [x0, #0xd4]     Slot Capabilities
        b(CAVE + 7 * 4, LOOP_NEXT),  # b 0x2a24             the replaced branch
    ]


def build(orig, watts):
    d = bytearray(orig)
    code = cave(watts)
    assert CAVE + 4 * len(code) <= CAVE_END
    assert struct.unpack_from("<I", d, CALL_SITE)[0] == ORIG_INSN
    assert d[CAVE:CAVE_END] == bytes(CAVE_END - CAVE)
    struct.pack_into("<I", d, CALL_SITE, b(CALL_SITE, CAVE))
    struct.pack_into("<%dI" % len(code), d, CAVE, *code)
    return bytes(d)


def sha(b):
    return hashlib.sha256(b).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("action", choices=["generate", "status"])
    ap.add_argument("--watts", type=int, default=75,
                    help="slot power limit to advertise, 1-239 W (default 75)")
    ap.add_argument("--efi", default=EFI, help="CIX PcieInitDxe.efi to read")
    ap.add_argument("--out", help="patched driver to write (generate)")
    a = ap.parse_args()
    if not 1 <= a.watts <= 239:
        sys.exit("--watts must be 1-239")

    orig = open(os.path.normpath(a.efi), "rb").read()
    if sha(orig) != ORIG_SHA256:
        sys.exit(f"{a.efi}: not the PcieInitDxe this patch was made for "
                 f"(sha256 {sha(orig)}); the offsets would be wrong")

    if a.action == "status":
        print("CIX PcieInitDxe.efi matches; the slot power patch applies")
        return

    if not a.out:
        sys.exit("generate needs --out")
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    data = build(orig, a.watts)
    if not os.path.exists(a.out) or open(a.out, "rb").read() != data:
        open(a.out, "wb").write(data)
    print(f"{a.out}: x8 root port advertises a {a.watts} W slot")


if __name__ == "__main__":
    main()
