/** @file
  Generic version of arch-specific functionality for DxeLoad.

  Copyright (c) 2006 - 2018, Intel Corporation. All rights reserved.<BR>
  Copyright 2024 Google LLC

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/HobLib.h>
#include <Library/ArmMmuLib.h>
#include <Library/ArmLib.h>

#include "UefiPayloadEntry.h"

#define STACK_SIZE       0x20000
#define MAX_DESCRIPTORS  256

STATIC ARM_MEMORY_REGION_DESCRIPTOR  VirtualMemoryTable[MAX_DESCRIPTORS];

/**
  Configure MMU based on HOB memory descriptors.
**/
STATIC
EFI_STATUS
ConfigureMmuFromHobs (
  VOID
  )
{
  EFI_PEI_HOB_POINTERS         Hob;
  EFI_HOB_RESOURCE_DESCRIPTOR  *Resource;
  VOID                         *TranslationTableBase;
  UINTN                        TranslationTableSize;
  UINTN                        Idx = 0;
  UINT64                       MaxAddress = 0;

  // First pass: find the maximum address
  Hob.Raw = GetFirstHob (EFI_HOB_TYPE_RESOURCE_DESCRIPTOR);
  while (Hob.Raw != NULL) {
    Resource = (EFI_HOB_RESOURCE_DESCRIPTOR *)Hob.Raw;
    UINT64 EndAddr = Resource->PhysicalStart + Resource->ResourceLength;
    if (EndAddr > MaxAddress) {
      MaxAddress = EndAddr;
    }
    Hob.Raw = GET_NEXT_HOB (Hob);
    Hob.Raw = GetNextHob (EFI_HOB_TYPE_RESOURCE_DESCRIPTOR, Hob.Raw);
  }

  // Map all RAM as write-back cacheable (0 to MaxAddress)
  // This is a simple approach that covers all memory including gaps
  VirtualMemoryTable[Idx].PhysicalBase = 0;
  VirtualMemoryTable[Idx].VirtualBase  = 0;
  VirtualMemoryTable[Idx].Length       = ALIGN_VALUE (MaxAddress, SIZE_2MB);
  VirtualMemoryTable[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;
  Idx++;

  // Map device memory for MMIO (PCI, UART, etc.)
  // QEMU virt has devices at 0x0900_0000 (UART) and higher
  // Map 0x0000_0000 - 0x4000_0000 as device memory for peripherals
  // But we already mapped 0-MaxAddress as WB, so we need to be careful
  // Actually, let's just map the known device regions

  // PL011 UART at 0x0900_0000
  VirtualMemoryTable[Idx].PhysicalBase = 0x09000000;
  VirtualMemoryTable[Idx].VirtualBase  = 0x09000000;
  VirtualMemoryTable[Idx].Length       = SIZE_4KB;
  VirtualMemoryTable[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  // PCIe ECAM at 0x40_1000_0000 (256MB for 256 buses)
  VirtualMemoryTable[Idx].PhysicalBase = 0x4010000000ULL;
  VirtualMemoryTable[Idx].VirtualBase  = 0x4010000000ULL;
  VirtualMemoryTable[Idx].Length       = SIZE_256MB;
  VirtualMemoryTable[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  // PCIe MMIO32 at 0x1000_0000 - 0x3EFF_0000
  VirtualMemoryTable[Idx].PhysicalBase = 0x10000000;
  VirtualMemoryTable[Idx].VirtualBase  = 0x10000000;
  VirtualMemoryTable[Idx].Length       = 0x2F000000;
  VirtualMemoryTable[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  // PCIe MMIO64 at 0x80_0000_0000
  VirtualMemoryTable[Idx].PhysicalBase = 0x8000000000ULL;
  VirtualMemoryTable[Idx].VirtualBase  = 0x8000000000ULL;
  VirtualMemoryTable[Idx].Length       = 0x8000000000ULL;
  VirtualMemoryTable[Idx].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;
  Idx++;

  // Terminate the table
  VirtualMemoryTable[Idx].PhysicalBase = 0;
  VirtualMemoryTable[Idx].VirtualBase  = 0;
  VirtualMemoryTable[Idx].Length       = 0;
  VirtualMemoryTable[Idx].Attributes   = 0;

  DEBUG ((DEBUG_INFO, "ConfigureMmuFromHobs: MaxAddress=0x%lx, mapping %d regions\n", MaxAddress, Idx));

  return ArmConfigureMmu (VirtualMemoryTable, &TranslationTableBase, &TranslationTableSize);
}

/**
   Transfers control to DxeCore.

   This function performs a CPU architecture specific operations to execute
   the entry point of DxeCore with the parameters of HobList.
   It also installs EFI_END_OF_PEI_PPI to signal the end of PEI phase.

   @param DxeCoreEntryPoint         The entry point of DxeCore.
   @param HobList                   The start of HobList passed to DxeCore.

**/
VOID
HandOffToDxeCore (
  IN EFI_PHYSICAL_ADDRESS  DxeCoreEntryPoint,
  IN EFI_PEI_HOB_POINTERS  HobList
  )
{
  VOID                          *BaseOfStack;
  VOID                          *TopOfStack;
  EFI_HOB_HANDOFF_INFO_TABLE    *HandoffHob;
  EFI_STATUS                    Status;

  //
  // Enable MMU if not already enabled
  //
  if (!ArmMmuEnabled ()) {
    Status = ConfigureMmuFromHobs ();
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "HandOffToDxeCore: Failed to enable MMU: %r\n", Status));
      CpuDeadLoop ();
    }
  }

  //
  // Clear XP (no-execute) for the entire payload memory region.
  // The parent firmware's page tables mark memory as non-executable.
  //
  HandoffHob = (EFI_HOB_HANDOFF_INFO_TABLE *)HobList.Raw;
  ArmSetMemoryAttributes (
    HandoffHob->EfiMemoryBottom,
    HandoffHob->EfiMemoryTop - HandoffHob->EfiMemoryBottom,
    0,
    EFI_MEMORY_XP
    );

  //
  // Allocate 128KB for the Stack
  //
  BaseOfStack = AllocatePages (EFI_SIZE_TO_PAGES (STACK_SIZE));
  ASSERT (BaseOfStack != NULL);

  //
  // Compute the top of the stack we were allocated. Pre-allocate a UINTN
  // for safety.
  //
  TopOfStack = (VOID *)((UINTN)BaseOfStack + EFI_SIZE_TO_PAGES (STACK_SIZE) * EFI_PAGE_SIZE - CPU_STACK_ALIGNMENT);
  TopOfStack = ALIGN_POINTER (TopOfStack, CPU_STACK_ALIGNMENT);

  //
  // Update the contents of BSP stack HOB to reflect the real stack info passed to DxeCore.
  //
  UpdateStackHob ((EFI_PHYSICAL_ADDRESS)(UINTN)BaseOfStack, STACK_SIZE);

  //
  // Transfer the control to the entry point of DxeCore.
  //
  SwitchStack (
    (SWITCH_STACK_ENTRY_POINT)(UINTN)DxeCoreEntryPoint,
    HobList.Raw,
    NULL,
    TopOfStack
    );
}
