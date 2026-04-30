/** @file
 * BIOS Chainloader: GRUB/Multiboot2 frontend for a Universal Payload.
 *
 * start.S hands control here running in 64-bit long mode with an identity-
 * mapped 0..4 GiB.  First argument (edi) is the Multiboot2 magic value
 * (0x36d76289); second (esi) is the physical address of the Multiboot2
 * information block GRUB built for us.
 *
 * Layout & flow:
 *   1. Parse the Multiboot2 info block.  We need:
 *        - MULTIBOOT_TAG_TYPE_MODULE          -> payload FD location/size
 *        - MULTIBOOT_TAG_TYPE_MMAP            -> E820-style memory map
 *        - MULTIBOOT_TAG_TYPE_ACPI_NEW/OLD    -> ACPI RSDP (optional)
 *   2. Fall back to a firmware RSDP scan (0xE0000..0xFFFFF).
 *   3. Scan 0xF0000..0xFFFFF for SMBIOS 2.x / 3.x entry points.
 *   4. Copy the payload FD to a reserved region (prefer 0x00800000).
 *   5. Build the HOB list the UniversalPayload entry point expects
 *      (matches ChainloadApp.c format).
 *   6. Jump to the payload's PE/COFF entry point with
 *        rcx = HobList, rsp = HobList + 0x3F000 (aligned, shadow space).
 *
 *  NO UEFI services, NO PI library.  This runs bare-metal.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stdint.h>
#include <stddef.h>

/* ---------------------------------------------------------------------- */
/*  Minimal PI/HOB type re-declarations                                   */
/* ---------------------------------------------------------------------- */

typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef int32_t  INT32;
typedef uint8_t  BOOLEAN;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef UINT64   EFI_RESOURCE_ATTRIBUTE_TYPE;
typedef UINT32   EFI_RESOURCE_TYPE;
typedef UINT32   EFI_BOOT_MODE;

typedef struct {
    UINT32 Data1;
    UINT16 Data2;
    UINT16 Data3;
    UINT8  Data4[8];
} EFI_GUID;

#define TRUE  1
#define FALSE 0

/* PiHob.h */
#define EFI_HOB_TYPE_HANDOFF             0x0001
#define EFI_HOB_TYPE_RESOURCE_DESCRIPTOR 0x0003
#define EFI_HOB_TYPE_GUID_EXTENSION      0x0004
#define EFI_HOB_TYPE_CPU                 0x0006
#define EFI_HOB_TYPE_END_OF_HOB_LIST     0xFFFF

#define EFI_HOB_HANDOFF_TABLE_VERSION    0x0009
#define BOOT_WITH_FULL_CONFIGURATION     0x00

#define EFI_RESOURCE_SYSTEM_MEMORY       0x00000000
#define EFI_RESOURCE_MEMORY_MAPPED_IO    0x00000001
#define EFI_RESOURCE_MEMORY_RESERVED     0x00000005

#define EFI_RESOURCE_ATTRIBUTE_PRESENT               0x00000001
#define EFI_RESOURCE_ATTRIBUTE_INITIALIZED           0x00000002
#define EFI_RESOURCE_ATTRIBUTE_TESTED                0x00000004
#define EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE           0x00000400
#define EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE  0x00002000

typedef struct {
    UINT16 HobType;
    UINT16 HobLength;
    UINT32 Reserved;
} EFI_HOB_GENERIC_HEADER;

typedef struct {
    EFI_HOB_GENERIC_HEADER  Header;
    UINT32                  Version;
    EFI_BOOT_MODE           BootMode;
    EFI_PHYSICAL_ADDRESS    EfiMemoryTop;
    EFI_PHYSICAL_ADDRESS    EfiMemoryBottom;
    EFI_PHYSICAL_ADDRESS    EfiFreeMemoryTop;
    EFI_PHYSICAL_ADDRESS    EfiFreeMemoryBottom;
    EFI_PHYSICAL_ADDRESS    EfiEndOfHobList;
} EFI_HOB_HANDOFF_INFO_TABLE;

typedef struct {
    EFI_HOB_GENERIC_HEADER      Header;
    EFI_GUID                    Owner;
    EFI_RESOURCE_TYPE           ResourceType;
    EFI_RESOURCE_ATTRIBUTE_TYPE ResourceAttribute;
    EFI_PHYSICAL_ADDRESS        PhysicalStart;
    UINT64                      ResourceLength;
} EFI_HOB_RESOURCE_DESCRIPTOR;

typedef struct {
    EFI_HOB_GENERIC_HEADER Header;
    UINT8                  SizeOfMemorySpace;
    UINT8                  SizeOfIoSpace;
    UINT8                  Reserved[6];
} EFI_HOB_CPU;

typedef struct {
    EFI_HOB_GENERIC_HEADER Header;
    EFI_GUID               Name;
} EFI_HOB_GUID_TYPE;

/* GUIDs from the existing UefiPayloadPkg.dec / MdeModulePkg.dec */
static const EFI_GUID gLoaderMemoryMapInfoGuid = {
    0xa1ff7424, 0x7a1a, 0x478e, {0xa9,0xe4,0x92,0xf3,0x57,0xd1,0x28,0x32}};
static const EFI_GUID gUefiSerialPortInfoGuid  = {
    0x6c6872fe, 0x56a9, 0x4403, {0xbb,0x98,0x95,0x8d,0x62,0xde,0x87,0xf1}};
static const EFI_GUID gUefiAcpiBoardInfoGuid   = {
    0x0ad3d31b, 0xb3d8, 0x4506, {0xae,0x71,0x2e,0xf1,0x10,0x06,0xd9,0x0f}};
static const EFI_GUID gUniversalPayloadSerialPortInfoGuid = {
    0xaa7e190d, 0xbe21, 0x4409, {0x8e,0x67,0xa2,0xcd,0x0f,0x61,0xe1,0x70}};
static const EFI_GUID gUniversalPayloadExtraDataGuid = {
    0x15a5baf6, 0x1c91, 0x467d, {0x9d,0xfb,0x31,0x9d,0x17,0x8d,0x4b,0xb4}};
static const EFI_GUID gUniversalPayloadSmbiosTableGuid = {
    0x590a0d26, 0x06e5, 0x4d20, {0x8a,0x82,0x59,0xea,0x1b,0x34,0x98,0x2d}};
static const EFI_GUID gUniversalPayloadAcpiTableGuid = {
    0x9f9a9506, 0x5597, 0x4515, {0xba,0xb6,0x8b,0xcd,0xe7,0x84,0xba,0x87}};
static const EFI_GUID gUniversalPayloadPciRootBridgeInfoGuid = {
    0xec4ebacb, 0x2638, 0x416e, {0xbe,0x80,0xe5,0xfa,0x4b,0x51,0x19,0x01}};

/* SBL memory map entry / info */
#pragma pack(1)
typedef struct {
    UINT64 Base;
    UINT64 Size;
    UINT8  Type;
    UINT8  Flag;
    UINT8  Reserved[6];
} MEMORY_MAP_ENTRY;

typedef struct {
    UINT8            Revision;
    UINT8            Reserved0[3];
    UINT32           Count;
    MEMORY_MAP_ENTRY Entry[0];
} MEMORY_MAP_INFO;

typedef struct {
    UINT8  Revision;
    UINT8  Reserved0[3];
    UINT32 Type;
    UINT32 BaseAddr;
    UINT32 Baud;
    UINT32 RegWidth;
    UINT32 InputHertz;
    UINT32 UartPciAddr;
} SBL_SERIAL_PORT_INFO;

typedef struct {
    UINT8  Revision;
    UINT8  Reserved;
    UINT16 Length;
} UNIVERSAL_PAYLOAD_GENERIC_HEADER;

typedef struct {
    UNIVERSAL_PAYLOAD_GENERIC_HEADER Header;
    BOOLEAN                          UseMmio;
    UINT8                            RegisterStride;
    UINT32                           BaudRate;
    EFI_PHYSICAL_ADDRESS             RegisterBase;
} UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO;

typedef struct {
    UINT8  Identifier[16];
    UINT64 Base;
    UINT64 Size;
} UNIVERSAL_PAYLOAD_EXTRA_DATA_ENTRY;

typedef struct {
    UNIVERSAL_PAYLOAD_GENERIC_HEADER    Header;
    UINT32                              Count;
    UNIVERSAL_PAYLOAD_EXTRA_DATA_ENTRY  Entry[0];
} UNIVERSAL_PAYLOAD_EXTRA_DATA;

typedef struct {
    UNIVERSAL_PAYLOAD_GENERIC_HEADER Header;
    UINT64                           SmBiosEntryPoint;
} UNIVERSAL_PAYLOAD_SMBIOS_TABLE;

typedef struct {
    UNIVERSAL_PAYLOAD_GENERIC_HEADER Header;
    UINT64                           Rsdp;
} UNIVERSAL_PAYLOAD_ACPI_TABLE;

typedef struct {
    UINT8     Revision;
    UINT8     Reserved0[2];
    UINT8     ResetValue;
    UINT64    PmEvtBase;
    UINT64    PmGpeEnBase;
    UINT64    PmCtrlRegBase;
    UINT64    PmTimerRegBase;
    UINT64    ResetRegAddress;
    UINT64    PcieBaseAddress;
    UINT64    PcieBaseSize;
} ACPI_BOARD_INFO;

typedef struct {
    UINT64    Base;
    UINT64    Limit;
    UINT64    Translation;
} UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGE_APERTURE;

typedef struct {
    UINT32                                      Segment;
    UINT64                                      Supports;
    UINT64                                      Attributes;
    BOOLEAN                                     DmaAbove4G;
    BOOLEAN                                     NoExtendedConfigSpace;
    UINT64                                      AllocationAttributes;
    UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGE_APERTURE  Bus;
    UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGE_APERTURE  Io;
    UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGE_APERTURE  Mem;
    UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGE_APERTURE  MemAbove4G;
    UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGE_APERTURE  PMem;
    UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGE_APERTURE  PMemAbove4G;
    UINT32                                      HID;
    UINT32                                      UID;
} UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGE;

typedef struct {
    UNIVERSAL_PAYLOAD_GENERIC_HEADER Header;
    BOOLEAN                          ResourceAssigned;
    UINT8                            Count;
    /* zero-length root bridge array follows */
} UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES;
#pragma pack()

/* ---------------------------------------------------------------------- */
/*  Multiboot 2 structures                                                */
/* ---------------------------------------------------------------------- */
#define MULTIBOOT2_BOOTLOADER_MAGIC 0x36d76289

#define MB_TAG_END             0
#define MB_TAG_MODULE          3
#define MB_TAG_MMAP            6
#define MB_TAG_ACPI_OLD        14
#define MB_TAG_ACPI_NEW        15

#pragma pack(1)
typedef struct {
    UINT32 total_size;
    UINT32 reserved;
} mb2_info_header;

typedef struct {
    UINT32 type;
    UINT32 size;
} mb2_tag;

typedef struct {
    UINT32 type;      /* 3 */
    UINT32 size;
    UINT32 mod_start;
    UINT32 mod_end;
    /* char  cmdline[]; */
} mb2_tag_module;

typedef struct {
    UINT32 type;      /* 6 */
    UINT32 size;
    UINT32 entry_size;
    UINT32 entry_version;
    /* mb2_mmap_entry entries[]; */
} mb2_tag_mmap;

typedef struct {
    UINT64 base_addr;
    UINT64 length;
    UINT32 type;      /* 1 avail, 2 reserved, 3 acpi, 4 nvs, 5 badram */
    UINT32 zero;
} mb2_mmap_entry;

typedef struct {
    UINT32 type;      /* 14 or 15 */
    UINT32 size;
    UINT8  rsdp[0];
} mb2_tag_acpi;
#pragma pack()

/* ---------------------------------------------------------------------- */
/*  Serial debug support                                                   */
/*                                                                         */
/*  Runtime-selectable between:                                            */
/*    - legacy 16550 at I/O port 0x3F8 (QEMU BIOS, EC2 virt)              */
/*    - MMIO 16550 compatible UART in a PCIe config BAR (EC2 bare metal)  */
/*                                                                         */
/*  On EC2 bare metal the 0x3F8 legacy UART is wired to the BMC (not      */
/*  visible to customers).  The customer-visible serial console is a       */
/*  PCIe device 1D0F:8250 (Amazon) with a 16550A behind an MMIO BAR0,     */
/*  typical BAR value 0xA1F00000.  Register stride is 1 byte.              */
/* ---------------------------------------------------------------------- */
static inline void outb(UINT16 port, UINT8 val) {
    __asm__ volatile ("outb %0,%1" : : "a"(val), "Nd"(port));
}
static inline UINT8 inb(UINT16 port) {
    UINT8 v;
    __asm__ volatile ("inb %1,%0" : "=a"(v) : "Nd"(port));
    return v;
}

/* PCI CF8/CFC access (no dependency on libraries) */
static inline UINT32 cf8_read32(UINT8 bus, UINT8 dev, UINT8 fun, UINT8 reg) {
    UINT32 addr = 0x80000000U | ((UINT32)bus << 16) |
                  ((UINT32)(dev & 0x1F) << 11) |
                  ((UINT32)(fun & 7) << 8) |
                  (reg & 0xFC);
    __asm__ volatile ("outl %0, %1" : : "a"(addr), "Nd"((UINT16)0xCF8));
    UINT32 val;
    __asm__ volatile ("inl %1, %0"  : "=a"(val) : "Nd"((UINT16)0xCFC));
    return val;
}
static inline void cf8_write32(UINT8 bus, UINT8 dev, UINT8 fun, UINT8 reg, UINT32 val) {
    UINT32 addr = 0x80000000U | ((UINT32)bus << 16) |
                  ((UINT32)(dev & 0x1F) << 11) |
                  ((UINT32)(fun & 7) << 8) |
                  (reg & 0xFC);
    __asm__ volatile ("outl %0, %1" : : "a"(addr), "Nd"((UINT16)0xCF8));
    __asm__ volatile ("outl %0, %1" : : "a"(val),  "Nd"((UINT16)0xCFC));
}

#define COM1_IO_BASE 0x3F8

/* Runtime serial backend */
static BOOLEAN g_ser_mmio = FALSE;
static volatile UINT8 *g_ser_mmio_base = NULL;
static UINT8  g_ser_stride = 1;

static inline UINT8 ser_rd(UINT8 off) {
    if (g_ser_mmio) {
        return g_ser_mmio_base[off * g_ser_stride];
    }
    return inb(COM1_IO_BASE + off);
}
static inline void ser_wr(UINT8 off, UINT8 val) {
    if (g_ser_mmio) {
        g_ser_mmio_base[off * g_ser_stride] = val;
    } else {
        outb(COM1_IO_BASE + off, val);
    }
}

/* Scan PCI via CF8/CFC for the EC2 metal PCIe UART (1D0F:8250) or any
 * device with class 0x070002 or 0x070003 (16450/16550 compatible). */
static BOOLEAN detect_pcie_uart(UINT64 *bar_out, UINT8 *stride_out) {
    for (UINT32 bus = 0; bus <= 0xFF; bus++) {
        for (UINT32 dev = 0; dev < 32; dev++) {
            UINT32 vid = cf8_read32((UINT8)bus, (UINT8)dev, 0, 0);
            if ((vid & 0xFFFF) == 0xFFFF) continue;

            UINT32 nfuncs = 1;
            UINT32 hdr = cf8_read32((UINT8)bus, (UINT8)dev, 0, 0x0C);
            if (hdr & 0x00800000) nfuncs = 8;   /* multi-function */

            for (UINT32 fn = 0; fn < nfuncs; fn++) {
                UINT32 idv = cf8_read32((UINT8)bus, (UINT8)dev, (UINT8)fn, 0);
                if ((idv & 0xFFFF) == 0xFFFF) continue;
                UINT32 cls = cf8_read32((UINT8)bus, (UINT8)dev, (UINT8)fn, 8);
                UINT32 class_code = (cls >> 8);   /* class:24 | subclass:16 | prog-if:8 */
                UINT16 vendor = (UINT16)(idv & 0xFFFF);
                UINT16 device = (UINT16)(idv >> 16);

                BOOLEAN is_uart = FALSE;
                /* Amazon Nitro serial console */
                if (vendor == 0x1D0F && device == 0x8250) is_uart = TRUE;
                /* Generic 16550-compat:  class=0x07 (comm) subclass=0x00 (serial)
                 * prog-if 0x01 (16450), 0x02 (16550), 0x03 (16650) etc. */
                if (((class_code >> 16) & 0xFF) == 0x07 &&
                    ((class_code >>  8) & 0xFF) == 0x00) is_uart = TRUE;
                if (!is_uart) continue;

                UINT32 bar0 = cf8_read32((UINT8)bus, (UINT8)dev, (UINT8)fn, 0x10);
                if (bar0 == 0 || (bar0 & 1) != 0) continue;   /* need MMIO */
                UINT64 bar = bar0 & ~0xFULL;
                /* Enable memory decode + bus master */
                UINT32 cmd = cf8_read32((UINT8)bus, (UINT8)dev, (UINT8)fn, 4);
                cf8_write32((UINT8)bus, (UINT8)dev, (UINT8)fn, 4, cmd | 0x06);

                *bar_out = bar;
                *stride_out = 1;
                return TRUE;
            }
        }
    }
    return FALSE;
}

static void serial_init(void) {
    UINT64 mmio_bar = 0;
    UINT8  stride = 1;
    if (detect_pcie_uart(&mmio_bar, &stride)) {
        g_ser_mmio = TRUE;
        g_ser_mmio_base = (volatile UINT8 *)mmio_bar;
        g_ser_stride = stride;
    } else {
        g_ser_mmio = FALSE;
    }

    /* Init 16550: 115200 8N1, FIFO */
    ser_wr(1, 0x00);      /* IER off */
    ser_wr(3, 0x80);      /* DLAB */
    ser_wr(0, 0x01);      /* DLL = 1 -> 115200 */
    ser_wr(1, 0x00);      /* DLH = 0 */
    ser_wr(3, 0x03);      /* 8N1 */
    ser_wr(2, 0xC7);      /* FIFO on, 14-byte trigger */
    ser_wr(4, 0x0B);      /* DTR|RTS|OUT2 */
}

static void serial_putc(char c) {
    if (c == '\n') {
        while ((ser_rd(5) & 0x20) == 0) {}
        ser_wr(0, '\r');
    }
    while ((ser_rd(5) & 0x20) == 0) {}
    ser_wr(0, (UINT8)c);
}

static void serial_puts(const char *s) {
    while (*s) serial_putc(*s++);
}

static void serial_put_hex64(UINT64 v) {
    static const char *hex = "0123456789abcdef";
    char buf[19];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 16; i++)
        buf[2 + i] = hex[(v >> ((15 - i) * 4)) & 0xf];
    buf[18] = 0;
    serial_puts(buf);
}

static void serial_put_dec(UINT64 v) {
    char buf[21];
    int i = 20;
    buf[20] = 0;
    if (v == 0) { serial_putc('0'); return; }
    while (v && i > 0) { buf[--i] = '0' + (v % 10); v /= 10; }
    serial_puts(&buf[i]);
}

/* ---------------------------------------------------------------------- */
/*  Small helpers                                                         */
/* ---------------------------------------------------------------------- */
static void mem_copy(void *dst, const void *src, UINT64 n) {
    UINT8 *d = dst;
    const UINT8 *s = src;
    while (n--) *d++ = *s++;
}

static void mem_zero(void *dst, UINT64 n) {
    UINT8 *d = dst;
    while (n--) *d++ = 0;
}

static int mem_eq(const void *a, const void *b, UINT64 n) {
    const UINT8 *x = a, *y = b;
    while (n--) if (*x++ != *y++) return 0;
    return 1;
}

static void guid_copy(EFI_GUID *dst, const EFI_GUID *src) {
    mem_copy(dst, src, sizeof(EFI_GUID));
}

/* ---------------------------------------------------------------------- */
/*  ACPI / SMBIOS discovery                                               */
/* ---------------------------------------------------------------------- */

/* Minimal ACPI table structures to parse XSDT and MCFG */
#pragma pack(1)
typedef struct {
    UINT8  Signature[8];
    UINT8  Checksum;
    UINT8  OemId[6];
    UINT8  Revision;
    UINT32 RsdtAddress;
    UINT32 Length;
    UINT64 XsdtAddress;
    UINT8  ExtendedChecksum;
    UINT8  Reserved[3];
} ACPI_RSDP_V2;

typedef struct {
    UINT32 Signature;
    UINT32 Length;
    UINT8  Revision;
    UINT8  Checksum;
    UINT8  OemId[6];
    UINT8  OemTableId[8];
    UINT32 OemRevision;
    UINT32 CreatorId;
    UINT32 CreatorRevision;
} ACPI_HEADER;

typedef struct {
    ACPI_HEADER Header;
    UINT64      Reserved;
    /* Allocation entries follow */
} ACPI_MCFG;

typedef struct {
    UINT64 BaseAddress;
    UINT16 PciSegment;
    UINT8  StartBus;
    UINT8  EndBus;
    UINT32 Reserved;
} ACPI_MCFG_ALLOC;
#pragma pack()

#define ACPI_SIG_MCFG 0x4746434D   /* 'MCFG' little-endian */

static UINT64 scan_rsdp(void) {
    /* Walk the EBDA/BIOS area for "RSD PTR " on 16-byte boundaries.
     * Prefer the ACPI 2.0 RSDP (Revision >= 2) if multiple are found. */
    UINT64 found_v1 = 0;
    for (UINT64 p = 0xE0000; p < 0x100000; p += 16) {
        if (mem_eq((void *)p, "RSD PTR ", 8)) {
            ACPI_RSDP_V2 *r = (ACPI_RSDP_V2 *)p;
            if (r->Revision >= 2) return p;
            if (!found_v1) found_v1 = p;
        }
    }
    return found_v1;
}

static UINT64 scan_smbios(void) {
    for (UINT64 p = 0xF0000; p < 0x100000; p += 16) {
        if (mem_eq((void *)p, "_SM3_", 5))
            return p;
    }
    for (UINT64 p = 0xF0000; p < 0x100000; p += 16) {
        if (mem_eq((void *)p, "_SM_", 4))
            return p;
    }
    return 0;
}

/* Minimal ACPI table structures to parse XSDT and MCFG - declared earlier */

static BOOLEAN find_pcie_ecam(UINT64 rsdp, UINT64 *base, UINT64 *size) {
    if (!rsdp) return FALSE;
    ACPI_RSDP_V2 *r = (ACPI_RSDP_V2 *)(UINT64)rsdp;
    if (r->Revision < 2 || r->XsdtAddress == 0) return FALSE;
    ACPI_HEADER *xsdt = (ACPI_HEADER *)(UINT64)r->XsdtAddress;
    UINT64 count = (xsdt->Length - sizeof(ACPI_HEADER)) / 8;
    UINT64 *entries = (UINT64 *)((UINT64)xsdt + sizeof(ACPI_HEADER));
    for (UINT64 i = 0; i < count; i++) {
        ACPI_HEADER *t = (ACPI_HEADER *)(UINT64)entries[i];
        if (t->Signature == ACPI_SIG_MCFG) {
            ACPI_MCFG *m = (ACPI_MCFG *)t;
            ACPI_MCFG_ALLOC *a = (ACPI_MCFG_ALLOC *)((UINT64)m + sizeof(ACPI_MCFG));
            *base = a->BaseAddress;
            *size = ((UINT64)(a->EndBus - a->StartBus + 1)) << 20;
            return TRUE;
        }
    }
    return FALSE;
}

/* ---------------------------------------------------------------------- */
/*  PE/COFF entry point scan                                              */
/* ---------------------------------------------------------------------- */
static UINT32 find_payload_entry(const UINT8 *base) {
    /* Scan first 4 KiB for an MZ signature, then find PE entry RVA. */
    for (UINT32 i = 0; i < 0x1000; i += 4) {
        if (base[i] == 'M' && base[i+1] == 'Z') {
            UINT32 pe_off = *(const UINT32 *)(base + i + 0x3C);
            if (pe_off > 0x200) continue;
            if (base[i+pe_off] != 'P' || base[i+pe_off+1] != 'E') continue;
            UINT32 entry_rva = *(const UINT32 *)(base + i + pe_off + 0x28);
            return i + entry_rva;
        }
    }
    return 0xFFFFFFFF;
}

/* ---------------------------------------------------------------------- */
/*  HOB builder                                                           */
/* ---------------------------------------------------------------------- */

typedef struct {
    UINT64 payload_base;       /* where FV lives after copy */
    UINT64 payload_size;
    UINT64 hob_base;           /* 256 KiB HOB region */
    UINT64 hob_size;
    UINT64 acpi_rsdp;
    UINT64 smbios_ep;
    const mb2_tag_mmap *mmap;  /* may be NULL */
    /* memory top discovered from mmap for Handoff fields */
    UINT64 mem_top;
    UINT64 mem_bottom;
} build_ctx;

static UINT16 sbl_type_from_mb2(UINT32 t) {
    /* Multiboot2 map types -> SBL types */
    switch (t) {
        case 1: return 1; /* available -> RAM */
        case 3: return 3; /* ACPI reclaim */
        case 4: return 4; /* NVS */
        case 5: return 2; /* bad RAM -> reserved */
        default: return 2;
    }
}

static void *build_hobs(build_ctx *c) {
    UINT8 *hob = (UINT8 *)(UINT64)c->hob_base;
    UINT64 off = 0;

    mem_zero(hob, c->hob_size);

    /* Handoff HOB */
    EFI_HOB_HANDOFF_INFO_TABLE *h = (EFI_HOB_HANDOFF_INFO_TABLE *)(hob + off);
    h->Header.HobType = EFI_HOB_TYPE_HANDOFF;
    h->Header.HobLength = sizeof(*h);
    h->Header.Reserved = 0;
    h->Version = EFI_HOB_HANDOFF_TABLE_VERSION;
    h->BootMode = BOOT_WITH_FULL_CONFIGURATION;
    h->EfiMemoryBottom = c->mem_bottom;
    h->EfiMemoryTop = c->mem_top;
    h->EfiFreeMemoryBottom = c->hob_base + 0x1000;
    h->EfiFreeMemoryTop = c->hob_base + c->hob_size;
    off += sizeof(*h);

    /* CPU HOB */
    EFI_HOB_CPU *cpu = (EFI_HOB_CPU *)(hob + off);
    cpu->Header.HobType = EFI_HOB_TYPE_CPU;
    cpu->Header.HobLength = sizeof(*cpu);
    cpu->Header.Reserved = 0;
    cpu->SizeOfMemorySpace = 46;   /* 64 TiB - covers EC2 metal PCIe BARs (around 36 TiB) without blowing up page tables */
    cpu->SizeOfIoSpace = 16;
    off += sizeof(*cpu);

    /* SBL memory map HOB (gLoaderMemoryMapInfoGuid) */
    {
        UINT32 n = 0;
        if (c->mmap) {
            UINT8 *end = (UINT8 *)c->mmap + c->mmap->size;
            UINT8 *p = (UINT8 *)c->mmap + sizeof(*c->mmap);
            while (p < end) {
                mb2_mmap_entry *e = (mb2_mmap_entry *)p;
                if (e->length) n++;
                p += c->mmap->entry_size;
            }
        }
        serial_puts("SBL: mmap_ptr=");
        serial_put_hex64((UINT64)c->mmap);
        if (c->mmap) {
            serial_puts(" size=");
            serial_put_hex64(c->mmap->size);
            serial_puts(" entry_size=");
            serial_put_hex64(c->mmap->entry_size);
        }
        serial_puts(" n=");
        serial_put_dec(n);
        serial_puts("\n");
        /* Also include fixed MMIO regions (IOAPIC, HPET, LAPIC, flash) */
        static const struct { UINT64 base; UINT64 size; } mmio_fixed2[] = {
            { 0xFEC00000, 0x00080000 },
            { 0xFED00000, 0x00001000 },
            { 0xFEE00000, 0x00100000 },
            { 0xFFE00000, 0x00200000 },
        };
        UINT32 mmio_count = sizeof(mmio_fixed2) / sizeof(mmio_fixed2[0]);
        UINT32 ntotal = n + mmio_count;

        UINT64 gsize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(MEMORY_MAP_INFO) +
                       ntotal * sizeof(MEMORY_MAP_ENTRY);
        EFI_HOB_GUID_TYPE *g = (EFI_HOB_GUID_TYPE *)(hob + off);
        g->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
        g->Header.HobLength = (UINT16)gsize;
        g->Header.Reserved = 0;
        guid_copy(&g->Name, &gLoaderMemoryMapInfoGuid);
        MEMORY_MAP_INFO *mmi = (MEMORY_MAP_INFO *)(g + 1);
        mmi->Revision = 1;
        mmi->Reserved0[0] = mmi->Reserved0[1] = mmi->Reserved0[2] = 0;
        mmi->Count = ntotal;
        UINT32 k = 0;
        if (c->mmap) {
            UINT8 *end = (UINT8 *)c->mmap + c->mmap->size;
            UINT8 *p = (UINT8 *)c->mmap + sizeof(*c->mmap);
            while (p < end) {
                mb2_mmap_entry *e = (mb2_mmap_entry *)p;
                if (e->length) {
                    mmi->Entry[k].Base = e->base_addr;
                    mmi->Entry[k].Size = e->length;
                    mmi->Entry[k].Type = (UINT8)sbl_type_from_mb2(e->type);
                    mmi->Entry[k].Flag = 0;
                    mem_zero(mmi->Entry[k].Reserved, 6);
                    k++;
                }
                p += c->mmap->entry_size;
            }
        }
        for (UINT32 i = 0; i < mmio_count; i++) {
            mmi->Entry[k].Base = mmio_fixed2[i].base;
            mmi->Entry[k].Size = mmio_fixed2[i].size;
            mmi->Entry[k].Type = 5;   /* MMIO */
            mmi->Entry[k].Flag = 0;
            mem_zero(mmi->Entry[k].Reserved, 6);
            k++;
        }
        off += gsize;
    }

    /* Per-region resource descriptors from E820.
     * RAM entries that overlap the payload FV region (0x800000..0xF00000) must
     * be split so the payload's BuildMemoryAllocationHob for the FV doesn't
     * create GCD splits that break ExitBootServices' ConvertPages. */
#define FV_BASE 0x800000
#define FV_END  0xF00000
#define EMIT_RES(base_, len_, type_, attr_) do { \
    if ((len_) > 0 && emitted < 64) { \
        EFI_HOB_RESOURCE_DESCRIPTOR *_r = (EFI_HOB_RESOURCE_DESCRIPTOR *)(hob + off); \
        _r->Header.HobType = EFI_HOB_TYPE_RESOURCE_DESCRIPTOR; \
        _r->Header.HobLength = sizeof(*_r); \
        _r->Header.Reserved = 0; \
        _r->ResourceType = (type_); \
        _r->ResourceAttribute = (attr_); \
        _r->PhysicalStart = (base_); \
        _r->ResourceLength = (len_); \
        mem_zero(&_r->Owner, sizeof(_r->Owner)); \
        off += sizeof(*_r); \
        emitted++; \
    } \
} while(0)

    if (c->mmap) {
        UINT32 emitted = 0;
        UINT8 *end = (UINT8 *)c->mmap + c->mmap->size;
        UINT8 *p = (UINT8 *)c->mmap + sizeof(*c->mmap);
        UINT32 ram_attr = EFI_RESOURCE_ATTRIBUTE_PRESENT |
                          EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
                          EFI_RESOURCE_ATTRIBUTE_TESTED |
                          EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE;
        UINT32 rsv_attr = EFI_RESOURCE_ATTRIBUTE_PRESENT |
                          EFI_RESOURCE_ATTRIBUTE_INITIALIZED;
        while (p < end && emitted < 64) {
            mb2_mmap_entry *e = (mb2_mmap_entry *)p;
            if (e->length > 0) {
                UINT64 base = e->base_addr;
                UINT64 eend = base + e->length;
                if (e->type == 1) {
                    /* RAM: split around FV region so DxeCore doesn't fragment it */
                    if (base < FV_BASE && eend > FV_END) {
                        /* Entry spans entire FV — split into 3 */
                        EMIT_RES(base, FV_BASE - base, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                        EMIT_RES(FV_BASE, FV_END - FV_BASE, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                        EMIT_RES(FV_END, eend - FV_END, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                    } else if (base < FV_BASE && eend > FV_BASE && eend <= FV_END) {
                        /* Entry overlaps start of FV */
                        EMIT_RES(base, FV_BASE - base, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                        EMIT_RES(FV_BASE, eend - FV_BASE, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                    } else if (base >= FV_BASE && base < FV_END && eend > FV_END) {
                        /* Entry overlaps end of FV */
                        EMIT_RES(base, FV_END - base, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                        EMIT_RES(FV_END, eend - FV_END, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                    } else {
                        EMIT_RES(base, e->length, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                    }
                } else if (e->type == 3) {
                    EMIT_RES(base, e->length, EFI_RESOURCE_SYSTEM_MEMORY, ram_attr);
                } else if (e->type == 4) {
                    EMIT_RES(base, e->length, EFI_RESOURCE_MEMORY_RESERVED,
                             rsv_attr | EFI_RESOURCE_ATTRIBUTE_TESTED);
                } else {
                    EMIT_RES(base, e->length, EFI_RESOURCE_MEMORY_RESERVED, rsv_attr);
                }
            }
            p += c->mmap->entry_size;
        }
    }
#undef EMIT_RES
#undef FV_BASE
#undef FV_END

    /* Fixed x86 MMIO regions - the payload expects to find ResourceDescriptor
     * HOBs for LAPIC, IOAPIC, HPET, and BIOS flash.  We also add the PCIe
     * MMCONFIG (ECAM) region if the firmware-supplied MCFG table describes
     * one, so the Linux kernel downstream can use ExtendedConfig / MMCONFIG
     * for PCIe extended config space (needed on EC2 metal where disk devices
     * live on non-zero PCI segments reachable only via ECAM). */
    struct { UINT64 base; UINT64 size; UINT32 res_type; } mmio_fixed[8];
    UINT32 n_mmio = 0;
    /* Default MMIO entries use EFI_RESOURCE_MEMORY_MAPPED_IO which becomes
     * EfiGcdMemoryTypeMemoryMappedIo.  Those regions ARE NOT published in the
     * EFI memory map returned by GetMemoryMap() unless they also have
     * EFI_MEMORY_RUNTIME in their attributes (see MdeModulePkg Page.c).
     * For regions we want Linux to see as "reserved" in its e820 (so e.g.
     * is_mmconf_reserved() succeeds), use EFI_RESOURCE_MEMORY_RESERVED which
     * maps to EfiGcdMemoryTypeReserved -> EfiReservedMemoryType in the UEFI
     * memory map -> e820 "reserved" in Linux. */
    mmio_fixed[n_mmio].base = 0xFEC00000; mmio_fixed[n_mmio].size = 0x00080000;
    mmio_fixed[n_mmio++].res_type = EFI_RESOURCE_MEMORY_MAPPED_IO;   /* IOAPIC */
    mmio_fixed[n_mmio].base = 0xFED00000; mmio_fixed[n_mmio].size = 0x00001000;
    mmio_fixed[n_mmio++].res_type = EFI_RESOURCE_MEMORY_MAPPED_IO;   /* HPET   */
    mmio_fixed[n_mmio].base = 0xFEE00000; mmio_fixed[n_mmio].size = 0x00100000;
    mmio_fixed[n_mmio++].res_type = EFI_RESOURCE_MEMORY_MAPPED_IO;   /* LAPIC  */
    mmio_fixed[n_mmio].base = 0xFFE00000; mmio_fixed[n_mmio].size = 0x00200000;
    mmio_fixed[n_mmio++].res_type = EFI_RESOURCE_MEMORY_MAPPED_IO;   /* BIOS flash */

    /* Locate MCFG/ECAM and publish it as RESERVED so Linux sees it reserved
     * in the EFI memory map.  Without this, Linux rejects MMCONFIG use with
     * "[Firmware Info]: PCI: MMCONFIG ... not reserved in ACPI motherboard
     * resources" and falls back to CF8/CFC, losing access to PCIe extended
     * config space. */
    UINT64 _ecam_base = 0, _ecam_size = 0;
    BOOLEAN _have_ecam = find_pcie_ecam(c->acpi_rsdp, &_ecam_base, &_ecam_size);
    if (_have_ecam && n_mmio < sizeof(mmio_fixed)/sizeof(mmio_fixed[0])) {
        mmio_fixed[n_mmio].base = _ecam_base;
        mmio_fixed[n_mmio].size = _ecam_size;
        mmio_fixed[n_mmio].res_type = EFI_RESOURCE_MEMORY_RESERVED;
        n_mmio++;
        serial_puts("Publishing MCFG ECAM as RESERVED: base=");
        serial_put_hex64(_ecam_base);
        serial_puts(" size=");
        serial_put_hex64(_ecam_size);
        serial_puts("\n");
    }

    for (UINT32 i = 0; i < n_mmio; i++) {
        EFI_HOB_RESOURCE_DESCRIPTOR *r =
            (EFI_HOB_RESOURCE_DESCRIPTOR *)(hob + off);
        r->Header.HobType = EFI_HOB_TYPE_RESOURCE_DESCRIPTOR;
        r->Header.HobLength = sizeof(*r);
        r->Header.Reserved = 0;
        r->ResourceType = mmio_fixed[i].res_type;
        r->ResourceAttribute = EFI_RESOURCE_ATTRIBUTE_PRESENT |
                               EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
                               EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE;
        r->PhysicalStart = mmio_fixed[i].base;
        r->ResourceLength = mmio_fixed[i].size;
        mem_zero(&r->Owner, sizeof(r->Owner));
        off += sizeof(*r);
    }

    /* Note: we deliberately do NOT emit a catch-all high-MMIO descriptor.
     * With a 46-bit CpuHob the payload's GCD is 64 TiB wide and starts as
     * all "NonExistent".  PciHostBridgeDxe then freely AddMemoryMappedIoSpace
     * /AllocateMemorySpace for any aperture ScanForRootBridges discovers. */

    /* Note: we deliberately do NOT emit an MMIO ResourceDescriptor for the
     * PCIe serial console BAR.  It sits inside a PciRoot aperture that
     * PciHostBridgeDxe will convert to MMIO during its own aperture setup.
     * Publishing a separate descriptor here overlaps that aperture and makes
     * AllocateMemorySpace(EfiGcdAllocateAddress) fail with EFI_NOT_FOUND. */

    /* SBL Serial Port Info - IO-mapped COM1 or MMIO PCIe UART */
    {
        UINT64 gsize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(SBL_SERIAL_PORT_INFO);
        EFI_HOB_GUID_TYPE *g = (EFI_HOB_GUID_TYPE *)(hob + off);
        g->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
        g->Header.HobLength = (UINT16)gsize;
        g->Header.Reserved = 0;
        guid_copy(&g->Name, &gUefiSerialPortInfoGuid);
        SBL_SERIAL_PORT_INFO *s = (SBL_SERIAL_PORT_INFO *)(g + 1);
        s->Revision = 1;
        s->Reserved0[0] = s->Reserved0[1] = s->Reserved0[2] = 0;
        if (g_ser_mmio) {
            s->Type = 2;        /* MMIO */
            s->BaseAddr = (UINT32)(UINT64)g_ser_mmio_base;
            s->RegWidth = g_ser_stride;
        } else {
            s->Type = 1;        /* IO */
            s->BaseAddr = 0x3F8;
            s->RegWidth = 1;
        }
        s->Baud = 115200;
        s->InputHertz = 1843200;
        s->UartPciAddr = 0;
        off += gsize;
    }

    /* Universal Payload Serial Port Info */
    {
        UINT64 gsize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO);
        EFI_HOB_GUID_TYPE *g = (EFI_HOB_GUID_TYPE *)(hob + off);
        g->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
        g->Header.HobLength = (UINT16)gsize;
        g->Header.Reserved = 0;
        guid_copy(&g->Name, &gUniversalPayloadSerialPortInfoGuid);
        UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO *s =
            (UNIVERSAL_PAYLOAD_SERIAL_PORT_INFO *)(g + 1);
        s->Header.Revision = 1;
        s->Header.Length = sizeof(*s);
        if (g_ser_mmio) {
            s->UseMmio = TRUE;
            s->RegisterStride = g_ser_stride;
            s->RegisterBase = (UINT64)g_ser_mmio_base;
        } else {
            s->UseMmio = FALSE;
            s->RegisterStride = 1;
            s->RegisterBase = 0x3F8;
        }
        s->BaudRate = 115200;
        off += gsize;
    }

    /* ExtraData HOB - "uefi_fv" -> payload FV location */
    {
        UINT64 gsize = sizeof(EFI_HOB_GUID_TYPE) +
                       sizeof(UNIVERSAL_PAYLOAD_EXTRA_DATA) +
                       sizeof(UNIVERSAL_PAYLOAD_EXTRA_DATA_ENTRY);
        EFI_HOB_GUID_TYPE *g = (EFI_HOB_GUID_TYPE *)(hob + off);
        g->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
        g->Header.HobLength = (UINT16)gsize;
        g->Header.Reserved = 0;
        guid_copy(&g->Name, &gUniversalPayloadExtraDataGuid);
        UNIVERSAL_PAYLOAD_EXTRA_DATA *ed =
            (UNIVERSAL_PAYLOAD_EXTRA_DATA *)(g + 1);
        ed->Header.Revision = 1;
        ed->Header.Length = sizeof(UNIVERSAL_PAYLOAD_EXTRA_DATA) +
                            sizeof(UNIVERSAL_PAYLOAD_EXTRA_DATA_ENTRY);
        ed->Count = 1;
        mem_zero(ed->Entry[0].Identifier, 16);
        const char *id = "uefi_fv";
        for (int i = 0; id[i]; i++) ed->Entry[0].Identifier[i] = id[i];
        ed->Entry[0].Base = c->payload_base;
        ed->Entry[0].Size = c->payload_size;
        off += gsize;
    }

    /* SMBIOS entry */
    {
        UINT64 gsize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(UNIVERSAL_PAYLOAD_SMBIOS_TABLE);
        EFI_HOB_GUID_TYPE *g = (EFI_HOB_GUID_TYPE *)(hob + off);
        g->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
        g->Header.HobLength = (UINT16)gsize;
        g->Header.Reserved = 0;
        guid_copy(&g->Name, &gUniversalPayloadSmbiosTableGuid);
        UNIVERSAL_PAYLOAD_SMBIOS_TABLE *s =
            (UNIVERSAL_PAYLOAD_SMBIOS_TABLE *)(g + 1);
        s->Header.Revision = 1;
        s->Header.Length = sizeof(*s);
        s->SmBiosEntryPoint = c->smbios_ep;
        off += gsize;
    }

    /* ACPI RSDP */
    {
        UINT64 gsize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(UNIVERSAL_PAYLOAD_ACPI_TABLE);
        EFI_HOB_GUID_TYPE *g = (EFI_HOB_GUID_TYPE *)(hob + off);
        g->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
        g->Header.HobLength = (UINT16)gsize;
        g->Header.Reserved = 0;
        guid_copy(&g->Name, &gUniversalPayloadAcpiTableGuid);
        UNIVERSAL_PAYLOAD_ACPI_TABLE *a =
            (UNIVERSAL_PAYLOAD_ACPI_TABLE *)(g + 1);
        a->Header.Revision = 1;
        a->Header.Length = sizeof(*a);
        a->Rsdp = c->acpi_rsdp;
        off += gsize;
    }

    /* ACPI Board Info - populate PCIe ECAM (if any) AND pull Pm/Reset
     * registers straight out of the FADT so the payload's RuntimeDxe /
     * ResetSystemLib don't hit zero-init ASSERTs. */
    {
        UINT64 ebase = 0, esize = 0;
        BOOLEAN have_mcfg = find_pcie_ecam(c->acpi_rsdp, &ebase, &esize);

        /* Walk RSDT/XSDT (via our safe RSDP) to find the FADT so we can
         * copy its runtime-reset/PM-block fields into AcpiBoardInfo. */
        UINT8 *fadt = NULL;
        if (c->acpi_rsdp) {
            ACPI_RSDP_V2 *r = (ACPI_RSDP_V2 *)c->acpi_rsdp;
            if (r->Revision >= 2 && r->XsdtAddress) {
                ACPI_HEADER *x = (ACPI_HEADER *)(UINT64)r->XsdtAddress;
                UINT32 n = (x->Length - sizeof(ACPI_HEADER)) / 8;
                UINT64 *e = (UINT64 *)((UINT64)x + sizeof(ACPI_HEADER));
                for (UINT32 i = 0; i < n; i++) {
                    ACPI_HEADER *t = (ACPI_HEADER *)(UINT64)e[i];
                    if (t->Signature == 0x50434146) { fadt = (UINT8 *)t; break; }
                }
            } else if (r->RsdtAddress) {
                ACPI_HEADER *x = (ACPI_HEADER *)(UINT64)r->RsdtAddress;
                UINT32 n = (x->Length - sizeof(ACPI_HEADER)) / 4;
                UINT32 *e = (UINT32 *)((UINT64)x + sizeof(ACPI_HEADER));
                for (UINT32 i = 0; i < n; i++) {
                    ACPI_HEADER *t = (ACPI_HEADER *)(UINT64)e[i];
                    if (t->Signature == 0x50434146) { fadt = (UINT8 *)t; break; }
                }
            }
        }

        UINT64 gsize = sizeof(EFI_HOB_GUID_TYPE) + sizeof(ACPI_BOARD_INFO);
        EFI_HOB_GUID_TYPE *g = (EFI_HOB_GUID_TYPE *)(hob + off);
        g->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
        g->Header.HobLength = (UINT16)gsize;
        g->Header.Reserved = 0;
        guid_copy(&g->Name, &gUefiAcpiBoardInfoGuid);
        ACPI_BOARD_INFO *b = (ACPI_BOARD_INFO *)(g + 1);
        mem_zero(b, sizeof(*b));
        b->Revision = 1;
        b->PcieBaseAddress = ebase;
        b->PcieBaseSize = esize;

        if (fadt) {
            /* FADT offsets per ACPI 1.0b:
             *   56 Pm1aEvtBlk (u32)
             *   64 Pm1aCntBlk (u32)
             *   76 PmTmrBlk   (u32)
             *   80 Gpe0Blk    (u32)
             *   92 Gpe0BlkLen (u8)
             *  116 ResetReg   (GAS: 1 space_id, 1 bit_width, 1 bit_off, 1 access, 8 address)
             *  128 ResetValue (u8)
             */
            UINT32 len = *(UINT32 *)(fadt + 4);
            UINT32 pm1aEvt  = *(UINT32 *)(fadt + 56);
            UINT32 pm1aCnt  = *(UINT32 *)(fadt + 64);
            UINT32 pmTmr    = *(UINT32 *)(fadt + 76);
            UINT32 gpe0Blk  = *(UINT32 *)(fadt + 80);
            UINT8  gpe0Len  = *(UINT8  *)(fadt + 92);
            b->PmEvtBase        = pm1aEvt;
            b->PmCtrlRegBase    = pm1aCnt;
            b->PmTimerRegBase   = pmTmr;
            b->PmGpeEnBase      = gpe0Blk + (gpe0Len / 2);
            if (len >= 129) {
                /* FADT >= ACPI 2.0, has ResetReg + ResetValue */
                b->ResetRegAddress = *(UINT64 *)(fadt + 120);   /* GAS address field */
                b->ResetValue      = *(UINT8  *)(fadt + 128);
            }
            /* Fall back to a PIIX-style reset (port 0xCF9 value 6) if the
             * FADT lacked or zeroed the reset register. */
            if (b->ResetRegAddress == 0) {
                b->ResetRegAddress = 0x0CF9;
                b->ResetValue      = 0x06;
            }
        } else {
            /* No FADT found - supply conservative defaults for QEMU/i440fx. */
            b->PmEvtBase       = 0xB000;
            b->PmCtrlRegBase   = 0xB004;
            b->PmTimerRegBase  = 0x608;
            b->PmGpeEnBase     = 0xAFE2;
            b->ResetRegAddress = 0x0CF9;
            b->ResetValue      = 0x06;
        }
        off += gsize;

        serial_puts("AcpiBoardInfo: PmCtrl=");  serial_put_hex64(b->PmCtrlRegBase);
        serial_puts(" PmTmr=");   serial_put_hex64(b->PmTimerRegBase);
        serial_puts(" ResetReg="); serial_put_hex64(b->ResetRegAddress);
        serial_puts(" ResetVal="); serial_put_hex64(b->ResetValue);
        serial_puts("\n");
        if (have_mcfg) {
            serial_puts("MCFG ECAM: "); serial_put_hex64(ebase);
            serial_puts(" size "); serial_put_hex64(esize); serial_puts("\n");
        } else {
            serial_puts("MCFG not found - legacy PCI via CF8/CFC\n");
        }
    }

    /* PCI Root Bridges - ask the payload to scan for root bridges but keep
     * existing BARs as programmed by firmware.  ResourceAssigned=TRUE +
     * Count=0 is the magic combination that triggers ScanForRootBridges()
     * with PcdPciDisableBusEnumeration=TRUE. */
    {
        UINT64 gsize = sizeof(EFI_HOB_GUID_TYPE) +
                       sizeof(UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES);
        EFI_HOB_GUID_TYPE *g = (EFI_HOB_GUID_TYPE *)(hob + off);
        g->Header.HobType = EFI_HOB_TYPE_GUID_EXTENSION;
        g->Header.HobLength = (UINT16)gsize;
        g->Header.Reserved = 0;
        guid_copy(&g->Name, &gUniversalPayloadPciRootBridgeInfoGuid);
        UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES *rb =
            (UNIVERSAL_PAYLOAD_PCI_ROOT_BRIDGES *)(g + 1);
        rb->Header.Revision = 1;
        rb->Header.Length = sizeof(*rb);
        rb->ResourceAssigned = TRUE;
        rb->Count = 0;
        off += gsize;
    }

    /* End of HOB list */
    EFI_HOB_GENERIC_HEADER *e = (EFI_HOB_GENERIC_HEADER *)(hob + off);
    e->HobType = EFI_HOB_TYPE_END_OF_HOB_LIST;
    e->HobLength = sizeof(*e);
    e->Reserved = 0;

    h->EfiEndOfHobList = (UINT64)e;

    return hob;
}

/* Jump to payload with MS ABI (rcx = HobList). Implemented in assembly so we
 * can safely swap stack before the call. */
extern void __attribute__((noreturn)) JumpToPayload(UINT64 NewStack,
                                                    UINT64 HobList,
                                                    UINT64 Entry);

/* ---------------------------------------------------------------------- */
/*  Entry                                                                 */
/* ---------------------------------------------------------------------- */
void __attribute__((noreturn)) BiosChainloadEntry(UINT32 magic, UINT32 mb_info_pa) {
    serial_init();
    serial_puts("\n== ChainloadBios (BIOS/Multiboot2 frontend) ==\n");
    serial_puts("mb_magic=");  serial_put_hex64(magic);
    serial_puts(" mb_info=");  serial_put_hex64(mb_info_pa);
    serial_puts("\n");

    if (magic != MULTIBOOT2_BOOTLOADER_MAGIC) {
        serial_puts("Bad multiboot magic, halting.\n");
        for (;;) __asm__("hlt");
    }

    const mb2_info_header *hdr = (const mb2_info_header *)(UINT64)mb_info_pa;
    serial_puts("mb_info total_size=");
    serial_put_hex64(hdr->total_size);
    serial_puts(" reserved=");
    serial_put_hex64(hdr->reserved);
    serial_puts("\n");
    const UINT8 *p  = (const UINT8 *)hdr + sizeof(*hdr);
    const UINT8 *pe = (const UINT8 *)hdr + hdr->total_size;

    const mb2_tag_module *payload_mod = NULL;
    const mb2_tag_mmap   *mmap = NULL;
    UINT64 rsdp = 0;
    UINT64 rsdp_old = 0;

    while (p < pe) {
        const mb2_tag *t = (const mb2_tag *)p;
        if (t->type == MB_TAG_END) break;
        switch (t->type) {
        case MB_TAG_MODULE: {
            const mb2_tag_module *m = (const mb2_tag_module *)t;
            /* Take the first module as the payload */
            if (!payload_mod) payload_mod = m;
            serial_puts("Module: start="); serial_put_hex64(m->mod_start);
            serial_puts(" end="); serial_put_hex64(m->mod_end); serial_puts("\n");
            break;
        }
        case MB_TAG_MMAP:
            mmap = (const mb2_tag_mmap *)t;
            break;
        case MB_TAG_ACPI_NEW:
            /* Prefer the 2.0+ RSDP - it has a valid XsdtAddress */
            if (!rsdp) rsdp = (UINT64)((const mb2_tag_acpi *)t)->rsdp;
            break;
        case MB_TAG_ACPI_OLD:
            if (!rsdp_old) rsdp_old = (UINT64)((const mb2_tag_acpi *)t)->rsdp;
            break;
        }
        p += (t->size + 7) & ~7u;
    }
    if (!rsdp) rsdp = rsdp_old;
    /* Prefer a v2 RSDP if we can find one via firmware scan.  GRUB often only
     * exposes the v1 RSDP via MB_TAG_ACPI_OLD; SeaBIOS/QEMU does place a v2
     * RSDP in the BIOS area. */
    UINT64 scanned = scan_rsdp();
    if (scanned) {
        ACPI_RSDP_V2 *r = (ACPI_RSDP_V2 *)scanned;
        if (r->Revision >= 2) {
            rsdp = scanned;
        } else if (!rsdp) {
            rsdp = scanned;
        }
    }

    /* Copy the Multiboot2 memory map (mmap tag + entries) to a safe area.
     * Our imminent payload copy into 0x800000..0xF00000 will otherwise clobber
     * the mb_info struct that `mmap` still points into. */
    mb2_tag_mmap *mmap_rw = NULL;
    if (mmap) {
        UINT64 safe_mmap = 0x7F0000;   /* in gap between HOB (0x740000 end) and FV (0x800000) */
        mem_copy((void *)safe_mmap, (void *)mmap, mmap->size);
        mmap_rw = (mb2_tag_mmap *)safe_mmap;
        mmap = mmap_rw;
    }

    if (!payload_mod) {
        serial_puts("ERROR: no multiboot2 module (payload) found.\n");
        for (;;) __asm__("hlt");
    }

    /* Debug: dump the multiboot2 memory map */
    if (mmap) {
        serial_puts("E820 map:\n");
        UINT8 *end = (UINT8 *)mmap + mmap->size;
        UINT8 *q = (UINT8 *)mmap + sizeof(*mmap);
        while (q < end) {
            mb2_mmap_entry *e = (mb2_mmap_entry *)q;
            serial_puts("  base="); serial_put_hex64(e->base_addr);
            serial_puts(" size="); serial_put_hex64(e->length);
            serial_puts(" type="); serial_put_dec(e->type);
            serial_puts("\n");
            q += mmap->entry_size;
        }
    }

    UINT64 smbios = scan_smbios();

    /* Validate RSDP signature */
    BOOLEAN rsdp_ok = FALSE;
    if (rsdp) {
        const UINT8 *sig = (const UINT8 *)rsdp;
        serial_puts("RSDP sig bytes: ");
        for (int i = 0; i < 8; i++) {
            serial_putc(sig[i] >= 0x20 && sig[i] < 0x7F ? (char)sig[i] : '.');
        }
        serial_puts("\n");
        if (mem_eq(sig, "RSD PTR ", 8)) rsdp_ok = TRUE;
    }
    if (!rsdp_ok) {
        serial_puts("RSDP invalid - no ACPI data will be provided\n");
        rsdp = 0;
    }

    /* The RSDP (and the copy of it that GRUB placed inside mb_info) may live
     * inside the region we are about to overwrite with the payload FV.  XSDT
     * / tables pointed to from the RSDP are usually in ACPI reclaim memory
     * far away, but the RSDP header itself is what we pass to the payload.
     * Copy it to a safe area below the FV.
     *
     * If the firmware only exposed an ACPI 1.0 RSDP (Revision == 0, no XSDT)
     * synthesize an ACPI 2.0 RSDP pointing to a freshly-built XSDT that just
     * widens every RSDT entry from 32 to 64 bit.  Payload ACPI code walks
     * the XSDT unconditionally; leaving it zero or reading garbage past the
     * end of the v1 struct has been observed to crash AcpiTableDxe.
     *
     * We also synthesize a FADT v3+ in a safe buffer, because the guest ACPI
     * provided by SeaBIOS is a v1.0 FADT (116 bytes) whereas the payload
     * unconditionally reads XDsdt at offset 140.  Reading past the FADT end
     * yields garbage that the payload treats as a valid pointer -> #GP. */
    UINT64 safe_rsdp_addr = 0x7FF000;
    UINT64 safe_xsdt_addr = 0x7FE000;
    UINT64 safe_fadt_addr = 0x7FD000;
    if (rsdp) {
        ACPI_RSDP_V2 *src = (ACPI_RSDP_V2 *)rsdp;
        ACPI_RSDP_V2 *dst = (ACPI_RSDP_V2 *)safe_rsdp_addr;
        mem_zero(dst, 36);
        mem_copy(dst, src, 20);   /* v1 portion: always 20 bytes */

        /* Get RSDT to enumerate entries */
        ACPI_HEADER *rsdt = (ACPI_HEADER *)(UINT64)src->RsdtAddress;
        UINT32 nentries = (rsdt->Length - sizeof(ACPI_HEADER)) / 4;
        UINT32 *e32 = (UINT32 *)((UINT64)rsdt + sizeof(ACPI_HEADER));

        /* Locate FADT and synthesize a v3+ version with XFirmwareCtrl / XDsdt
         * explicitly zeroed so the payload falls back to the 32-bit fields. */
        UINT64 synth_fadt = 0;
        for (UINT32 i = 0; i < nentries; i++) {
            ACPI_HEADER *t = (ACPI_HEADER *)(UINT64)e32[i];
            if (t->Signature == 0x50434146 /* 'FACP' */) {
                UINT32 fadt_v3_len = 244;   /* ACPI 3.0 FADT */
                UINT8 *newfadt = (UINT8 *)safe_fadt_addr;
                mem_zero(newfadt, fadt_v3_len);
                UINT32 src_len = t->Length;
                if (src_len > fadt_v3_len) src_len = fadt_v3_len;
                mem_copy(newfadt, t, src_len);
                /* Fix length + revision */
                ACPI_HEADER *nh = (ACPI_HEADER *)newfadt;
                nh->Length = fadt_v3_len;
                nh->Revision = 4;
                /* Explicitly zero XFirmwareCtrl (offset 132, 8 bytes) and
                 * XDsdt (offset 140, 8 bytes) - covered by mem_zero already. */

                /* Fill ResetReg @ offset 116 (GAS: 1B space_id, 1B bit_width,
                 * 1B bit_offset, 1B access_size, 8B address).  If the upstream
                 * FADT had ResetReg zeroed (ACPI 1.0 FADT is 116 bytes so it
                 * didn't have the field at all; some QEMU/SeaBIOS builds
                 * publish a longer FADT but still leave this zero) we force
                 * a QEMU PIIX-style reset via port 0xCF9 value 0x06. */
                {
                    UINT64  resaddr = 0;
                    if (src_len >= 128) {
                        resaddr = *(UINT64 *)(newfadt + 120);
                    }
                    if (resaddr == 0) {
                        newfadt[116] = 1;    /* SystemIO */
                        newfadt[117] = 8;    /* bit width 8 */
                        newfadt[118] = 0;    /* bit offset */
                        newfadt[119] = 1;    /* access size: byte */
                        newfadt[120] = 0xF9; newfadt[121] = 0x0C;
                        for (int q = 122; q < 128; q++) newfadt[q] = 0;
                        newfadt[128] = 0x06; /* ResetValue */
                    }
                }

                /* Fix checksum */
                nh->Checksum = 0;
                UINT8 cs = 0;
                for (UINT32 k = 0; k < fadt_v3_len; k++) cs += newfadt[k];
                nh->Checksum = (UINT8)(-cs);
                synth_fadt = (UINT64)newfadt;
                break;
            }
        }

        /* Build a synthetic XSDT from the RSDT entries, substituting our
         * patched FADT for the original. */
        ACPI_HEADER *xsdt = (ACPI_HEADER *)safe_xsdt_addr;
        UINT32 xlen = sizeof(ACPI_HEADER) + nentries * 8;
        mem_zero(xsdt, xlen);
        xsdt->Signature = 0x54445358;   /* 'XSDT' */
        xsdt->Length = xlen;
        xsdt->Revision = 1;
        mem_copy(xsdt->OemId, rsdt->OemId, 6);
        mem_copy(xsdt->OemTableId, rsdt->OemTableId, 8);
        xsdt->OemRevision = rsdt->OemRevision;
        xsdt->CreatorId = rsdt->CreatorId;
        xsdt->CreatorRevision = rsdt->CreatorRevision;
        UINT64 *e64 = (UINT64 *)((UINT64)xsdt + sizeof(ACPI_HEADER));
        for (UINT32 i = 0; i < nentries; i++) {
            ACPI_HEADER *t = (ACPI_HEADER *)(UINT64)e32[i];
            if (t->Signature == 0x50434146 && synth_fadt != 0) {
                e64[i] = synth_fadt;
            } else {
                e64[i] = (UINT64)e32[i];
            }
        }
        UINT8 csum = 0;
        for (UINT32 i = 0; i < xlen; i++) csum += ((UINT8 *)xsdt)[i];
        xsdt->Checksum = (UINT8)(-csum);

        /* Promote RSDP to v2 */
        dst->Revision = 2;
        dst->Length = 36;
        dst->XsdtAddress = safe_xsdt_addr;
        dst->RsdtAddress = 0;   /* force payload onto XSDT path */
        UINT8 ecsum = 0;
        for (UINT32 i = 0; i < 36; i++) ecsum += ((UINT8 *)dst)[i];
        dst->ExtendedChecksum = (UINT8)(-ecsum);

        /* Refresh v1 checksum (bytes 0..19 sum == 0) */
        dst->Checksum = 0;
        UINT8 v1csum = 0;
        for (UINT32 i = 0; i < 20; i++) v1csum += ((UINT8 *)dst)[i];
        dst->Checksum = (UINT8)(-v1csum);

        serial_puts("Synth RSDP v2 with XSDT @");
        serial_put_hex64(safe_xsdt_addr);
        serial_puts(" FADT @");
        serial_put_hex64(synth_fadt);
        serial_puts(" (");
        serial_put_dec(nentries);
        serial_puts(" entries)\n");

        rsdp = safe_rsdp_addr;
    }

    serial_puts("RSDP=");   serial_put_hex64(rsdp);   serial_puts("\n");
    if (rsdp) {
        ACPI_RSDP_V2 *r = (ACPI_RSDP_V2 *)rsdp;
        serial_puts("  Rev="); serial_put_hex64(r->Revision);
        serial_puts(" RsdtAddr="); serial_put_hex64(r->RsdtAddress);
        if (r->Revision >= 2) {
            serial_puts(" XsdtAddr="); serial_put_hex64(r->XsdtAddress);
        }
        serial_puts("\n");
    }
    serial_puts("SMBIOS="); serial_put_hex64(smbios); serial_puts("\n");

    UINT64 mod_start = payload_mod->mod_start;
    UINT64 mod_end   = payload_mod->mod_end;
    UINT64 mod_size  = mod_end - mod_start;

    /* Derive memory bounds from mmap */
    UINT64 mem_bottom = 0x100000, mem_top = 0x40000000;
    if (mmap) {
        mem_bottom = 0xFFFFFFFFFFFFFFFFull;
        mem_top    = 0;
        UINT8 *end = (UINT8 *)mmap + mmap->size;
        UINT8 *q = (UINT8 *)mmap + sizeof(*mmap);
        while (q < end) {
            mb2_mmap_entry *e = (mb2_mmap_entry *)q;
            if (e->type == 1 && e->length) {
                if (e->base_addr < mem_bottom) mem_bottom = e->base_addr;
                if (e->base_addr + e->length > mem_top) mem_top = e->base_addr + e->length;
            }
            q += mmap->entry_size;
        }
        if (mem_bottom == 0xFFFFFFFFFFFFFFFFull) mem_bottom = 0x100000;
        if (mem_top == 0) mem_top = 0x40000000;

        /* Round all mmap entries to 4KiB boundaries (GCD requires it).  We
         * rewrite in place on the safe copy. */
        if (mmap_rw) {
            UINT8 *q2 = (UINT8 *)mmap_rw + sizeof(*mmap_rw);
            UINT8 *end2 = (UINT8 *)mmap_rw + mmap_rw->size;
            while (q2 < end2) {
                mb2_mmap_entry *e = (mb2_mmap_entry *)q2;
                if (e->length) {
                    UINT64 base = e->base_addr;
                    UINT64 limit = base + e->length;
                    UINT64 abase = (base + 0xFFFull) & ~0xFFFull;
                    UINT64 alimit = limit & ~0xFFFull;
                    if (alimit <= abase) {
                        e->length = 0;
                    } else {
                        e->base_addr = abase;
                        e->length = alimit - abase;
                    }
                }
                q2 += mmap_rw->entry_size;
            }
        }
    }

    /* Choose destination for payload FV.  The payload's PcdPayloadFdMemBase
     * is 0x00800000 and we want to honor that so the payload's own memory
     * split / "reserved by bootloader" markers line up with reality. */
    extern UINT8 __bss_end[];
    UINT64 our_end = (UINT64)__bss_end;
    UINT64 fv_base = 0x00800000;
    if (fv_base < our_end) fv_base = (our_end + 0x1FFFFF) & ~0x1FFFFFull;

    /* HOB area - place below the FV so it is in the FIRST split region the
     * payload's FindFreeMemForHob() carves out.  That region is too small to
     * satisfy PcdSystemMemoryUefiRegionSize (64 MiB), so the payload picks
     * the SECOND split region (above FV) for its own HOB memory and never
     * clobbers us. */
    UINT64 hob_size = 0x40000;
    UINT64 hob_base = fv_base - 0x100000;   /* 1 MiB below FV */
    if (hob_base < our_end) {
        hob_base = (fv_base + mod_size + 0xFFFFFull) & ~0xFFFFFull;
    }

    serial_puts("Payload module: start="); serial_put_hex64(mod_start);
    serial_puts(" size="); serial_put_hex64(mod_size); serial_puts("\n");
    serial_puts("FV destination: "); serial_put_hex64(fv_base);
    serial_puts(" HOB: "); serial_put_hex64(hob_base);
    serial_puts(" mem_top: "); serial_put_hex64(mem_top); serial_puts("\n");

    /* Copy payload FV (module) to fv_base.
     * Source range may overlap destination since we don't control where GRUB
     * put the module; handle both copy directions. */
    if (fv_base > mod_start && fv_base < mod_start + mod_size) {
        UINT8 *d = (UINT8 *)(UINT64)fv_base + mod_size;
        const UINT8 *s = (const UINT8 *)(UINT64)mod_start + mod_size;
        UINT64 n = mod_size;
        while (n--) *--d = *--s;
    } else {
        mem_copy((void *)(UINT64)fv_base, (void *)(UINT64)mod_start, mod_size);
    }

    serial_puts("First word after copy: ");
    serial_put_hex64(*(UINT32 *)(UINT64)fv_base);
    serial_puts("\n");

    UINT32 entry_off = find_payload_entry((const UINT8 *)(UINT64)fv_base);
    if (entry_off == 0xFFFFFFFFu) {
        serial_puts("ERROR: payload PE entry point not found.\n");
        for (;;) __asm__("hlt");
    }
    serial_puts("Payload entry offset: "); serial_put_hex64(entry_off); serial_puts("\n");

    build_ctx ctx = {
        .payload_base = fv_base,
        .payload_size = mod_size,
        .hob_base     = hob_base,
        .hob_size     = hob_size,
        .acpi_rsdp    = rsdp,
        .smbios_ep    = smbios,
        .mmap         = mmap,
        .mem_top      = mem_top,
        .mem_bottom   = mem_bottom,
    };
    void *hoblist = build_hobs(&ctx);
    serial_puts("HOB list built at: "); serial_put_hex64((UINT64)hoblist);
    serial_puts("\n");

    /* Dump the SBL memory map HOB we just built so we can verify it's what
     * the payload will see. */
    {
        UINT8 *h = (UINT8 *)hoblist;
        UINT32 off = 0;
        while (off < hob_size) {
            EFI_HOB_GENERIC_HEADER *g = (EFI_HOB_GENERIC_HEADER *)(h + off);
            if (g->HobType == EFI_HOB_TYPE_END_OF_HOB_LIST) break;
            if (g->HobType == EFI_HOB_TYPE_GUID_EXTENSION) {
                EFI_HOB_GUID_TYPE *gh = (EFI_HOB_GUID_TYPE *)g;
                if (mem_eq(&gh->Name, &gLoaderMemoryMapInfoGuid, sizeof(EFI_GUID))) {
                    MEMORY_MAP_INFO *mi = (MEMORY_MAP_INFO *)(gh + 1);
                    serial_puts("SBL memmap HOB found, count=");
                    serial_put_dec(mi->Count); serial_puts(":\n");
                    for (UINT32 j = 0; j < mi->Count && j < 16; j++) {
                        serial_puts("  base="); serial_put_hex64(mi->Entry[j].Base);
                        serial_puts(" size="); serial_put_hex64(mi->Entry[j].Size);
                        serial_puts(" t="); serial_put_dec(mi->Entry[j].Type);
                        serial_puts("\n");
                    }
                    break;
                }
            }
            if (g->HobLength == 0) { serial_puts("HobLength=0!\n"); break; }
            off += g->HobLength;
        }
    }

    UINT64 entry = fv_base + entry_off;
    UINT64 newsp = hob_base + hob_size - 0x1000;
    newsp &= ~0xFull;

    serial_puts("Jumping to payload entry=");
    serial_put_hex64(entry);
    serial_puts(" stack=");
    serial_put_hex64(newsp);
    serial_puts("\n");

    JumpToPayload(newsp, (UINT64)hoblist, entry);
    /* not reached */
    for (;;) __asm__("hlt");
}
