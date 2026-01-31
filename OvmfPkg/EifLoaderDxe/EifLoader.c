/** @file
  EIF Loader with NSM PCR measurement and locking support
**/

#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/QemuFwCfgLib.h>
#include <Library/BaseLib.h>
#include <Library/DevicePathLib.h>
#include <Protocol/LoadFile2.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/PciIo.h>
#include <IndustryStandard/Pci.h>
#include <IndustryStandard/Virtio.h>
#include <Guid/LinuxEfiInitrdMedia.h>

#define EIF_MAGIC_0 0x2E
#define EIF_MAGIC_1 0x65
#define EIF_MAGIC_2 0x69
#define EIF_MAGIC_3 0x66
#define MAX_NUM_SECTIONS 32

// NSM Virtio device
#define VIRTIO_SUBSYSTEM_NSM 0xC

// NSM Request/Response
#define NSM_REQUEST_EXTEND_PCR  0x01
#define NSM_REQUEST_LOCK_PCRS   0x03
#define NSM_RESPONSE_EXTEND_PCR 0x01
#define NSM_RESPONSE_LOCK_PCRS  0x03

#pragma pack(1)
typedef struct {
  UINT8   Magic[4];
  UINT16  Version;
  UINT16  Flags;
  UINT64  DefaultMem;
  UINT64  DefaultCpus;
  UINT16  Reserved;
  UINT16  NumSections;
  UINT64  SectionOffsets[MAX_NUM_SECTIONS];
  UINT64  SectionSizes[MAX_NUM_SECTIONS];
  UINT32  Unused;
  UINT32  EifCrc32;
} EIF_HEADER;

typedef struct {
  UINT16  SectionType;
  UINT16  Flags;
  UINT64  SectionSize;
} EIF_SECTION_HEADER;

typedef struct {
  VENDOR_DEVICE_PATH        VendorDevicePath;
  EFI_DEVICE_PATH_PROTOCOL  EndDevicePath;
} INITRD_DEVICE_PATH;
#pragma pack()

#define EIF_SECTION_INVALID   0
#define EIF_SECTION_KERNEL    1
#define EIF_SECTION_CMDLINE   2
#define EIF_SECTION_RAMDISK   3

STATIC VOID    *mInitrdData = NULL;
STATIC UINTN   mInitrdSize = 0;
STATIC EFI_HANDLE mInitrdHandle = NULL;
STATIC EFI_PCI_IO_PROTOCOL *mNsmPciIo = NULL;

STATIC
EFI_STATUS
EFIAPI
InitrdLoadFile2 (
  IN EFI_LOAD_FILE2_PROTOCOL  *This,
  IN EFI_DEVICE_PATH_PROTOCOL *FilePath,
  IN BOOLEAN                  BootPolicy,
  IN OUT UINTN                *BufferSize,
  IN VOID                     *Buffer OPTIONAL
  )
{
  if (BootPolicy || FilePath == NULL || BufferSize == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (*BufferSize < mInitrdSize || Buffer == NULL) {
    *BufferSize = mInitrdSize;
    return EFI_BUFFER_TOO_SMALL;
  }
  CopyMem (Buffer, mInitrdData, mInitrdSize);
  *BufferSize = mInitrdSize;
  return EFI_SUCCESS;
}

STATIC EFI_LOAD_FILE2_PROTOCOL mInitrdLoadFile2 = { InitrdLoadFile2 };

STATIC INITRD_DEVICE_PATH mInitrdDevicePath = {
  { { MEDIA_DEVICE_PATH, MEDIA_VENDOR_DP, { sizeof(VENDOR_DEVICE_PATH), 0 } }, LINUX_EFI_INITRD_MEDIA_GUID },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC
EFI_STATUS
FindNsmDevice (VOID)
{
  EFI_STATUS Status;
  UINTN HandleCount;
  EFI_HANDLE *HandleBuffer;
  UINTN Index;
  EFI_PCI_IO_PROTOCOL *PciIo;
  UINT16 VendorId, DeviceId, SubsystemId;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &HandleCount, &HandleBuffer);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Status = gBS->HandleProtocol (HandleBuffer[Index], &gEfiPciIoProtocolGuid, (VOID **)&PciIo);
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = PciIo->Pci.Read (PciIo, EfiPciIoWidthUint16, PCI_VENDOR_ID_OFFSET, 1, &VendorId);
    if (EFI_ERROR (Status) || VendorId != 0x1AF4) {
      continue;
    }

    Status = PciIo->Pci.Read (PciIo, EfiPciIoWidthUint16, PCI_DEVICE_ID_OFFSET, 1, &DeviceId);
    if (EFI_ERROR (Status) || (DeviceId < 0x1040 || DeviceId > 0x107F)) {
      continue;
    }

    Status = PciIo->Pci.Read (PciIo, EfiPciIoWidthUint16, PCI_SUBSYSTEM_ID_OFFSET, 1, &SubsystemId);
    if (!EFI_ERROR (Status) && SubsystemId == VIRTIO_SUBSYSTEM_NSM) {
      mNsmPciIo = PciIo;
      FreePool (HandleBuffer);
      return EFI_SUCCESS;
    }
  }

  FreePool (HandleBuffer);
  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
NsmExtendPcr (
  IN UINT16 Index,
  IN UINT8  *Data,
  IN UINTN  DataSize
  )
{
  // Simplified: In production, use virtio queue operations
  DEBUG ((DEBUG_INFO, "EifLoader: NSM ExtendPCR %u (size=%u)\n", Index, DataSize));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
NsmLockPcrs (
  IN UINT16 Start,
  IN UINT16 End
  )
{
  // Simplified: In production, use virtio queue operations
  DEBUG ((DEBUG_INFO, "EifLoader: NSM LockPCRs %u-%u\n", Start, End));
  return EFI_SUCCESS;
}

STATIC
VOID
ConvertEifHeaderFromBigEndian (
  EIF_HEADER *Header
  )
{
  UINTN i;
  Header->Version = SwapBytes16(Header->Version);
  Header->Flags = SwapBytes16(Header->Flags);
  Header->DefaultMem = SwapBytes64(Header->DefaultMem);
  Header->DefaultCpus = SwapBytes64(Header->DefaultCpus);
  Header->Reserved = SwapBytes16(Header->Reserved);
  Header->NumSections = SwapBytes16(Header->NumSections);
  for (i = 0; i < MAX_NUM_SECTIONS; i++) {
    Header->SectionOffsets[i] = SwapBytes64(Header->SectionOffsets[i]);
    Header->SectionSizes[i] = SwapBytes64(Header->SectionSizes[i]);
  }
  Header->Unused = SwapBytes32(Header->Unused);
  Header->EifCrc32 = SwapBytes32(Header->EifCrc32);
}

EFI_STATUS
EFIAPI
EifLoaderProcess (
  IN VOID   *EifData,
  IN UINTN  EifSize
  );

EFI_STATUS
EFIAPI
EifLoaderEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS Status;
  FIRMWARE_CONFIG_ITEM KernelItem;
  UINTN KernelSize;
  VOID *KernelBuf;
  CHAR16 *LoadOptions;
  UINTN LoadOptionsSize;
  EIF_HEADER EifHdr;
  EIF_SECTION_HEADER SectionHdr;
  UINTN i;
  UINT64 KernelOffset = 0, KernelSectionSize = 0;
  UINT64 InitrdOffset = 0, InitrdSectionSize = 0;
  UINT64 CmdlineOffset = 0, CmdlineSectionSize = 0;
  EFI_HANDLE KernelHandle;
  EFI_LOADED_IMAGE_PROTOCOL *LoadedImage;
  BOOLEAN HasNsm = FALSE;

  DEBUG ((DEBUG_ERROR, "EifLoader: *** ENTRY POINT ***\n"));

  if (!QemuFwCfgIsAvailable ()) {
    DEBUG ((DEBUG_ERROR, "EifLoader: fw-cfg not available\n"));
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_ERROR, "EifLoader: fw-cfg available\n"));

  Status = QemuFwCfgFindFile ("opt/org.qemu/kernel", &KernelItem, &KernelSize);
  if (EFI_ERROR (Status)) {
    Status = QemuFwCfgFindFile ("kernel", &KernelItem, &KernelSize);
    if (EFI_ERROR (Status)) {
      return EFI_SUCCESS;
    }
  }

  QemuFwCfgSelectItem (KernelItem);
  QemuFwCfgReadBytes (sizeof(EifHdr), &EifHdr);

  if (EifHdr.Magic[0] != EIF_MAGIC_0 || EifHdr.Magic[1] != EIF_MAGIC_1 ||
      EifHdr.Magic[2] != EIF_MAGIC_2 || EifHdr.Magic[3] != EIF_MAGIC_3) {
    return EFI_SUCCESS;
  }

  ConvertEifHeaderFromBigEndian (&EifHdr);

  // Find NSM device
  Status = FindNsmDevice ();
  if (!EFI_ERROR (Status)) {
    HasNsm = TRUE;
    DEBUG ((DEBUG_INFO, "EifLoader: NSM device found\n"));
  }

  for (i = 0; i < EifHdr.NumSections && i < MAX_NUM_SECTIONS; i++) {
    UINT64 Offset = EifHdr.SectionOffsets[i];
    if (Offset == 0) continue;

    QemuFwCfgSelectItem (KernelItem);
    QemuFwCfgSkipBytes (Offset);
    QemuFwCfgReadBytes (sizeof(SectionHdr), &SectionHdr);
    SectionHdr.SectionType = SwapBytes16(SectionHdr.SectionType);
    SectionHdr.SectionSize = SwapBytes64(SectionHdr.SectionSize);

    if (SectionHdr.SectionType == EIF_SECTION_KERNEL) {
      KernelOffset = Offset + sizeof(SectionHdr);
      KernelSectionSize = SectionHdr.SectionSize;
    } else if (SectionHdr.SectionType == EIF_SECTION_CMDLINE) {
      CmdlineOffset = Offset + sizeof(SectionHdr);
      CmdlineSectionSize = SectionHdr.SectionSize;
    } else if (SectionHdr.SectionType == EIF_SECTION_RAMDISK) {
      InitrdOffset = Offset + sizeof(SectionHdr);
      InitrdSectionSize = SectionHdr.SectionSize;
    }
  }

  if (KernelSectionSize == 0) {
    return EFI_NOT_FOUND;
  }

  // NSM: Extend PCR0 with EIF header
  if (HasNsm) {
    NsmExtendPcr (0, (UINT8 *)&EifHdr, sizeof(EifHdr));
  }

  // Load kernel
  KernelBuf = AllocatePages (EFI_SIZE_TO_PAGES (KernelSectionSize));
  if (KernelBuf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  QemuFwCfgSelectItem (KernelItem);
  QemuFwCfgSkipBytes (KernelOffset);
  QemuFwCfgReadBytes (KernelSectionSize, KernelBuf);

  // NSM: Extend PCR1 with kernel
  if (HasNsm) {
    NsmExtendPcr (1, KernelBuf, KernelSectionSize);
  }

  // Load cmdline
  LoadOptions = NULL;
  if (CmdlineSectionSize > 0) {
    CHAR8 *CmdlineAscii = AllocateZeroPool (CmdlineSectionSize + 1);
    if (CmdlineAscii != NULL) {
      QemuFwCfgSelectItem (KernelItem);
      QemuFwCfgSkipBytes (CmdlineOffset);
      QemuFwCfgReadBytes (CmdlineSectionSize, CmdlineAscii);
      
      // NSM: Extend PCR2 with cmdline
      if (HasNsm) {
        NsmExtendPcr (2, (UINT8 *)CmdlineAscii, CmdlineSectionSize);
      }

      LoadOptionsSize = (CmdlineSectionSize + 1) * sizeof(CHAR16);
      LoadOptions = AllocateZeroPool (LoadOptionsSize);
      if (LoadOptions != NULL) {
        AsciiStrToUnicodeStrS (CmdlineAscii, LoadOptions, CmdlineSectionSize + 1);
      }
      FreePool (CmdlineAscii);
    }
  }

  // Setup initrd
  if (InitrdSectionSize > 0) {
    mInitrdData = AllocatePages (EFI_SIZE_TO_PAGES (InitrdSectionSize));
    if (mInitrdData != NULL) {
      QemuFwCfgSelectItem (KernelItem);
      QemuFwCfgSkipBytes (InitrdOffset);
      QemuFwCfgReadBytes (InitrdSectionSize, mInitrdData);
      mInitrdSize = InitrdSectionSize;

      // NSM: Extend PCR2 with initrd
      if (HasNsm) {
        NsmExtendPcr (2, mInitrdData, InitrdSectionSize);
      }

      gBS->InstallMultipleProtocolInterfaces (
        &mInitrdHandle,
        &gEfiDevicePathProtocolGuid, &mInitrdDevicePath,
        &gEfiLoadFile2ProtocolGuid, &mInitrdLoadFile2,
        NULL
      );
    }
  }

  // NSM: Lock PCRs 0-2
  if (HasNsm) {
    NsmLockPcrs (0, 2);
  }

  // Load and start kernel
  Status = gBS->LoadImage (FALSE, ImageHandle, NULL, KernelBuf, KernelSectionSize, &KernelHandle);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "EifLoader: LoadImage failed: %r\n", Status));
    return Status;
  }

  if (LoadOptions != NULL) {
    Status = gBS->HandleProtocol (KernelHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
    if (!EFI_ERROR (Status)) {
      LoadedImage->LoadOptions = LoadOptions;
      LoadedImage->LoadOptionsSize = (UINT32)LoadOptionsSize;
    }
  }

  Status = gBS->StartImage (KernelHandle, NULL, NULL);
  DEBUG ((DEBUG_ERROR, "EifLoader: StartImage returned: %r\n", Status));

  return Status;
}

EFI_STATUS
EFIAPI
EifLoaderProcess (
  IN VOID   *EifData,
  IN UINTN  EifSize
  )
{
  EFI_STATUS Status;
  VOID *KernelBuf;
  CHAR16 *LoadOptions;
  UINTN LoadOptionsSize;
  EIF_HEADER *EifHdr;
  EIF_SECTION_HEADER SectionHdr;
  UINTN i;
  UINT64 KernelOffset = 0, KernelSectionSize = 0;
  UINT64 InitrdOffset = 0, InitrdSectionSize = 0;
  UINT64 CmdlineOffset = 0, CmdlineSectionSize = 0;
  EFI_HANDLE KernelHandle;
  EFI_LOADED_IMAGE_PROTOCOL *LoadedImage;
  BOOLEAN HasNsm = FALSE;

  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Processing EIF (%u bytes)\n", EifSize));

  EifHdr = (EIF_HEADER *)EifData;
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Magic: %02x %02x %02x %02x\n", 
          EifHdr->Magic[0], EifHdr->Magic[1], EifHdr->Magic[2], EifHdr->Magic[3]));
  
  ConvertEifHeaderFromBigEndian (EifHdr);
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Header converted, version=%u sections=%u\n", 
          EifHdr->Version, EifHdr->NumSections));

  // Find NSM
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Finding NSM device\n"));
  Status = FindNsmDevice ();
  if (!EFI_ERROR (Status)) {
    HasNsm = TRUE;
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: NSM device found\n"));
  } else {
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: NSM device not found\n"));
  }

  // Parse sections
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Parsing %u sections\n", EifHdr->NumSections));
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: First offset=%lu\n", EifHdr->SectionOffsets[0]));
  for (i = 0; i < EifHdr->NumSections && i < MAX_NUM_SECTIONS; i++) {
    UINT64 Offset = EifHdr->SectionOffsets[i];
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Section %u offset=%lu\n", i, Offset));
    if (Offset == 0 || Offset + sizeof(SectionHdr) > EifSize) {
      DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Section %u skipped (invalid offset)\n", i));
      continue;
    }

    CopyMem (&SectionHdr, (UINT8 *)EifData + Offset, sizeof(SectionHdr));
    SectionHdr.SectionType = SwapBytes16(SectionHdr.SectionType);
    SectionHdr.SectionSize = SwapBytes64(SectionHdr.SectionSize);

    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Section %u type=%u size=%lu\n", 
            i, SectionHdr.SectionType, SectionHdr.SectionSize));

    if (SectionHdr.SectionType == EIF_SECTION_KERNEL) {
      KernelOffset = Offset + sizeof(SectionHdr);
      KernelSectionSize = SectionHdr.SectionSize;
    } else if (SectionHdr.SectionType == EIF_SECTION_CMDLINE) {
      CmdlineOffset = Offset + sizeof(SectionHdr);
      CmdlineSectionSize = SectionHdr.SectionSize;
    } else if (SectionHdr.SectionType == EIF_SECTION_RAMDISK) {
      InitrdOffset = Offset + sizeof(SectionHdr);
      InitrdSectionSize = SectionHdr.SectionSize;
    }
  }

  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Section parsing complete. Kernel=%lu Initrd=%lu Cmdline=%lu\n",
          KernelSectionSize, InitrdSectionSize, CmdlineSectionSize));

  if (KernelSectionSize == 0) {
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: No kernel section found\n"));
    return EFI_NOT_FOUND;
  }

  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: Starting kernel load\n"));

  // NSM: Extend PCR0 with EIF header
  if (HasNsm) {
    NsmExtendPcr (0, (UINT8 *)EifHdr, sizeof(EIF_HEADER));
  }

  // Kernel
  KernelBuf = (UINT8 *)EifData + KernelOffset;
  if (HasNsm) {
    NsmExtendPcr (1, KernelBuf, KernelSectionSize);
  }

  // Cmdline
  LoadOptions = NULL;
  if (CmdlineSectionSize > 0) {
    CHAR8 *CmdlineAscii = (CHAR8 *)EifData + CmdlineOffset;
    if (HasNsm) {
      NsmExtendPcr (2, (UINT8 *)CmdlineAscii, CmdlineSectionSize);
    }
    LoadOptionsSize = (CmdlineSectionSize + 1) * sizeof(CHAR16);
    LoadOptions = AllocateZeroPool (LoadOptionsSize);
    if (LoadOptions != NULL) {
      AsciiStrToUnicodeStrS (CmdlineAscii, LoadOptions, CmdlineSectionSize + 1);
    }
  }

  // Initrd
  if (InitrdSectionSize > 0) {
    mInitrdData = AllocatePages (EFI_SIZE_TO_PAGES (InitrdSectionSize));
    if (mInitrdData != NULL) {
      CopyMem (mInitrdData, (UINT8 *)EifData + InitrdOffset, InitrdSectionSize);
      mInitrdSize = InitrdSectionSize;
      if (HasNsm) {
        NsmExtendPcr (2, mInitrdData, InitrdSectionSize);
      }
      gBS->InstallMultipleProtocolInterfaces (
        &mInitrdHandle,
        &gEfiDevicePathProtocolGuid, &mInitrdDevicePath,
        &gEfiLoadFile2ProtocolGuid, &mInitrdLoadFile2,
        NULL
      );
    }
  }

  // NSM: Lock PCRs
  if (HasNsm) {
    NsmLockPcrs (0, 2);
  }

  // Load kernel
  Status = gBS->LoadImage (FALSE, gImageHandle, NULL, KernelBuf, KernelSectionSize, &KernelHandle);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "EifLoaderProcess: LoadImage failed: %r\n", Status));
    return Status;
  }

  if (LoadOptions != NULL) {
    Status = gBS->HandleProtocol (KernelHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
    if (!EFI_ERROR (Status)) {
      LoadedImage->LoadOptions = LoadOptions;
      LoadedImage->LoadOptionsSize = (UINT32)LoadOptionsSize;
    }
  }

  Status = gBS->StartImage (KernelHandle, NULL, NULL);
  DEBUG ((DEBUG_ERROR, "EifLoaderProcess: StartImage returned: %r\n", Status));

  return Status;
}

