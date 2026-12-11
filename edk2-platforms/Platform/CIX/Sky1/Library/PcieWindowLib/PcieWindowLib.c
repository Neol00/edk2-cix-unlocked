/** @file PcieWindowLib.c

  Runtime-selectable sizing of the PCIe 64-bit (above-4G) MMIO apertures.

  Copyright (c) 2025, Radxa Orion O6 custom firmware.

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PciSegmentLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/PcieWindowLib.h>
#include <Library/ConfigParamsDataBlockLib.h>
#include <Protocol/ConfigParamsManageProtocol.h>
#include <IndustryStandard/Pci.h>
#include <PlatformSetupVar.h>

//
// The five fixed layouts.  Indexed by root bridge number; bridge 0 is the x8
// slot, which is the one a discrete GPU goes in.
//
// Every layout keeps each root bridge at its stock base address and changes
// only the size of bridge 0's window.  This is not a style choice: on this SoC
// the decode base of a root complex is fixed in hardware.  Relocating bridge 0
// to 0x10_00000000 (bridge 2's stock base) was tried and fails completely --
// the card behind the x8 slot never comes up, and the resulting allocation
// failure takes the integrated graphics down with it.  Growing bridge 0's
// window upward past the top of the stock aperture does work, and is measured
// good to at least 0x27_FFFFFFFF.
//
// Nothing else claims 0x1C_00000000 upward; DRAM-high does not start until
// 0x80_00000000, so the growth room is real and the other four ports are never
// disturbed.
//
//
// TEST SWITCH -- address-routing test for the x8 slot above its first 16 GB.
//
// Every card that has worked in the x8 slot had all its BARs inside
// 0x18_00000000-0x1B_FFFFFFFF.  A Tesla V100 (16 GB BAR1) puts BAR3 at
// 0x1C_00000000 and fails RmInitAdapter, while it works on x86.  With this set
// to 1 and the setup option at "Large 32G", the OS (ACPI _CRS, DT, UEFI host
// bridge) is told the x8 window is only 0x1C_00000000-0x1F_FFFFFFFF (16 GB),
// while the controller is still programmed for the full 32 GB from
// 0x18_00000000.  A small known-good card then lands entirely above 16 GB:
// if it works there, routing above 16 GB is fine; if it fails, that region is
// not reaching the slot.  Set back to 0 after the test.
//
#define PCIE_X8_HIGH_TEST  0

#define PCIE_X8_HIGH_TEST_BASE  0x1C00000000ULL
#define PCIE_X8_HIGH_TEST_SIZE  0x400000000ULL

STATIC CONST PCIE_MEM64_WINDOW  mLayouts[PCIE_WINDOW_MODE_COUNT][PCIE_MAX_ROOTBRIDGE] = {
  //
  // PCIE_WINDOW_MODE_AUTO: never used as a layout, resolved before lookup.
  //
  { { 0, 0 } },

  //
  // PCIE_WINDOW_MODE_STOCK: the original CIX layout, 16 GB each.  Verified
  // working, but a 16 GB BAR exactly fills bridge 0's window and so cannot be
  // placed.
  //
  {
    { 0x1800000000ULL, 0x400000000ULL },  // RB0 x8, ends at 0x1B_FFFFFFFF
    { 0x1400000000ULL, 0x400000000ULL },  // RB1 x4
    { 0x1000000000ULL, 0x400000000ULL },  // RB2 x2
    { 0x0C00000000ULL, 0x400000000ULL },  // RB3 x1
    { 0x0800000000ULL, 0x400000000ULL }   // RB4 x1
  },

  //
  // PCIE_WINDOW_MODE_LARGE: 32 GB on the x8 slot.  The base is 32 GB aligned,
  // so a 16 GB BAR lands at 0x18_00000000 with 16 GB left over -- the smallest
  // window that houses a 16 GB-VRAM card.
  //
  {
    { 0x1800000000ULL, 0x800000000ULL },  // RB0 x8, ends at 0x1F_FFFFFFFF
    { 0x1400000000ULL, 0x400000000ULL },
    { 0x1000000000ULL, 0x400000000ULL },
    { 0x0C00000000ULL, 0x400000000ULL },
    { 0x0800000000ULL, 0x400000000ULL }
  },

  //
  // PCIE_WINDOW_MODE_HUGE: 64 GB on the x8 slot.  NOT decodable: 0x18_00000000
  // is not 64 GB aligned, so PcieProgramMem64Windows() refuses it and the
  // hardware stays at 16 GB.  PcieGetMem64Windows() maps it to Large.  (The
  // old "verified" note only ever saw cards whose BARs sat below 0x1C_00000000.)
  // Houses a 32 GB BAR at 0x18_00000000 with 32 GB to spare, which covers
  // 24 GB-VRAM cards.
  //
  {
    { 0x1800000000ULL, 0x1000000000ULL }, // RB0 x8, ends at 0x27_FFFFFFFF
    { 0x1400000000ULL, 0x400000000ULL  },
    { 0x1000000000ULL, 0x400000000ULL  },
    { 0x0C00000000ULL, 0x400000000ULL  },
    { 0x0800000000ULL, 0x400000000ULL  }
  },

  //
  // PCIE_WINDOW_MODE_MAX: 128 GB on the x8 slot.  Same fixed base, but it
  // reaches 0x37_FFFFFFFF, past the highest address confirmed to decode, so it
  // stays an explicit opt-in and Auto never selects it.  A 64 GB BAR fits, at
  // the 64 GB-aligned 0x20_00000000.
  //
  {
    { 0x1800000000ULL, 0x2000000000ULL }, // RB0 x8, ends at 0x37_FFFFFFFF
    { 0x1400000000ULL, 0x400000000ULL  },
    { 0x1000000000ULL, 0x400000000ULL  },
    { 0x0C00000000ULL, 0x400000000ULL  },
    { 0x0800000000ULL, 0x400000000ULL  }
  }
};

GLOBAL_REMOVE_IF_UNREFERENCED CONST CHAR8  *mModeNames[PCIE_WINDOW_MODE_COUNT] = {
  "Auto", "Stock 16G", "Large 32G", "Huge 64G", "Max 128G"
};

/**
  Can a BarSize-aligned block of BarSize bytes be placed in this window while
  still leaving PCIE_WINDOW_HEADROOM for everything else on the port?

**/
STATIC
BOOLEAN
WindowFitsBar (
  IN CONST PCIE_MEM64_WINDOW  *Window,
  IN UINT64                   BarSize
  )
{
  UINT64  AlignedStart;
  UINT64  Leftover;

  if (BarSize == 0) {
    return TRUE;
  }

  AlignedStart = ALIGN_VALUE (Window->Base, BarSize);
  if ((AlignedStart < Window->Base) ||
      (AlignedStart - Window->Base > Window->Size) ||
      (Window->Size - (AlignedStart - Window->Base) < BarSize))
  {
    return FALSE;
  }

  //
  // Space wasted by alignment is not usable for anything large, but space past
  // the BAR is, so only the tail counts as headroom.
  //
  Leftover = Window->Size - (AlignedStart - Window->Base) - BarSize;

  return (BOOLEAN)(Leftover >= PCIE_WINDOW_HEADROOM);
}

/**
  Largest size the Resizable BAR capability of one function advertises support
  for, or 0 if the function has no such capability.

**/
STATIC
UINT64
GetFunctionMaxRebarSize (
  IN UINT8  Bus,
  IN UINT8  Device,
  IN UINT8  Function
  )
{
  UINT64  Address;
  UINT16  Offset;
  UINT32  Header;
  UINT32  Capability;
  UINT32  Control;
  UINT32  SizeMask;
  UINT8   BarCount;
  UINT8   Index;
  UINT8   Bit;
  UINT64  Largest;

  Address = PCI_SEGMENT_LIB_ADDRESS (0, Bus, Device, Function, 0);

  if (PciSegmentRead16 (Address + PCI_VENDOR_ID_OFFSET) == 0xFFFF) {
    return 0;
  }

  //
  // Walk the PCI Express extended capability list looking for Resizable BAR
  // (ID 0x0015).
  //
  Offset = 0x100;
  while ((Offset >= 0x100) && (Offset < 0x1000)) {
    Header = PciSegmentRead32 (Address + Offset);
    if ((Header == 0) || (Header == MAX_UINT32)) {
      return 0;
    }

    if ((Header & 0xFFFF) == 0x0015) {
      break;
    }

    Offset = (UINT16)((Header >> 20) & 0xFFF);
  }

  if ((Offset < 0x100) || (Offset >= 0x1000)) {
    return 0;
  }

  //
  // The BAR count lives in the first control register and covers the whole
  // capability; a value outside 1..6 means we are misreading it.
  //
  Control  = PciSegmentRead32 (Address + Offset + 8);
  BarCount = (UINT8)((Control >> 5) & 0x7);
  if ((BarCount == 0) || (BarCount > 6)) {
    return 0;
  }

  Largest = 0;
  for (Index = 0; Index < BarCount; Index++) {
    Capability = PciSegmentRead32 (Address + Offset + 4 + (Index * 8));
    Control    = PciSegmentRead32 (Address + Offset + 8 + (Index * 8));

    //
    // Capability bits 4..31 are supported sizes 1 MB << 0 .. 1 MB << 27, and
    // control bits 16..31 continue the same series at 1 MB << 28.  Anything
    // past 1 MB << 43 cannot be expressed in a UINT64 shift here and is far
    // beyond what this platform can place, so stop at the low word.
    //
    SizeMask = Capability >> 4;
    for (Bit = 0; Bit < 28; Bit++) {
      if ((SizeMask & (1u << Bit)) != 0) {
        Largest = MAX (Largest, LShiftU64 (SIZE_1MB, Bit));
      }
    }

    SizeMask = Control >> 16;
    for (Bit = 0; Bit < 16; Bit++) {
      if ((SizeMask & (1u << Bit)) != 0) {
        Largest = MAX (Largest, LShiftU64 (SIZE_1MB, 28 + Bit));
      }
    }
  }

  return Largest;
}

/**
  Largest 64-bit prefetchable memory BAR one function decodes, found with the
  standard write-ones sizing probe.  Catches cards that need a big window but
  have no Resizable BAR capability: a Tesla V100 has a fixed 16 GB BAR1 plus a
  32 MB BAR3 and no ReBAR, so the ReBAR walk alone sized it as 0 and Auto chose
  the stock 16 GB window, in which Linux cannot place both BARs.

  Only reached for ports PcieInitDxe reported link-up (ResolveAutoMode skips
  the rest), before PciBusDxe enumerates.  Memory decode is switched off for
  the probe and every register is restored, exactly as PciBusDxe does when it
  sizes the same BARs moments later.

**/
STATIC
UINT64
GetFunctionMaxBar64Size (
  IN UINT8  Bus,
  IN UINT8  Device,
  IN UINT8  Function
  )
{
  UINT64  Address;
  UINT16  Command;
  UINT8   Index;
  UINT32  Low;
  UINT32  High;
  UINT32  SizedLow;
  UINT32  SizedHigh;
  UINT64  Size;
  UINT64  Largest;

  Address = PCI_SEGMENT_LIB_ADDRESS (0, Bus, Device, Function, 0);
  if (PciSegmentRead16 (Address + PCI_VENDOR_ID_OFFSET) == 0xFFFF) {
    return 0;
  }

  if ((PciSegmentRead8 (Address + PCI_HEADER_TYPE_OFFSET) & HEADER_LAYOUT_CODE) != HEADER_TYPE_DEVICE) {
    return 0;
  }

  Command = PciSegmentRead16 (Address + PCI_COMMAND_OFFSET);
  PciSegmentWrite16 (Address + PCI_COMMAND_OFFSET, Command & (UINT16) ~(EFI_PCI_COMMAND_MEMORY_SPACE | EFI_PCI_COMMAND_IO_SPACE));

  Largest = 0;
  for (Index = 0; Index < PCI_MAX_BAR - 1; Index++) {
    Low = PciSegmentRead32 (Address + PCI_BASE_ADDRESSREG_OFFSET + (Index * 4));

    //
    // Memory BAR (bit 0 clear), 64-bit (bits 2:1 = 10b), prefetchable (bit 3).
    //
    if (((Low & BIT0) != 0) || (((Low >> 1) & 0x3) != 0x2) || ((Low & BIT3) == 0)) {
      continue;
    }

    High = PciSegmentRead32 (Address + PCI_BASE_ADDRESSREG_OFFSET + ((Index + 1) * 4));

    PciSegmentWrite32 (Address + PCI_BASE_ADDRESSREG_OFFSET + (Index * 4), MAX_UINT32);
    PciSegmentWrite32 (Address + PCI_BASE_ADDRESSREG_OFFSET + ((Index + 1) * 4), MAX_UINT32);
    SizedLow  = PciSegmentRead32 (Address + PCI_BASE_ADDRESSREG_OFFSET + (Index * 4));
    SizedHigh = PciSegmentRead32 (Address + PCI_BASE_ADDRESSREG_OFFSET + ((Index + 1) * 4));
    PciSegmentWrite32 (Address + PCI_BASE_ADDRESSREG_OFFSET + (Index * 4), Low);
    PciSegmentWrite32 (Address + PCI_BASE_ADDRESSREG_OFFSET + ((Index + 1) * 4), High);

    Size = LShiftU64 (SizedHigh, 32) | (SizedLow & ~(UINT32)0xF);
    if (Size != 0) {
      Size = (~Size) + 1;
      if ((Size != 0) && ((Size & (Size - 1)) == 0)) {
        Largest = MAX (Largest, Size);
      }
    }

    Index++;   // the upper half occupied the next BAR register
  }

  PciSegmentWrite16 (Address + PCI_COMMAND_OFFSET, Command);
  return Largest;
}

/**
  Largest Resizable BAR size wanted by the device behind one root port.

  PcieInitDxe has already assigned bus numbers by the time anything calls this,
  so the endpoint is reachable through ECAM at the root port's secondary bus.

**/
STATIC
UINT64
GetPortMaxRebarSize (
  IN UINT8  RootPortBus
  )
{
  UINT64  Address;
  UINT8   SecondaryBus;
  UINT8   Function;
  UINT8   HeaderType;
  UINT64  Largest;
  UINT64  Size;

  Address = PCI_SEGMENT_LIB_ADDRESS (0, RootPortBus, 0, 0, 0);

  if (PciSegmentRead16 (Address + PCI_VENDOR_ID_OFFSET) == 0xFFFF) {
    return 0;
  }

  SecondaryBus = PciSegmentRead8 (Address + PCI_BRIDGE_SECONDARY_BUS_REGISTER_OFFSET);
  if ((SecondaryBus == 0) || (SecondaryBus == 0xFF)) {
    return 0;
  }

  Address = PCI_SEGMENT_LIB_ADDRESS (0, SecondaryBus, 0, 0, 0);
  if (PciSegmentRead16 (Address + PCI_VENDOR_ID_OFFSET) == 0xFFFF) {
    return 0;
  }

  //
  // A graphics card presents its display and audio functions separately and
  // only one of them carries the big BAR, so check them all.
  //
  HeaderType = PciSegmentRead8 (Address + PCI_HEADER_TYPE_OFFSET);
  Largest    = 0;

  for (Function = 0; Function < 8; Function++) {
    Size    = GetFunctionMaxRebarSize (SecondaryBus, 0, Function);
    Largest = MAX (Largest, Size);
    Size    = GetFunctionMaxBar64Size (SecondaryBus, 0, Function);
    Largest = MAX (Largest, Size);

    if ((HeaderType & HEADER_TYPE_MULTI_FUNCTION) == 0) {
      break;
    }
  }

  return Largest;
}

/**
  Read the setup selection, falling back to Auto when variable services are not
  up yet or the variable has never been written.

**/
STATIC
UINT8
GetConfiguredMode (
  VOID
  )
{
  EFI_STATUS           Status;
  UINTN                VarSize;
  PLATFORM_SETUP_DATA  SetupData;

  ZeroMem (&SetupData, sizeof (SetupData));

  VarSize = sizeof (PLATFORM_SETUP_DATA);
  Status  = gRT->GetVariable (
                   PLATFORM_SETUP_VAR,
                   &gPlatformSetupVariableGuid,
                   NULL,
                   &VarSize,
                   &SetupData
                   );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_WARN,
      "%a: %s unavailable (%r), defaulting to Auto\n",
      __FUNCTION__,
      PLATFORM_SETUP_VAR,
      Status
      ));
    return PCIE_WINDOW_MODE_AUTO;
  }

  //
  // A variable written by an earlier firmware build stops short of this field,
  // so only trust it once the stored data is known to reach that far.
  //
  if (VarSize < OFFSET_OF (PLATFORM_SETUP_DATA, PcieBarWindow) + sizeof (SetupData.PcieBarWindow)) {
    DEBUG ((DEBUG_INFO, "%a: setup variable predates this option, using Auto\n", __FUNCTION__));
    return PCIE_WINDOW_MODE_AUTO;
  }

  if (SetupData.PcieBarWindow >= PCIE_WINDOW_MODE_COUNT) {
    return PCIE_WINDOW_MODE_AUTO;
  }

  return SetupData.PcieBarWindow;
}

/**
  Pick the smallest known-safe layout that houses every port's largest
  Resizable BAR.  The experimental layouts are deliberately not reachable from
  here; a board that needs one has to be told so explicitly in setup.

**/
STATIC
UINT8
ResolveAutoMode (
  VOID
  )
{
  EFI_STATUS                         Status;
  CONFIG_PARAMS_DATA_BLOCK           *ConfigData;
  CIX_CONFIG_PARAMS_MANAGE_PROTOCOL  *ConfigManage;
  UINT64                             Wanted[PCIE_MAX_ROOTBRIDGE];
  UINTN                              Index;
  UINT8                              Mode;
  BOOLEAN                            AllFit;

  Status = gBS->LocateProtocol (&gCixConfigParamsManageProtocolGuid, NULL, (VOID **)&ConfigManage);
  if (EFI_ERROR (Status) || (ConfigManage->Data == NULL)) {
    DEBUG ((DEBUG_WARN, "%a: no link state available, staying on Stock\n", __FUNCTION__));
    return PCIE_WINDOW_MODE_STOCK;
  }

  ConfigData = ConfigManage->Data;

  for (Index = 0; Index < PCIE_MAX_ROOTBRIDGE; Index++) {
    if (ConfigData->Pcie.PcieLinkUpStatus[Index] == FALSE) {
      Wanted[Index] = 0;

      //
      // The x8 slot is enabled but its link was not up at PcieInitDxe's
      // snapshot.  That is either an empty slot or a card that trains late
      // (a Tesla V100 on an SXM2 adapter does), whose BARs cannot be probed
      // here -- ECAM access to a link-down port can hang the CPU.  Plan for a
      // 16 GB BAR so the late card still fits once the OS brings the port up
      // (Large 32G is confirmed good on hardware).  An empty slot is hidden
      // from the OS, so its larger window costs nothing.
      //
      if ((Index == 0) && (ConfigData->Pcie.PcieRpEnable[0] != FALSE)) {
        Wanted[Index] = SIZE_16GB;
      }

      continue;
    }

    Wanted[Index] = GetPortMaxRebarSize ((UINT8)mPcieResourceAppeture[Index].BusBase);

    DEBUG ((
      DEBUG_INFO,
      "%a: RB%d largest resizable BAR 0x%lx\n",
      __FUNCTION__,
      Index,
      Wanted[Index]
      ));
  }

  //
  // Only Stock and Large can be decoded at the fixed x8 base, so Auto picks
  // the smaller of the two that houses every device.
  //
  for (Mode = PCIE_WINDOW_MODE_STOCK; Mode <= PCIE_WINDOW_MODE_LARGE; Mode++) {
    AllFit = TRUE;
    for (Index = 0; Index < PCIE_MAX_ROOTBRIDGE; Index++) {
      if (!WindowFitsBar (&mLayouts[Mode][Index], Wanted[Index])) {
        AllFit = FALSE;
        break;
      }
    }

    if (AllFit) {
      return Mode;
    }
  }

  DEBUG ((
    DEBUG_WARN,
    "%a: no decodable layout houses every device; using Large (32G). A BAR "
    "larger than 16 GB cannot be placed in the x8 slot.\n",
    __FUNCTION__
    ));

  return PCIE_WINDOW_MODE_LARGE;
}

UINT8
EFIAPI
PcieGetMem64Windows (
  OUT PCIE_MEM64_WINDOW  *Windows
  )
{
  UINT8  Mode;
  UINTN  Index;

  ASSERT (Windows != NULL);

  Mode = GetConfiguredMode ();
  if (Mode == PCIE_WINDOW_MODE_AUTO) {
    Mode = ResolveAutoMode ();
  }

  //
  // The controller decodes a Size-aligned block (see PcieProgramMem64Windows),
  // so at the fixed base 0x18_00000000 only 16 GB and 32 GB can be forwarded.
  // Huge (64 GB) and Max (128 GB) are not aligned to that base: the hardware
  // stayed at 16 GB while the OS was told 64/128 GB, so Linux put BARs at
  // 0x1C_00000000 and up where nothing reached the card (Tesla V100 BAR3,
  // record Step 2 = REFUSED, Size 64 GB).  Never advertise more than the
  // controller forwards: fall back to Large (32 GB).
  //
  if ((Mode == PCIE_WINDOW_MODE_HUGE) || (Mode == PCIE_WINDOW_MODE_MAX)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: '%a' cannot be decoded at the x8 base 0x%lx; using Large (32G)\n",
      __FUNCTION__,
      mModeNames[Mode],
      mLayouts[Mode][0].Base
      ));
    Mode = PCIE_WINDOW_MODE_LARGE;
  }

  CopyMem (Windows, mLayouts[Mode], sizeof (PCIE_MEM64_WINDOW) * PCIE_MAX_ROOTBRIDGE);

#if PCIE_X8_HIGH_TEST
  if (Mode == PCIE_WINDOW_MODE_LARGE) {
    //
    // Hand the OS only the upper 16 GB of the 32 GB hardware window; see
    // PCIE_X8_HIGH_TEST.  PcieProgramMem64Windows() maps this back to the
    // full 32 GB for the controller.
    //
    Windows[0].Base = PCIE_X8_HIGH_TEST_BASE;
    Windows[0].Size = PCIE_X8_HIGH_TEST_SIZE;
    DEBUG ((DEBUG_ERROR, "%a: PCIE_X8_HIGH_TEST active, x8 window for the OS is 0x%lx + 16 GB\n",
            __FUNCTION__, PCIE_X8_HIGH_TEST_BASE));
  }
#endif

  DEBUG ((DEBUG_INFO, "%a: PCIe 64-bit window layout '%a'\n", __FUNCTION__, mModeNames[Mode]));
  for (Index = 0; Index < PCIE_MAX_ROOTBRIDGE; Index++) {
    DEBUG ((
      DEBUG_INFO,
      "  RB%d: 0x%lx..0x%lx (%ld GB)\n",
      Index,
      Windows[Index].Base,
      Windows[Index].Base + Windows[Index].Size - 1,
      RShiftU64 (Windows[Index].Size, 30)
      ));
  }

  return Mode;
}

//
// ---------------------------------------------------------------------------
// Hardware outbound window of the x8 slot
// ---------------------------------------------------------------------------
//
// The closed PcieInitDxe programs each root complex's outbound address
// translation from a hard-coded table, not from mPcieResourceAppeture.  Every
// port gets four regions (config type 1, config type 0, 32-bit memory, 64-bit
// memory); the 64-bit memory region is always 16 GB (NBITS-1 = 0x21).  So
// enlarging the window in ACPI _CRS / the device tree alone gave Linux a
// larger window than the controller forwards: anything a card had above
// 0x1B_FFFFFFFF never reached it (a Tesla V100's BAR3 at 0x1C_00000000).
//
// Register layout is Cadence HPA (see Linux pcie-cadence-hpa-regs.h and
// pci-sky1.c): AXI slave bank at controller base + 0x9000, outbound region r
// at bank + 0x1000 + r * 0x80, CPU_ADDR0 at +0x0 = address[31:8] | (NBITS-1),
// CPU_ADDR1 at +0x4 = address[63:32], PCI_ADDR0 at +0x10 = PCIe
// address[31:8] | (NBITS-1), PCI_ADDR1 at +0x14 = PCIe address[63:32].
//
// A region has two NBITS fields and both must be widened.  CPU_ADDR0 NBITS
// decides which CPU addresses the region accepts; PCI_ADDR0 NBITS decides how
// many low CPU address bits pass through into the PCIe address, the rest
// coming from PCI_ADDR.  Widening only CPU_ADDR0 to 32 GB while PCI_ADDR0
// stays at 16 GB drops bit 34: CPU 0x1C_00000000 (a 16 GB card's BAR3) goes
// out as PCIe 0x18_00000000, i.e. onto BAR1.  Linux's own
// cdns_pcie_hpa_set_outbound_region() always programs both with one NBITS.
//
#define SKY1_PCIE_X8_BASE              0x0A010000
#define SKY1_PCIE_AXI_SLAVE_OFFSET     0x9000
#define SKY1_PCIE_OB_REGION(r)         (0x1000 + ((r) * 0x80))
#define SKY1_PCIE_OB_CPU_ADDR0         0x0
#define SKY1_PCIE_OB_CPU_ADDR1         0x4
#define SKY1_PCIE_OB_PCI_ADDR0         0x10
#define SKY1_PCIE_OB_PCI_ADDR1         0x14
#define SKY1_PCIE_X8_MEM64_REGION      3
#define SKY1_PCIE_STOCK_MEM64_NBITS    34     // 16 GB, as PcieInitDxe programs it

//
// Evidence for the OS: RELEASE builds compile DEBUG() out, so the outcome of
// PcieProgramMem64Windows() is also stored in a volatile (RAM-only, never
// written to flash) UEFI variable.  Read it from Linux with
//   od -An -tx4 /sys/firmware/efi/efivars/Sky1PcieX8Window-41475a34-6867-448c-8546-fa917f509358
// (the first word is the variable's attributes).  Version 2 appends the
// PCI_ADDR half of the region after the version 1 fields.
//
#define X8WIN_STOCK_16G        1   // window is 16 GB: nothing to do
#define X8WIN_REFUSED          2   // size not a power of two aligned to the base
#define X8WIN_RP_DISABLED      3   // root port not enabled / no config data
#define X8WIN_ALREADY_SET      4   // register already holds the wanted value
#define X8WIN_UNEXPECTED       5   // register holds an unknown value: left alone
#define X8WIN_WRITTEN          6   // registers rewritten (After0/PciAfter0 = read-back)

typedef struct {
  UINT32    Version;       // 1
  UINT32    Step;          // X8WIN_*
  UINT64    Size;          // window size requested
  UINT32    Before0;       // CPU_ADDR0 as found
  UINT32    Before1;       // CPU_ADDR1 as found
  UINT32    Wanted0;       // CPU_ADDR0 value that should be there
  UINT32    After0;        // CPU_ADDR0 read back at the end
  UINT32    PciBefore0;    // PCI_ADDR0 as found
  UINT32    PciBefore1;    // PCI_ADDR1 as found
  UINT32    PciWanted0;    // PCI_ADDR0 value that should be there
  UINT32    PciAfter0;     // PCI_ADDR0 read back at the end
} X8WIN_RECORD;

STATIC EFI_GUID  mX8WindowVarGuid = {
  0x41475a34, 0x6867, 0x448c, { 0x85, 0x46, 0xfa, 0x91, 0x7f, 0x50, 0x93, 0x58 }
};

STATIC
VOID
RecordX8Window (
  IN UINT32  Step,
  IN UINT64  Size,
  IN UINT32  Before0,
  IN UINT32  Before1,
  IN UINT32  Wanted0,
  IN UINT32  After0,
  IN UINT32  PciBefore0,
  IN UINT32  PciBefore1,
  IN UINT32  PciWanted0,
  IN UINT32  PciAfter0
  )
{
  X8WIN_RECORD  Record;
  X8WIN_RECORD  Existing;
  UINTN         ExistingSize;

  //
  // This library runs from more than one driver.  Keep the call that actually
  // rewrote the registers: its Before values are the evidence of what the
  // closed PcieInitDxe left there.  A later ALREADY_SET must not replace it.
  //
  if (Step == X8WIN_ALREADY_SET) {
    ExistingSize = sizeof (Existing);
    if (!EFI_ERROR (gRT->GetVariable (L"Sky1PcieX8Window", &mX8WindowVarGuid, NULL, &ExistingSize, &Existing)) &&
        (ExistingSize == sizeof (Existing)) && (Existing.Step == X8WIN_WRITTEN))
    {
      return;
    }
  }

  Record.Version = 2;
  Record.Step    = Step;
  Record.Size    = Size;
  Record.Before0 = Before0;
  Record.Before1 = Before1;
  Record.Wanted0 = Wanted0;
  Record.After0  = After0;
  Record.PciBefore0 = PciBefore0;
  Record.PciBefore1 = PciBefore1;
  Record.PciWanted0 = PciWanted0;
  Record.PciAfter0  = PciAfter0;

  //
  // Volatile (no EFI_VARIABLE_NON_VOLATILE): RAM only.  Before variable
  // services are up this simply fails; a later caller records it.
  //
  gRT->SetVariable (
         L"Sky1PcieX8Window",
         &mX8WindowVarGuid,
         EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         sizeof (Record),
         &Record
         );
}

VOID
EFIAPI
PcieProgramMem64Windows (
  IN CONST PCIE_MEM64_WINDOW  *Windows
  )
{
  EFI_STATUS                         Status;
  CIX_CONFIG_PARAMS_MANAGE_PROTOCOL  *ConfigManage;
  UINTN                              Region;
  UINT64                             Base;
  UINT64                             Size;
  UINTN                              NBits;
  UINT32                             Addr0;
  UINT32                             Addr1;
  UINT32                             Wanted0;
  UINT32                             StockNBitsField;
  UINT32                             PciAddr0;
  UINT32                             PciAddr1;
  UINT32                             PciWanted0;

  Base = Windows[0].Base;
  Size = Windows[0].Size;

#if PCIE_X8_HIGH_TEST
  if ((Base == PCIE_X8_HIGH_TEST_BASE) && (Size == PCIE_X8_HIGH_TEST_SIZE)) {
    Base = mLayouts[PCIE_WINDOW_MODE_LARGE][0].Base;   // 0x18_00000000
    Size = mLayouts[PCIE_WINDOW_MODE_LARGE][0].Size;   // 32 GB
  }
#endif

  if (Size == LShiftU64 (1, SKY1_PCIE_STOCK_MEM64_NBITS)) {
    RecordX8Window (X8WIN_STOCK_16G, Size, 0, 0, 0, 0, 0, 0, 0, 0);
    return;   // stock 16 GB: PcieInitDxe already programmed exactly this
  }

  //
  // The controller matches an address by its bits above NBITS, so the window
  // is the Size-aligned block containing Base.  Unless Base is aligned to Size
  // that block starts lower and swallows the next ports' windows: 64 GB at
  // 0x18_00000000 would decode 0x10_00000000-0x1F_FFFFFFFF, i.e. the x2 and
  // x4 controllers' windows too.  Refuse such layouts.
  //
  if ((Size == 0) || ((Size & (Size - 1)) != 0) || ((Base & (Size - 1)) != 0)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: x8 window 0x%lx + 0x%lx is not size-aligned; the controller cannot decode it "
      "without overlapping other ports. Keeping the hardware window at 16 GB.\n",
      __FUNCTION__,
      Base,
      Size
      ));
    RecordX8Window (X8WIN_REFUSED, Size, 0, 0, 0, 0, 0, 0, 0, 0);
    return;
  }

  //
  // Only for a root complex PcieInitDxe initialised.
  //
  Status = gBS->LocateProtocol (&gCixConfigParamsManageProtocolGuid, NULL, (VOID **)&ConfigManage);
  if (EFI_ERROR (Status) || (ConfigManage->Data == NULL) ||
      (ConfigManage->Data->Pcie.PcieRpEnable[0] == FALSE))
  {
    RecordX8Window (X8WIN_RP_DISABLED, Size, 0, 0, 0, 0, 0, 0, 0, 0);
    return;
  }

  NBits  = (UINTN)HighBitSet64 (Size);
  Region = SKY1_PCIE_X8_BASE + SKY1_PCIE_AXI_SLAVE_OFFSET + SKY1_PCIE_OB_REGION (SKY1_PCIE_X8_MEM64_REGION);

  Addr0      = MmioRead32 (Region + SKY1_PCIE_OB_CPU_ADDR0);
  Addr1      = MmioRead32 (Region + SKY1_PCIE_OB_CPU_ADDR1);
  PciAddr0   = MmioRead32 (Region + SKY1_PCIE_OB_PCI_ADDR0);
  PciAddr1   = MmioRead32 (Region + SKY1_PCIE_OB_PCI_ADDR1);
  Wanted0    = ((UINT32)Base & 0xFFFFFF00) | (UINT32)(NBits - 1);
  //
  // PcieInitDxe programs PCI_ADDR0 NBITS-1 = 63 (all address bits pass
  // through, PCI_ADDR1 = 0): already wide enough, leave it.  Only widen it
  // when it passes fewer bits than the CPU side now accepts.
  //
  if ((PciAddr0 & 0x3F) >= (UINT32)(NBits - 1)) {
    PciWanted0 = PciAddr0;
  } else {
    PciWanted0 = (PciAddr0 & 0xFFFFFF00) | (UINT32)(NBits - 1);
  }
  StockNBitsField = SKY1_PCIE_STOCK_MEM64_NBITS - 1;

  if ((Addr0 == Wanted0) && (Addr1 == (UINT32)RShiftU64 (Base, 32)) && (PciAddr0 == PciWanted0)) {
    RecordX8Window (X8WIN_ALREADY_SET, Size, Addr0, Addr1, Wanted0, Addr0, PciAddr0, PciAddr1, PciWanted0, PciAddr0);
    return;   // already done (this library is linked into more than one driver)
  }

  //
  // Only rewrite values PcieInitDxe is known to program, or this function's
  // own earlier (possibly partial) result; anything else means a different
  // firmware layout, which this code must not guess at.
  //
  if (((Addr0 != (((UINT32)Base & 0xFFFFFF00) | StockNBitsField)) && (Addr0 != Wanted0)) ||
      (Addr1 != (UINT32)RShiftU64 (Base, 32)) ||
      (((PciAddr0 & 0x3F) != StockNBitsField) && (PciAddr0 != PciWanted0) && ((PciAddr0 & 0x3F) < (UINT32)(NBits - 1))))
  {
    DEBUG ((
      DEBUG_ERROR,
      "%a: unexpected x8 outbound region %d (CPU_ADDR0 0x%08x CPU_ADDR1 0x%08x PCI_ADDR0 0x%08x PCI_ADDR1 0x%08x); not changed\n",
      __FUNCTION__,
      SKY1_PCIE_X8_MEM64_REGION,
      Addr0,
      Addr1,
      PciAddr0,
      PciAddr1
      ));
    RecordX8Window (X8WIN_UNEXPECTED, Size, Addr0, Addr1, Wanted0, Addr0, PciAddr0, PciAddr1, PciWanted0, PciAddr0);
    return;
  }

  //
  // PCIe side first: widening its pass-through while the CPU side still
  // accepts only 16 GB changes nothing for addresses already in use.
  //
  if (PciAddr0 != PciWanted0) {
    MmioWrite32 (Region + SKY1_PCIE_OB_PCI_ADDR0, PciWanted0);
  }

  MmioWrite32 (Region + SKY1_PCIE_OB_CPU_ADDR0, Wanted0);
  RecordX8Window (
    X8WIN_WRITTEN,
    Size,
    Addr0,
    Addr1,
    Wanted0,
    MmioRead32 (Region + SKY1_PCIE_OB_CPU_ADDR0),
    PciAddr0,
    PciAddr1,
    PciWanted0,
    MmioRead32 (Region + SKY1_PCIE_OB_PCI_ADDR0)
    );

  DEBUG ((
    DEBUG_ERROR,   // ERROR level so it shows in RELEASE logs: this changes what reaches the slot
    "%a: x8 outbound 64-bit window now 0x%lx..0x%lx (%d GB)\n",
    __FUNCTION__,
    Base,
    Base + Size - 1,
    (UINT32)RShiftU64 (Size, 30)
    ));
}
