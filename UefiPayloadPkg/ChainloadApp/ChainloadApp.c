/** @file
  Chainload Application - Loads embedded payload FD and transfers control

  Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Pi/PiDxeCis.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/BaseLib.h>
#include <Guid/Acpi.h>
#include <Guid/SmBios.h>
#include <Pi/PiHob.h>
#include <UniversalPayload/SerialPortInfo.h>
#include <UniversalPayload/ExtraData.h>
#include <UniversalPayload/SmbiosTable.h>
#include <UniversalPayload/AcpiTable.h>
#include <UniversalPayload/PciRootBridges.h>
#include <Guid/MemoryMapInfoGuid.h>
#include <Guid/SerialPortInfoGuid.h>
#include <Guid/AcpiBoardInfoGuid.h>
#include <IndustryStandard/Acpi.h>
#include <IndustryStandard/MemoryMappedConfigurationSpaceAccessTable.h>

// EmbeddedPayload.h is included via -include flag from build directory

#define PAYLOAD_OFFSET 0x100000
#define FV_SIGNATURE SIGNATURE_32('_','F','V','H')

typedef struct {
  UINT8   ZeroVector[16];
  EFI_GUID FileSystemGuid;
  UINT64  FvLength;
  UINT32  Signature;
} FV_HEADER;

typedef VOID (EFIAPI *PAYLOAD_ENTRY)(UINTN HobList);

// Architecture-specific payload entry (in X64/PayloadEntry.nasm or AArch64/PayloadEntry.S)
VOID EFIAPI JumpToPayload (UINTN NewStack, UINTN HobList, UINTN EntryPoint);

/**
  Find the entry point of a PE/COFF image or FV.
  
  @param ImageBase  Base address of the image
  @return           Entry point offset, or (UINT32)-1 if not found
**/
UINT32
FindPeEntryPoint (
  IN VOID *ImageBase
  )
{
  UINT8 *Base = (UINT8 *)ImageBase;
  UINT32 PeHeaderOffset;
  UINT32 EntryPointRva;
  
#if defined(MDE_CPU_AARCH64)
  // AARCH64 FVs have a branch instruction at offset 0
  // Check for ARM64 branch instruction (0x14xxxxxx)
  UINT32 FirstWord = *(UINT32 *)Base;
  if ((FirstWord & 0xFC000000) == 0x14000000) {
    // It's a branch - the FV entry is at offset 0
    return 0;
  }
#endif

  // Check for MZ signature
  if (Base[0] != 'M' || Base[1] != 'Z') {
    // Try to find MZ in first 4KB
    for (UINTN i = 0; i < 0x1000; i += 4) {
      if (Base[i] == 'M' && Base[i+1] == 'Z') {
        Base = &Base[i];
        break;
      }
    }
    if (Base[0] != 'M' || Base[1] != 'Z') {
      return (UINT32)-1;
    }
  }
  
  // Get PE header offset
  PeHeaderOffset = *(UINT32 *)(Base + 0x3C);
  if (PeHeaderOffset > 0x1000) {
    return (UINT32)-1;
  }
  
  // Check PE signature
  if (Base[PeHeaderOffset] != 'P' || Base[PeHeaderOffset + 1] != 'E') {
    return (UINT32)-1;
  }
  
  // Get entry point RVA (offset 0x28 in COFF header)
  EntryPointRva = *(UINT32 *)(Base + PeHeaderOffset + 0x28);
  
  return (UINT32)((UINTN)Base - (UINTN)ImageBase) + EntryPointRva;
}

/**
  Find MCFG table and extract PCIe ECAM base address.
  
  @param[in]  Rsdp       ACPI RSDP pointer
  @param[out] EcamBase   PCIe ECAM base address
  @param[out] EcamSize   PCIe ECAM size (optional, can be NULL)
  
  @retval TRUE   MCFG found and ECAM base extracted
  @retval FALSE  MCFG not found
**/
BOOLEAN
FindPcieEcamBase (
  IN  EFI_PHYSICAL_ADDRESS  Rsdp,
  OUT UINT64                *EcamBase,
  OUT UINT64                *EcamSize  OPTIONAL
  )
{
  EFI_ACPI_DESCRIPTION_HEADER                                    *Xsdt;
  EFI_ACPI_MEMORY_MAPPED_CONFIGURATION_BASE_ADDRESS_TABLE_HEADER *Mcfg;
  EFI_ACPI_MEMORY_MAPPED_ENHANCED_CONFIGURATION_SPACE_BASE_ADDRESS_ALLOCATION_STRUCTURE *McfgEntry;
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER                   *RsdpPtr;
  UINT64                                                         *TablePtr;
  UINTN                                                          EntryCount;
  UINTN                                                          Index;

  if (Rsdp == 0 || EcamBase == NULL) {
    return FALSE;
  }

  RsdpPtr = (EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER *)(UINTN)Rsdp;
  
  // Get XSDT (prefer XSDT over RSDT for 64-bit addresses)
  if (RsdpPtr->Revision >= 2 && RsdpPtr->XsdtAddress != 0) {
    Xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)RsdpPtr->XsdtAddress;
  } else {
    // Fall back to RSDT - but RSDT uses 32-bit pointers
    return FALSE;
  }

  // Search XSDT for MCFG table
  EntryCount = (Xsdt->Length - sizeof(EFI_ACPI_DESCRIPTION_HEADER)) / sizeof(UINT64);
  TablePtr = (UINT64 *)((UINTN)Xsdt + sizeof(EFI_ACPI_DESCRIPTION_HEADER));

  for (Index = 0; Index < EntryCount; Index++) {
    EFI_ACPI_DESCRIPTION_HEADER *Table = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)TablePtr[Index];
    if (Table->Signature == EFI_ACPI_2_0_MEMORY_MAPPED_CONFIGURATION_BASE_ADDRESS_TABLE_SIGNATURE) {
      Mcfg = (EFI_ACPI_MEMORY_MAPPED_CONFIGURATION_BASE_ADDRESS_TABLE_HEADER *)Table;
      // First allocation structure follows the header
      McfgEntry = (EFI_ACPI_MEMORY_MAPPED_ENHANCED_CONFIGURATION_SPACE_BASE_ADDRESS_ALLOCATION_STRUCTURE *)
                  ((UINTN)Mcfg + sizeof(EFI_ACPI_MEMORY_MAPPED_CONFIGURATION_BASE_ADDRESS_TABLE_HEADER));
      
      *EcamBase = McfgEntry->BaseAddress;
      if (EcamSize != NULL) {
        // Size = (EndBus - StartBus + 1) * 256 functions * 4KB per function
        *EcamSize = ((UINT64)(McfgEntry->EndBusNumber - McfgEntry->StartBusNumber + 1)) << 20;
      }
      return TRUE;
    }
  }

  return FALSE;
}

VOID *
BuildSimpleHobList (
  IN EFI_PHYSICAL_ADDRESS FvBase,
  IN UINT64 FvSize,
  IN EFI_MEMORY_DESCRIPTOR *MemoryMap,
  IN UINTN MemoryMapSize,
  IN UINTN DescriptorSize,
  IN EFI_PHYSICAL_ADDRESS AcpiRsdp,
  IN EFI_PHYSICAL_ADDRESS SmbiosTable,
  IN EFI_GCD_MEMORY_SPACE_DESCRIPTOR *GcdMemoryMap,
  IN UINTN GcdMemoryMapCount
  )
{
  VOID *HobList;
  EFI_HOB_HANDOFF_INFO_TABLE *HandoffHob;
  EFI_HOB_RESOURCE_DESCRIPTOR *ResHob;
  EFI_HOB_CPU *CpuHob;
  EFI_HOB_GUID_TYPE *GuidHob;
  UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO *SerialInfo;
  EFI_HOB_GENERIC_HEADER *HobEnd;
  UINTN HobOffset;
  EFI_MEMORY_DESCRIPTOR *Entry;
  UINTN Index;
  EFI_PHYSICAL_ADDRESS MemoryBottom, MemoryTop;
  UINTN GuidHobSize;

  // Allocate 256KB for HOB list
  HobList = AllocatePages (64);
  if (HobList == NULL) {
    return NULL;
  }

  ZeroMem (HobList, 0x40000);
  HobOffset = 0;

  // Find memory bounds from memory map
  MemoryBottom = 0xFFFFFFFFFFFFFFFF;
  MemoryTop = 0;
  
  for (Index = 0; Index < MemoryMapSize / DescriptorSize; Index++) {
    Entry = (EFI_MEMORY_DESCRIPTOR *)((UINTN)MemoryMap + Index * DescriptorSize);
    if (Entry->Type == EfiConventionalMemory || Entry->Type == EfiBootServicesCode || 
        Entry->Type == EfiBootServicesData) {
      if (Entry->PhysicalStart < MemoryBottom) {
        MemoryBottom = Entry->PhysicalStart;
      }
      if (Entry->PhysicalStart + EFI_PAGES_TO_SIZE(Entry->NumberOfPages) > MemoryTop) {
        MemoryTop = Entry->PhysicalStart + EFI_PAGES_TO_SIZE(Entry->NumberOfPages);
      }
    }
  }

  // Ensure we have valid bounds
  if (MemoryBottom == 0xFFFFFFFFFFFFFFFF) {
    MemoryBottom = 0x100000;  // 1MB
  }
  if (MemoryTop == 0) {
    MemoryTop = 0x40000000;  // 1GB
  }

  // Ensure HOB list is within memory range
  if ((UINTN)HobList < MemoryBottom) {
    MemoryBottom = (UINTN)HobList;
  }
  if ((UINTN)HobList + 0x40000 > MemoryTop) {
    MemoryTop = (UINTN)HobList + 0x40000;
  }

  // Handoff HOB
  HandoffHob = (EFI_HOB_HANDOFF_INFO_TABLE *)((UINTN)HobList + HobOffset);
  HandoffHob->Header.HobType = EFI_HOB_TYPE_HANDOFF;
  HandoffHob->Header.HobLength = sizeof(EFI_HOB_HANDOFF_INFO_TABLE);
  HandoffHob->Header.Reserved = 0;
  HandoffHob->Version = EFI_HOB_HANDOFF_TABLE_VERSION;
  HandoffHob->BootMode = BOOT_WITH_FULL_CONFIGURATION;
  HandoffHob->EfiMemoryTop = MemoryTop;
  HandoffHob->EfiMemoryBottom = MemoryBottom;
  // Free memory is the HOB list area
  HandoffHob->EfiFreeMemoryBottom = (EFI_PHYSICAL_ADDRESS)((UINTN)HobList + 0x1000);
  HandoffHob->EfiFreeMemoryTop = (EFI_PHYSICAL_ADDRESS)((UINTN)HobList + 0x40000);
  HobOffset += sizeof(EFI_HOB_HANDOFF_INFO_TABLE);

  // CPU HOB
  CpuHob = (EFI_HOB_CPU *)((UINTN)HobList + HobOffset);
  CpuHob->Header.HobType = EFI_HOB_TYPE_CPU;
  CpuHob->Header.HobLength = sizeof(EFI_HOB_CPU);
  CpuHob->Header.Reserved = 0;
  CpuHob->SizeOfMemorySpace = 36;
  CpuHob->SizeOfIoSpace = 16;
  HobOffset += sizeof(EFI_HOB_CPU);

  // Create SBL-format memory map HOB (gLoaderMemoryMapInfoGuid)
  // Count memory entries first
  UINTN MemEntryCount = 0;
  for (Index = 0; Index < MemoryMapSize / DescriptorSize; Index++) {
    Entry = (EFI_MEMORY_DESCRIPTOR *)((UINTN)MemoryMap + Index * DescriptorSize);
    if (Entry->NumberOfPages > 0) {
      MemEntryCount++;
    }
  }
  // Add MMIO entries
  for (Index = 0; Index < GcdMemoryMapCount; Index++) {
    if (GcdMemoryMap[Index].GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo &&
        GcdMemoryMap[Index].Length > 0) {
      MemEntryCount++;
    }
  }
  
  // Build the SBL memory map HOB
  UINTN MemMapHobSize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(MEMORY_MAP_INFO) + 
                        MemEntryCount * sizeof(MEMORY_MAP_ENTRY);
  GuidHob = (EFI_HOB_GUID_TYPE *)((UINTN)HobList + HobOffset);
  GuidHob->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
  GuidHob->Header.HobLength = (UINT16)MemMapHobSize;
  GuidHob->Header.Reserved = 0;
  CopyGuid(&GuidHob->Name, &gLoaderMemoryMapInfoGuid);
  
  MEMORY_MAP_INFO *MemMapInfo = (MEMORY_MAP_INFO *)(GuidHob + 1);
  MemMapInfo->Revision = 1;
  MemMapInfo->Reserved0[0] = 0;
  MemMapInfo->Reserved0[1] = 0;
  MemMapInfo->Reserved0[2] = 0;
  MemMapInfo->Count = (UINT32)MemEntryCount;
  
  UINTN EntryIdx = 0;
  // Add RAM entries
  for (Index = 0; Index < MemoryMapSize / DescriptorSize && EntryIdx < MemEntryCount; Index++) {
    Entry = (EFI_MEMORY_DESCRIPTOR *)((UINTN)MemoryMap + Index * DescriptorSize);
    if (Entry->NumberOfPages > 0) {
      MemMapInfo->Entry[EntryIdx].Base = Entry->PhysicalStart;
      MemMapInfo->Entry[EntryIdx].Size = EFI_PAGES_TO_SIZE(Entry->NumberOfPages);
      // Map EFI memory types to SBL types (1=RAM, 2=Reserved, 3=ACPI, 4=NVS, 5=MMIO)
      switch (Entry->Type) {
        case EfiConventionalMemory:
        case EfiBootServicesCode:
        case EfiBootServicesData:
        case EfiLoaderCode:
        case EfiLoaderData:
          MemMapInfo->Entry[EntryIdx].Type = 1;  // RAM
          break;
        case EfiRuntimeServicesCode:
        case EfiRuntimeServicesData:
        case EfiReservedMemoryType:
          MemMapInfo->Entry[EntryIdx].Type = 2;  // Reserved
          break;
        case EfiACPIReclaimMemory:
          MemMapInfo->Entry[EntryIdx].Type = 3;  // ACPI
          break;
        case EfiACPIMemoryNVS:
          MemMapInfo->Entry[EntryIdx].Type = 4;  // NVS
          break;
        case EfiMemoryMappedIO:
        case EfiMemoryMappedIOPortSpace:
          MemMapInfo->Entry[EntryIdx].Type = 5;  // MMIO
          break;
        default:
          MemMapInfo->Entry[EntryIdx].Type = 2;  // Reserved
          break;
      }
      MemMapInfo->Entry[EntryIdx].Flag = 0;
      ZeroMem(MemMapInfo->Entry[EntryIdx].Reserved, 6);
      EntryIdx++;
    }
  }
  // Add MMIO entries from GCD
  for (Index = 0; Index < GcdMemoryMapCount && EntryIdx < MemEntryCount; Index++) {
    if (GcdMemoryMap[Index].GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo &&
        GcdMemoryMap[Index].Length > 0) {
      MemMapInfo->Entry[EntryIdx].Base = GcdMemoryMap[Index].BaseAddress;
      MemMapInfo->Entry[EntryIdx].Size = GcdMemoryMap[Index].Length;
      MemMapInfo->Entry[EntryIdx].Type = 5;  // MMIO
      MemMapInfo->Entry[EntryIdx].Flag = 0;
      ZeroMem(MemMapInfo->Entry[EntryIdx].Reserved, 6);
      EntryIdx++;
    }
  }
  HobOffset += MemMapHobSize;

  // Add a large resource descriptor covering the entire memory range
  // This ensures FindResourceDescriptorByRange succeeds
  ResHob = (EFI_HOB_RESOURCE_DESCRIPTOR *)((UINTN)HobList + HobOffset);
  ResHob->Header.HobType = EFI_HOB_TYPE_RESOURCE_DESCRIPTOR;
  ResHob->Header.HobLength = sizeof(EFI_HOB_RESOURCE_DESCRIPTOR);
  ResHob->Header.Reserved = 0;
  ResHob->ResourceType = EFI_RESOURCE_SYSTEM_MEMORY;
  ResHob->ResourceAttribute = EFI_RESOURCE_ATTRIBUTE_PRESENT |
                              EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
                              EFI_RESOURCE_ATTRIBUTE_TESTED |
                              EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE;
  ResHob->PhysicalStart = MemoryBottom;
  ResHob->ResourceLength = MemoryTop - MemoryBottom;
  HobOffset += sizeof(EFI_HOB_RESOURCE_DESCRIPTOR);

  // Create resource descriptor HOBs for each memory region
  UINTN ResourceHobCount = 0;
  for (Index = 0; Index < MemoryMapSize / DescriptorSize; Index++) {
    Entry = (EFI_MEMORY_DESCRIPTOR *)((UINTN)MemoryMap + Index * DescriptorSize);
    
    // Create HOBs for all RAM types, limit to reasonable count
    if ((Entry->Type == EfiConventionalMemory || Entry->Type == EfiBootServicesCode || 
        Entry->Type == EfiBootServicesData || Entry->Type == EfiLoaderCode ||
        Entry->Type == EfiLoaderData || Entry->Type == EfiRuntimeServicesCode ||
        Entry->Type == EfiRuntimeServicesData || Entry->Type == EfiACPIReclaimMemory ||
        Entry->Type == EfiACPIMemoryNVS) && ResourceHobCount < 64) {
      ResHob = (EFI_HOB_RESOURCE_DESCRIPTOR *)((UINTN)HobList + HobOffset);
      ResHob->Header.HobType = EFI_HOB_TYPE_RESOURCE_DESCRIPTOR;
      ResHob->Header.HobLength = sizeof(EFI_HOB_RESOURCE_DESCRIPTOR);
      ResHob->Header.Reserved = 0;
      ResHob->ResourceType = EFI_RESOURCE_SYSTEM_MEMORY;
      ResHob->ResourceAttribute = EFI_RESOURCE_ATTRIBUTE_PRESENT |
                                  EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
                                  EFI_RESOURCE_ATTRIBUTE_TESTED |
                                  EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE;
      ResHob->PhysicalStart = Entry->PhysicalStart;
      ResHob->ResourceLength = EFI_PAGES_TO_SIZE(Entry->NumberOfPages);
      HobOffset += sizeof(EFI_HOB_RESOURCE_DESCRIPTOR);
      ResourceHobCount++;
    }
  }

  // Create MMIO resource HOBs from GCD memory map (for AARCH64 MMU setup)
  for (Index = 0; Index < GcdMemoryMapCount && ResourceHobCount < 64; Index++) {
    if (GcdMemoryMap[Index].GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo &&
        GcdMemoryMap[Index].Length > 0) {
      ResHob = (EFI_HOB_RESOURCE_DESCRIPTOR *)((UINTN)HobList + HobOffset);
      ResHob->Header.HobType = EFI_HOB_TYPE_RESOURCE_DESCRIPTOR;
      ResHob->Header.HobLength = sizeof(EFI_HOB_RESOURCE_DESCRIPTOR);
      ResHob->Header.Reserved = 0;
      ResHob->ResourceType = EFI_RESOURCE_MEMORY_MAPPED_IO;
      ResHob->ResourceAttribute = EFI_RESOURCE_ATTRIBUTE_PRESENT |
                                  EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
                                  EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE;
      ResHob->PhysicalStart = GcdMemoryMap[Index].BaseAddress;
      ResHob->ResourceLength = GcdMemoryMap[Index].Length;
      HobOffset += sizeof(EFI_HOB_RESOURCE_DESCRIPTOR);
      ResourceHobCount++;
    }
  }

  // Don't create FV HOB here - UefiPayloadEntry creates it from ExtraData

  // SBL Serial Port Info GUID HOB
  SERIAL_PORT_INFO *SblSerialInfo;
  GuidHobSize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(SERIAL_PORT_INFO);
  
  GuidHob = (EFI_HOB_GUID_TYPE *)((UINTN)HobList + HobOffset);
  GuidHob->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
  GuidHob->Header.HobLength = (UINT16)GuidHobSize;
  GuidHob->Header.Reserved = 0;
  CopyGuid(&GuidHob->Name, &gUefiSerialPortInfoGuid);
  
  SblSerialInfo = (SERIAL_PORT_INFO *)(GuidHob + 1);
  SblSerialInfo->Revision = 1;
  SblSerialInfo->Reserved0[0] = 0;
  SblSerialInfo->Reserved0[1] = 0;
  SblSerialInfo->Reserved0[2] = 0;
  SblSerialInfo->Type = 1;  // IO mapped
  SblSerialInfo->BaseAddr = 0x3F8;
  SblSerialInfo->Baud = 115200;
  SblSerialInfo->RegWidth = 1;
  SblSerialInfo->InputHertz = 1843200;
  SblSerialInfo->UartPciAddr = 0;
  HobOffset += GuidHobSize;

  // Serial Port Info GUID HOB (Universal Payload format)
  GuidHobSize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO);
  GuidHob = (EFI_HOB_GUID_TYPE *)((UINTN)HobList + HobOffset);
  GuidHob->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
  GuidHob->Header.HobLength = (UINT16)GuidHobSize;
  GuidHob->Header.Reserved = 0;
  CopyGuid(&GuidHob->Name, &gUniversalPayloadSerialPortInfoGuid);
  
  SerialInfo = (UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO *)(GuidHob + 1);
  SerialInfo->Header.Revision = UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO_REVISION;
  SerialInfo->Header.Length = sizeof(UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO);
  SerialInfo->UseMmio = FALSE;
  SerialInfo->RegisterStride = 1;
  SerialInfo->BaudRate = 115200;
  SerialInfo->RegisterBase = 0x3F8;
  HobOffset += GuidHobSize;

  // ExtraData GUID HOB with uefi_fv entry (REQUIRED)
  UNIVERSAL_PAYLOAD_EXTRA_DATA *ExtraData;
  GuidHobSize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(UNIVERSAL_PAYLOAD_EXTRA_DATA) + sizeof(UNIVERSAL_PAYLOAD_EXTRA_DATA_ENTRY);
  
  GuidHob = (EFI_HOB_GUID_TYPE *)((UINTN)HobList + HobOffset);
  GuidHob->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
  GuidHob->Header.HobLength = (UINT16)GuidHobSize;
  GuidHob->Header.Reserved = 0;
  CopyGuid(&GuidHob->Name, &gUniversalPayloadExtraDataGuid);
  
  ExtraData = (UNIVERSAL_PAYLOAD_EXTRA_DATA *)(GuidHob + 1);
  ExtraData->Header.Revision = UNIVERSAL_PAYLOAD_EXTRA_DATA_REVISION;
  ExtraData->Header.Length = sizeof(UNIVERSAL_PAYLOAD_EXTRA_DATA) + sizeof(UNIVERSAL_PAYLOAD_EXTRA_DATA_ENTRY);
  ExtraData->Count = 1;
  CopyMem(ExtraData->Entry[0].Identifier, "uefi_fv", 8);
  ExtraData->Entry[0].Base = FvBase;  // FV starts at beginning of FD
  ExtraData->Entry[0].Size = FvSize;
  HobOffset += GuidHobSize;

  // SMBIOS Table GUID HOB
  UNIVERSAL_PAYLOAD_SMBIOS_TABLE *SmbiosHob;
  GuidHobSize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(UNIVERSAL_PAYLOAD_SMBIOS_TABLE);
  
  GuidHob = (EFI_HOB_GUID_TYPE *)((UINTN)HobList + HobOffset);
  GuidHob->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
  GuidHob->Header.HobLength = (UINT16)GuidHobSize;
  GuidHob->Header.Reserved = 0;
  CopyGuid(&GuidHob->Name, &gUniversalPayloadSmbiosTableGuid);
  
  SmbiosHob = (UNIVERSAL_PAYLOAD_SMBIOS_TABLE *)(GuidHob + 1);
  SmbiosHob->Header.Revision = UNIVERSAL_PAYLOAD_SMBIOS_TABLE_REVISION;
  SmbiosHob->Header.Length = sizeof(UNIVERSAL_PAYLOAD_SMBIOS_TABLE);
  SmbiosHob->SmBiosEntryPoint = SmbiosTable;
  HobOffset += GuidHobSize;

  // ACPI Table GUID HOB
  UNIVERSAL_PAYLOAD_ACPI_TABLE *AcpiHob;
  GuidHobSize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(UNIVERSAL_PAYLOAD_ACPI_TABLE);
  
  GuidHob = (EFI_HOB_GUID_TYPE *)((UINTN)HobList + HobOffset);
  GuidHob->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
  GuidHob->Header.HobLength = (UINT16)GuidHobSize;
  GuidHob->Header.Reserved = 0;
  CopyGuid(&GuidHob->Name, &gUniversalPayloadAcpiTableGuid);
  
  AcpiHob = (UNIVERSAL_PAYLOAD_ACPI_TABLE *)(GuidHob + 1);
  AcpiHob->Header.Revision = UNIVERSAL_PAYLOAD_ACPI_TABLE_REVISION;
  AcpiHob->Header.Length = sizeof(UNIVERSAL_PAYLOAD_ACPI_TABLE);
  AcpiHob->Rsdp = AcpiRsdp;
  HobOffset += GuidHobSize;

  // ACPI Board Info HOB - provides PCIe ECAM base for PCI config space access
  UINT64 EcamBase = 0;
  UINT64 EcamSize = 0;
  if (FindPcieEcamBase(AcpiRsdp, &EcamBase, &EcamSize)) {
    ACPI_BOARD_INFO *BoardInfo;
    GuidHobSize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(ACPI_BOARD_INFO);
    
    GuidHob = (EFI_HOB_GUID_TYPE *)((UINTN)HobList + HobOffset);
    GuidHob->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
    GuidHob->Header.HobLength = (UINT16)GuidHobSize;
    GuidHob->Header.Reserved = 0;
    CopyGuid(&GuidHob->Name, &gUefiAcpiBoardInfoGuid);
    
    BoardInfo = (ACPI_BOARD_INFO *)(GuidHob + 1);
    ZeroMem(BoardInfo, sizeof(ACPI_BOARD_INFO));
    BoardInfo->Revision = 1;
    BoardInfo->PcieBaseAddress = EcamBase;
    BoardInfo->PcieBaseSize = EcamSize;
    HobOffset += GuidHobSize;
  }

  // PCI Root Bridges HOB - signals that PCI resources are already assigned
  // This tells the payload to preserve existing BAR mappings, bridge windows, and bus master bits
  UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES *PciRootBridgesHob;
  GuidHobSize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES);
  
  GuidHob = (EFI_HOB_GUID_TYPE *)((UINTN)HobList + HobOffset);
  GuidHob->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
  GuidHob->Header.HobLength = (UINT16)GuidHobSize;
  GuidHob->Header.Reserved = 0;
  CopyGuid(&GuidHob->Name, &gUniversalPayloadPciRootBridgeInfoGuid);
  
  PciRootBridgesHob = (UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES *)(GuidHob + 1);
  PciRootBridgesHob->Header.Revision = UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES_REVISION;
  PciRootBridgesHob->Header.Length = sizeof(UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES);
  PciRootBridgesHob->ResourceAssigned = TRUE;  // Let payload allocate PCI resources
  PciRootBridgesHob->Count = 0;  // Let payload scan for root bridges
  HobOffset += GuidHobSize;

  // End of HOB list
  HobEnd = (EFI_HOB_GENERIC_HEADER *)((UINTN)HobList + HobOffset);
  HobEnd->HobType = EFI_HOB_TYPE_END_OF_HOB_LIST;
  HobEnd->HobLength = sizeof(EFI_HOB_GENERIC_HEADER);
  HobEnd->Reserved = 0;
  
  HandoffHob->EfiEndOfHobList = (EFI_PHYSICAL_ADDRESS)HobEnd;

  return HobList;
}

VOID *
FindFvInPayload (
  IN VOID *PayloadStart,
  IN UINTN PayloadSize
  )
{
  UINTN Offset;
  FV_HEADER *Fv;

  for (Offset = 0; Offset < PayloadSize - sizeof(FV_HEADER); Offset += 0x10) {
    Fv = (FV_HEADER *)((UINTN)PayloadStart + Offset);
    if (Fv->Signature == FV_SIGNATURE && Fv->FvLength > 0x1000 && Fv->FvLength < 0x10000000) {
      return (VOID *)Fv;
    }
  }
  return NULL;
}

EFI_STATUS
EFIAPI
ChainloadEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                Status;
  UINTN                     MapKey;
  UINTN                     DescriptorSize;
  UINT32                    DescriptorVersion;
  UINTN                     MemoryMapSize;
  EFI_MEMORY_DESCRIPTOR     *MemoryMap;
  PAYLOAD_ENTRY             PayloadEntry;
  EFI_PHYSICAL_ADDRESS      FvAddress;
  UINTN                     FvSize;
  VOID                      *HobList;
  EFI_PHYSICAL_ADDRESS      AcpiRsdp = 0;
  EFI_PHYSICAL_ADDRESS      SmbiosTable = 0;
  UINTN                     Index;

  Print(L"Chainload Application - embedded payload (%d bytes)\n", mPayloadSize);

  // Get ACPI RSDP and SMBIOS from UEFI system table
  for (Index = 0; Index < SystemTable->NumberOfTableEntries; Index++) {
    if (CompareGuid(&SystemTable->ConfigurationTable[Index].VendorGuid, &gEfiAcpiTableGuid)) {
      AcpiRsdp = (EFI_PHYSICAL_ADDRESS)(UINTN)SystemTable->ConfigurationTable[Index].VendorTable;
      Print(L"Found ACPI 2.0 RSDP at 0x%lx\n", AcpiRsdp);
    } else if (CompareGuid(&SystemTable->ConfigurationTable[Index].VendorGuid, &gEfiAcpi10TableGuid)) {
      if (AcpiRsdp == 0) {
        AcpiRsdp = (EFI_PHYSICAL_ADDRESS)(UINTN)SystemTable->ConfigurationTable[Index].VendorTable;
        Print(L"Found ACPI 1.0 RSDP at 0x%lx\n", AcpiRsdp);
      }
    } else if (CompareGuid(&SystemTable->ConfigurationTable[Index].VendorGuid, &gEfiSmbiosTableGuid) ||
               CompareGuid(&SystemTable->ConfigurationTable[Index].VendorGuid, &gEfiSmbios3TableGuid)) {
      SmbiosTable = (EFI_PHYSICAL_ADDRESS)(UINTN)SystemTable->ConfigurationTable[Index].VendorTable;
      Print(L"Found SMBIOS at 0x%lx\n", SmbiosTable);
    }
  }

  FvSize = mPayloadSize;

  // Allocate memory for payload
  FvAddress = 0xFFFFFFFF;
  Status = gBS->AllocatePages (
    AllocateMaxAddress,
    EfiBootServicesCode,
    EFI_SIZE_TO_PAGES(FvSize),
    &FvAddress
    );
  if (EFI_ERROR (Status)) {
    Print(L"Failed to allocate memory: %r\n", Status);
    gBS->Stall(3000000);
    return Status;
  }

  Print(L"Copying payload to 0x%lx\n", FvAddress);
  CopyMem ((VOID *)(UINTN)FvAddress, (VOID *)mPayloadData, FvSize);
  Print(L"First word after copy: 0x%08x (expected 0x%08x)\n", 
        *(UINT32 *)(UINTN)FvAddress, *(UINT32 *)mPayloadData);

  Print(L"Getting memory map...\n");
  MemoryMapSize = 0;
  Status = gBS->GetMemoryMap (&MemoryMapSize, NULL, &MapKey, &DescriptorSize, &DescriptorVersion);
  MemoryMapSize = MemoryMapSize + DescriptorSize * 100;
  MemoryMap = AllocatePool (MemoryMapSize);
  
  Status = gBS->GetMemoryMap (&MemoryMapSize, MemoryMap, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (EFI_ERROR (Status)) {
    Print(L"GetMemoryMap failed: %r\n", Status);
    gBS->Stall(3000000);
    return Status;
  }

  // Get GCD memory space map for MMIO regions
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR *GcdMemoryMap = NULL;
  UINTN GcdMemoryMapCount = 0;
  Status = gDS->GetMemorySpaceMap (&GcdMemoryMapCount, &GcdMemoryMap);
  if (EFI_ERROR (Status)) {
    Print(L"GetMemorySpaceMap failed: %r (continuing without MMIO HOBs)\n", Status);
    GcdMemoryMapCount = 0;
  } else {
    UINTN MmioCount = 0;
    for (UINTN i = 0; i < GcdMemoryMapCount; i++) {
      if (GcdMemoryMap[i].GcdMemoryType == EfiGcdMemoryTypeMemoryMappedIo) {
        MmioCount++;
      }
    }
    Print(L"GCD map: %d entries, %d MMIO\n", GcdMemoryMapCount, MmioCount);
  }

  Print(L"Building HOB list...\n");
  HobList = BuildSimpleHobList (FvAddress, FvSize, MemoryMap, MemoryMapSize, DescriptorSize, AcpiRsdp, SmbiosTable, GcdMemoryMap, GcdMemoryMapCount);
  if (HobList == NULL) {
    Print(L"Failed to build HOB list\n");
    gBS->Stall(3000000);
    return EFI_OUT_OF_RESOURCES;
  }

  if (GcdMemoryMap != NULL) {
    FreePool (GcdMemoryMap);
  }

  Print(L"HOB list at: 0x%lx\n", HobList);

  // Find entry point dynamically before ExitBootServices
  Print(L"First word of payload: 0x%08x\n", *(UINT32 *)(UINTN)FvAddress);
  UINT32 EntryPointOffset = FindPeEntryPoint ((VOID *)(UINTN)FvAddress);
  if (EntryPointOffset == (UINT32)-1) {
    Print(L"Failed to find payload entry point!\n");
    gBS->Stall(3000000);
    return EFI_NOT_FOUND;
  }
  Print(L"Payload entry point at offset: 0x%x\n", EntryPointOffset);

  // Get fresh memory map for ExitBootServices (HOB allocation changed it)
  Print(L"Getting fresh memory map for ExitBootServices...\n");
  FreePool (MemoryMap);
  MemoryMapSize = 0;
  gBS->GetMemoryMap (&MemoryMapSize, NULL, &MapKey, &DescriptorSize, &DescriptorVersion);
  MemoryMapSize = MemoryMapSize + DescriptorSize * 100;
  MemoryMap = AllocatePool (MemoryMapSize);
  Status = gBS->GetMemoryMap (&MemoryMapSize, MemoryMap, &MapKey, &DescriptorSize, &DescriptorVersion);
  if (EFI_ERROR (Status)) {
    Print(L"GetMemoryMap failed: %r\n", Status);
    gBS->Stall(3000000);
    return Status;
  }

  Print(L"Calling ExitBootServices...\n");
  
  // Try ExitBootServices with retry loop
  for (UINTN Retry = 0; Retry < 10; Retry++) {
    Status = gBS->ExitBootServices (ImageHandle, MapKey);
    if (!EFI_ERROR (Status)) {
      break;
    }
    
    // Get fresh memory map and try again
    Status = gBS->GetMemoryMap (&MemoryMapSize, MemoryMap, &MapKey, &DescriptorSize, &DescriptorVersion);
    if (EFI_ERROR (Status)) {
      if (Status == EFI_BUFFER_TOO_SMALL) {
        FreePool (MemoryMap);
        MemoryMapSize = MemoryMapSize + DescriptorSize * 100;
        MemoryMap = AllocatePool (MemoryMapSize);
        gBS->GetMemoryMap (&MemoryMapSize, MemoryMap, &MapKey, &DescriptorSize, &DescriptorVersion);
      }
    }
  }

  if (EFI_ERROR (Status)) {
    Print(L"ExitBootServices failed: %r\n", Status);
    gBS->Stall(3000000);
    return Status;
  }

  PayloadEntry = (PAYLOAD_ENTRY)(UINTN)(FvAddress + EntryPointOffset);

  // Jump to payload with new stack (defined in arch-specific assembly)
  JumpToPayload ((UINTN)HobList + 0x3F000, (UINTN)HobList, (UINTN)PayloadEntry);

  // Never reached
  CpuDeadLoop();
  return EFI_SUCCESS;
}
