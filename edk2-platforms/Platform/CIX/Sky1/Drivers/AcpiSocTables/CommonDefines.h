/** @file

  Copyright 2024 Cix Technology Group Co., Ltd. All Rights Reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#ifndef __ACPI_TABLE_COMMON_DEFINE_H__
#define __ACPI_TABLE_COMMON_DEFINE_H__

#define GPIO_ACTIVE_HIGH 0
#define GPIO_ACTIVE_LOW  1

#define CPU_LPIB_STATE0_MIN_RES     0     // Min Residency (us)
#define CPU_LPIB_STATE0_WAKEUP_LAT  0     // Wakeup Latency (us)
#define CPU_LPIB_STATE1_MIN_RES     3000  // Min Residency (us)
#define CPU_LPIB_STATE1_WAKEUP_LAT  360   // Wakeup Latency (us)
#define CPU_LPIB_STATE2_MIN_RES     10000 // Min Residency (us)
#define CPU_LPIB_STATE2_WAKEUP_LAT  500   // Wakeup Latency (us)
#define CPU_LPIL_STATE0_MIN_RES     0     // Min Residency (us)
#define CPU_LPIL_STATE0_WAKEUP_LAT  0     // Wakeup Latency (us)
#define CPU_LPIL_STATE1_MIN_RES     3000  // Min Residency (us)
#define CPU_LPIL_STATE1_WAKEUP_LAT  360   // Wakeup Latency (us)
#define CPU_LPIL_STATE2_MIN_RES     10000 // Min Residency (us)
#define CPU_LPIL_STATE2_WAKEUP_LAT  500   // Wakeup Latency (us)

// DST
#define RDR_RES_BASE   0x83000000
#define RDR_RES_SIZE   0x400000
#define MNTNDUMP_ADDR  0x83de0000
#define MNTNDUMP_SIZE  0x20000

#define RAMOOPS_RES_BASE   0x83d00000
#define RAMOOPS_RES_SIZE   0xE0000

// IORT
#define PCIE_SMMU_ENABLE        1
#define MM_HUB_SMMU_ENABLE      1
#define SUB_SYSTEM_SMMU_ENABLE  0

// MM Hub, the following defines are valid when MM_HUB_SMMU_ENABLE = 1.
#define DPU_SMMU_ENABLE  1
#define NPU_SMMU_ENABLE  1
// Allow platform-specific overrides via -DISP_SMMU_ENABLE=0 / -DCSI_SMMU_ENABLE=0
// (e.g. O6 has no camera modules so disables ISP/CSI SMMU IORT nodes to match the DSDT)
#ifndef ISP_SMMU_ENABLE
#define ISP_SMMU_ENABLE  1
#endif
#ifndef CSI_SMMU_ENABLE
#define CSI_SMMU_ENABLE  1
#endif

// GTDT
#define GTDT_WATCHDOG_ENABLE  1

// SMMU identifier
#define PCIE_SMMU_ID        0
#define MMHUB_SMMU_ID       1
#define SUB_SYSTEM_SMMU_ID  2

// DEBUG
#define ASL_UART_DEBUG_ENABLE  1

// RMR
#define RMR_GOP_ENABLE  1

//
// CIX vendor Cadence PCIe controller nodes (CIXH2020, PRC0-PRC4).
//
// Only CIX's vendor kernel binds these.  Mainline Linux drives the root
// complexes as generic ECAM host bridges through the PNP0A08 PCI0-PCI4 nodes;
// its sky1-pcie driver is device-tree only and has no CIXH2020 match.  Present
// PRCx nodes therefore do nothing on mainline except fail platform-device
// creation (-16, over their DWordIo window, which arm64 cannot represent) and
// risk double-claiming ECAM.  Set to 1 only for a CIX vendor kernel.
//
#define VENDOR_PCIE_NODES_ENABLE  0

//
// x8 slot (PCIe requester IDs 0xC000-0xFFFF, buses C0-FF) bypasses the PCIe
// SMMU.  Under SMMU translation a Tesla V100 fails RmInitAdapter
// (0x24:0x72) on drivers 550 and 580; with iommu.passthrough=1 it initialises,
// but global passthrough breaks the USB/storage controllers.  So only the x8
// slot is taken out of translation:
//   - the IORT root-complex node maps 0xC000-0xFFFF straight to the ITS (Linux
//     attaches no IOMMU domain to those devices), and
//   - a PCIe RMR node lists 0xC000-0xFFFF, so Linux installs bypass stream
//     table entries for them when the shared SMMU starts.  Without the RMR the
//     SMMU, which the other ports keep enabled, would abort the x8 traffic
//     (C_BAD_STREAMID).
// Set to 0 to translate the x8 slot like every other port again.
//
#define PCIE_X8_SMMU_BYPASS  1

//
// PCIe controls the OS may take over through _OSC (PCI Firmware Spec 4.5):
//   BIT0 native hot plug   BIT1 SHPC   BIT2 PME   BIT3 AER
//   BIT4 PCIe capability structure   BIT5 LTR   BIT7 DPC
// 0xFD (everything but SHPC, used since V2.3) made the onboard RTL8126 issue a
// DMA write to address 0 for roughly every packet -- the arm-smmu-v3
// F_TRANSLATION storm -- under r8169 and r8126 alike; booting with
// pcie_ports=compat (Linux requests no _OSC control) made it stop completely
// with the SMMU still translating.  0x10 grants only the capability structure,
// as CIX/Radxa firmware does.  Trade-off: Linux no longer handles AER/PME/
// hotplug/LTR/DPC natively, and logs "_OSC: platform does not support" for
// them.  Narrow down by adding bits back one at a time if needed.
//
#define PCIE_OSC_CONTROL_MASK  0x10

#define PMCG_ENABLE     0
#if PMCG_ENABLE
  #define PCIE_PMCG_ENABLE        PCIE_SMMU_ENABLE
  #define MM_HUB_PMCG_ENABLE      MM_HUB_SMMU_ENABLE
  #define SUB_SYSTEM_PMCG_ENABLE  SUB_SYSTEM_SMMU_ENABLE
#else
  #define PCIE_PMCG_ENABLE        0
  #define MM_HUB_PMCG_ENABLE      0
  #define SUB_SYSTEM_PMCG_ENABLE  0
#endif

#endif
