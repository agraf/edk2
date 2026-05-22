/** @file
 * EspBoot stage 2 main: GPT -> FAT16/32 -> ELF -> Multiboot2 hand-off.
 *
 * Runs in 32-bit protected mode (set up by stage2_entry.S), with a flat
 * 4 GiB code/data segment, stack at 0x90000, identity-mapped physical
 * RAM, paging OFF.
 *
 * Flow:
 *   1. Find the boot drive and read LBA 1 (GPT header) -> verify sig.
 *   2. Walk GPT entries in LBA 2..33 and pick the first ESP (type GUID
 *      C12A7328-F81F-11D2-BA4B-00A0C93EC93B).
 *   3. Read the FAT boot sector at the ESP's first LBA, work out
 *      whether it's FAT16 or FAT32, compute FAT/root/data offsets.
 *   4. Open /EFI/AMAZON/CHAINBIO.ELF and /EFI/AMAZON/PAYLOAD.FD.
 *   5. ELF: parse the PE32+/ELF64 header, copy PT_LOAD segments to
 *      their physical addresses, remember the entry point (via the ELF
 *      header's e_entry).  Multiboot2 spec says the entry is taken from
 *      the multiboot_header's address tags or e_entry; ChainloadBios
 *      uses e_entry pointing at _start (our 32-bit landing pad).
 *   6. Payload: copy raw bytes to a known physical address (default
 *      0x800000 -- same as ChainloadBios's CopyPayloadToReservedRegion
 *      target).
 *   7. Build a Multiboot2 info structure with:
 *        MULTIBOOT_TAG_TYPE_MMAP  - E820 from BIOS INT 0x15
 *        MULTIBOOT_TAG_TYPE_MODULE - one entry pointing at the payload
 *        MULTIBOOT_TAG_TYPE_END
 *      ChainloadBios falls back to a low-mem RSDP scan if no ACPI tag
 *      is provided, so we don't bother hand-rolling that.
 *   8. mb2_handoff(entry, info_phys).
 *
 * Memory map at hand-off (all physical, paging off):
 *
 *   0x00000..0x004FF   IVT / BDA  (BIOS owned)
 *   0x00500..0x005FF   E820 bounce buffer (used during stage 2 only)
 *   0x00600..0x00FFF   DAP + e820 entry scratch (stage 2 only)
 *   0x01000..0x04FFF   Disk read bounce buffer (stage 2 only)
 *   0x07C00..0x07DFF   MBR (still here, harmless)
 *   0x07E00..0x0BBFF   Stage 2 image (~15 KiB)
 *   0x10000..0x1FFFF   FAT cluster scratch + dir scratch (stage 2 only)
 *   0x20000..0x7FFFF   Free
 *   0x80000..0x9FBFF   stage2 stack + small scratch (stage 2 only)
 *   0x100000..        ChainloadBios.elf PT_LOAD destination (per ELF)
 *   0x800000..        UEFIPAYLOAD.fd raw bytes
 *   ...
 *
 * Once we hand off to ChainloadBios, our 0x500..0x4FFF + 0x10000..0x1FFFF
 * scratch areas become "free" again -- the chainloader doesn't reference
 * them.  The chainloader's HOB list will mark its own load region and the
 * payload region as reserved.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stdint.h>
#include <stddef.h>

/* ------------------------------------------------------------------ */
/*  Trampolines provided by stage2_entry.S                             */
/* ------------------------------------------------------------------ */

extern int bios_int13_read_lba(uint8_t drive, uint64_t lba,
                               uint16_t count, void *dst);
extern int bios_int15_e820(uint32_t *contp, void *entry_out);
extern void __attribute__((noreturn))
mb2_handoff(uint32_t entry_eip, uint32_t mb2_info_phys);
extern uint8_t boot_drive;

/* ------------------------------------------------------------------ */
/*  Tiny libc                                                          */
/* ------------------------------------------------------------------ */

static void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    while (n--) *d++ = *s++;
    return dst;
}

static void *memset(void *dst, int v, size_t n)
{
    uint8_t *d = dst;
    while (n--) *d++ = (uint8_t)v;
    return dst;
}

static int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    while (n--) {
        if (*x != *y) return *x - *y;
        x++; y++;
    }
    return 0;
}

static size_t strlen(const char *s)
{
    size_t n = 0;
    while (*s++) n++;
    return n;
}

/* ------------------------------------------------------------------ */
/*  Serial port debug output (0x3F8 / COM1)                            */
/*                                                                     */
/*  Works on QEMU and EC2 virt.  EC2 metal routes 0x3F8 to the BMC --  */
/*  on metal, stage 2 prints will be invisible (but the chainloader    */
/*  will detect the PCIe UART once it's running, so we recover early). */
/* ------------------------------------------------------------------ */

#define COM1 0x3F8

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t r;
    __asm__ volatile ("inb %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}

static void serial_init(void)
{
    outb(COM1 + 1, 0x00);   /* IER: disable interrupts */
    outb(COM1 + 3, 0x80);   /* LCR: DLAB on */
    outb(COM1 + 0, 0x01);   /* DLL: divisor lo (115200) */
    outb(COM1 + 1, 0x00);   /* DLM: divisor hi */
    outb(COM1 + 3, 0x03);   /* LCR: 8N1 */
    outb(COM1 + 2, 0xC7);   /* FCR: enable FIFO, clear, 14-byte threshold */
    outb(COM1 + 4, 0x0B);   /* MCR: DTR + RTS + OUT2 */
}

static void serial_putc(char c)
{
    if (c == '\n') {
        while (!(inb(COM1 + 5) & 0x20)) ;
        outb(COM1, '\r');
    }
    while (!(inb(COM1 + 5) & 0x20)) ;
    outb(COM1, c);
}

static void puts(const char *s)
{
    while (*s) serial_putc(*s++);
}

static void puthex64(uint64_t v)
{
    serial_putc('0'); serial_putc('x');
    for (int i = 60; i >= 0; i -= 4) {
        uint8_t n = (v >> i) & 0xF;
        serial_putc(n < 10 ? '0' + n : 'a' + n - 10);
    }
}

static void puthex32(uint32_t v)
{
    serial_putc('0'); serial_putc('x');
    for (int i = 28; i >= 0; i -= 4) {
        uint8_t n = (v >> i) & 0xF;
        serial_putc(n < 10 ? '0' + n : 'a' + n - 10);
    }
}

static void putdec(uint32_t v)
{
    char buf[12]; int i = 0;
    if (!v) { serial_putc('0'); return; }
    while (v) { buf[i++] = '0' + (v % 10); v /= 10; }
    while (i--) serial_putc(buf[i]);
}

static __attribute__((noreturn)) void die(const char *msg)
{
    puts("EspBoot FATAL: ");
    puts(msg);
    puts("\n");
    while (1) __asm__ volatile ("hlt");
}

/* ------------------------------------------------------------------ */
/*  Disk I/O wrapper                                                   */
/* ------------------------------------------------------------------ */

static void disk_read(uint64_t lba, uint16_t count, void *dst)
{
    /* The trampoline caps at 32 sectors per call; we loop. */
    uint8_t *d = dst;
    while (count) {
        uint16_t chunk = count > 32 ? 32 : count;
        int rc = bios_int13_read_lba(boot_drive, lba, chunk, d);
        if (rc) {
            puts("disk_read: BIOS rc=");
            puthex32(rc);
            puts(" lba=");
            puthex64(lba);
            puts("\n");
            die("disk read failed");
        }
        lba    += chunk;
        d      += (uint32_t)chunk * 512;
        count  -= chunk;
    }
}

/* ------------------------------------------------------------------ */
/*  GPT parsing                                                        */
/* ------------------------------------------------------------------ */

#pragma pack(push, 1)
struct gpt_header {
    char     sig[8];                 /* "EFI PART" */
    uint32_t revision;
    uint32_t hdr_size;
    uint32_t hdr_crc32;
    uint32_t reserved;
    uint64_t my_lba;
    uint64_t alt_lba;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint8_t  disk_guid[16];
    uint64_t entries_lba;
    uint32_t num_entries;
    uint32_t entry_size;
    uint32_t entries_crc32;
};

struct gpt_entry {
    uint8_t  type_guid[16];
    uint8_t  unique_guid[16];
    uint64_t first_lba;
    uint64_t last_lba;
    uint64_t attributes;
    uint16_t name[36];               /* UTF-16LE */
};
#pragma pack(pop)

/* ESP type GUID: C12A7328-F81F-11D2-BA4B-00A0C93EC93B
 * On disk (mixed-endian):
 *   28 73 2A C1   1F F8   D2 11   BA 4B 00 A0 C9 3E C9 3B */
static const uint8_t esp_guid[16] = {
    0x28, 0x73, 0x2A, 0xC1,  0x1F, 0xF8,  0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0,  0xC9, 0x3E, 0xC9, 0x3B,
};

static int find_esp(uint64_t *esp_lba_out, uint64_t *esp_size_out)
{
    static uint8_t hdr_buf[512] __attribute__((aligned(4)));
    static uint8_t entry_buf[512] __attribute__((aligned(4)));

    disk_read(1, 1, hdr_buf);
    struct gpt_header *hdr = (struct gpt_header *)hdr_buf;
    if (memcmp(hdr->sig, "EFI PART", 8) != 0) {
        puts("GPT: bad sig: ");
        for (int i = 0; i < 8; i++) serial_putc(hdr->sig[i]);
        puts("\n");
        return -1;
    }
    if (hdr->entry_size < sizeof(struct gpt_entry) ||
        hdr->entry_size > 512) {
        puts("GPT: weird entry_size=");
        putdec(hdr->entry_size); puts("\n");
        return -1;
    }

    uint32_t total = hdr->num_entries;
    uint32_t per_sector = 512 / hdr->entry_size;
    uint64_t lba = hdr->entries_lba;

    for (uint32_t i = 0; i < total; ) {
        disk_read(lba++, 1, entry_buf);
        for (uint32_t j = 0; j < per_sector && i < total; j++, i++) {
            struct gpt_entry *e =
                (struct gpt_entry *)(entry_buf + j * hdr->entry_size);
            if (memcmp(e->type_guid, esp_guid, 16) == 0) {
                *esp_lba_out  = e->first_lba;
                *esp_size_out = e->last_lba - e->first_lba + 1;
                return 0;
            }
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/*  FAT (FAT16 + FAT32) reader                                         */
/* ------------------------------------------------------------------ */

#pragma pack(push, 1)
struct fat_bpb {
    uint8_t  jmp[3];
    uint8_t  oem[8];
    uint16_t bytes_per_sector;
    uint8_t  sectors_per_cluster;
    uint16_t reserved_sectors;
    uint8_t  num_fats;
    uint16_t root_entries;
    uint16_t total_sectors_16;
    uint8_t  media;
    uint16_t fat_size_16;
    uint16_t sectors_per_track;
    uint16_t num_heads;
    uint32_t hidden_sectors;
    uint32_t total_sectors_32;
    union {
        struct {
            uint8_t  drive_num;
            uint8_t  reserved;
            uint8_t  boot_sig;
            uint32_t volume_id;
            uint8_t  volume_label[11];
            uint8_t  fs_type[8];     /* "FAT16   " */
        } fat16;
        struct {
            uint32_t fat_size_32;
            uint16_t flags;
            uint16_t version;
            uint32_t root_cluster;
            uint16_t fs_info;
            uint16_t backup_boot;
            uint8_t  reserved[12];
            uint8_t  drive_num;
            uint8_t  reserved2;
            uint8_t  boot_sig;
            uint32_t volume_id;
            uint8_t  volume_label[11];
            uint8_t  fs_type[8];     /* "FAT32   " */
        } fat32;
    };
};

struct fat_dirent {
    uint8_t  name[11];               /* 8.3, space-padded, upper-case */
    uint8_t  attr;
    uint8_t  reserved;
    uint8_t  ctime_tenth;
    uint16_t ctime;
    uint16_t cdate;
    uint16_t adate;
    uint16_t cluster_hi;
    uint16_t mtime;
    uint16_t mdate;
    uint16_t cluster_lo;
    uint32_t size;
};
#pragma pack(pop)

#define ATTR_DIR  0x10
#define ATTR_LFN  0x0F
#define ATTR_VOL  0x08

struct fat_state {
    uint64_t part_lba;               /* partition first LBA */
    uint32_t bytes_per_sector;
    uint32_t sectors_per_cluster;
    uint32_t fat_lba;                /* first FAT sector (relative to disk) */
    uint32_t fat_sectors;
    uint32_t root_lba;               /* FAT12/16 root dir; FAT32 unused */
    uint32_t root_sectors;           /* FAT12/16 only */
    uint32_t data_lba;               /* first data sector */
    uint32_t root_cluster;           /* FAT32 only */
    int      is_fat32;
};

static int fat_init(uint64_t part_lba, struct fat_state *fs)
{
    static uint8_t bs_buf[512] __attribute__((aligned(4)));
    disk_read(part_lba, 1, bs_buf);
    struct fat_bpb *b = (struct fat_bpb *)bs_buf;

    if (b->bytes_per_sector != 512) {
        puts("FAT: bytes/sec="); putdec(b->bytes_per_sector); puts("\n");
        return -1;
    }
    if (!b->sectors_per_cluster) return -1;
    if (b->num_fats < 1 || b->num_fats > 2) return -1;

    uint32_t fat_size = b->fat_size_16 ? b->fat_size_16
                                       : b->fat32.fat_size_32;
    uint32_t total    = b->total_sectors_16 ? b->total_sectors_16
                                            : b->total_sectors_32;
    uint32_t root_dir_sectors =
        ((b->root_entries * 32) + (b->bytes_per_sector - 1))
        / b->bytes_per_sector;
    uint32_t data_sectors = total - (b->reserved_sectors
                                     + b->num_fats * fat_size
                                     + root_dir_sectors);
    uint32_t cluster_count = data_sectors / b->sectors_per_cluster;

    fs->part_lba            = part_lba;
    fs->bytes_per_sector    = b->bytes_per_sector;
    fs->sectors_per_cluster = b->sectors_per_cluster;
    fs->fat_lba             = part_lba + b->reserved_sectors;
    fs->fat_sectors         = fat_size;
    fs->root_lba            = fs->fat_lba + b->num_fats * fat_size;
    fs->root_sectors        = root_dir_sectors;
    fs->data_lba            = fs->root_lba + root_dir_sectors;
    fs->is_fat32            = (cluster_count >= 65525);
    fs->root_cluster        = fs->is_fat32 ? b->fat32.root_cluster : 0;
    return 0;
}

static uint32_t cluster_to_lba(const struct fat_state *fs, uint32_t cluster)
{
    return fs->data_lba + (cluster - 2) * fs->sectors_per_cluster;
}

/* Read the FAT entry for `cluster`.  Caches FAT sectors in a small buffer. */
static uint32_t fat_next(const struct fat_state *fs, uint32_t cluster)
{
    static uint8_t fat_buf[512] __attribute__((aligned(4)));
    static uint32_t cached_lba = 0xFFFFFFFF;

    uint32_t fat_offset = fs->is_fat32 ? cluster * 4 : cluster * 2;
    uint32_t fat_lba = fs->fat_lba + fat_offset / 512;
    uint32_t off     = fat_offset % 512;

    if (cached_lba != fat_lba) {
        disk_read(fat_lba, 1, fat_buf);
        cached_lba = fat_lba;
    }
    if (fs->is_fat32) {
        uint32_t v = *(uint32_t *)(fat_buf + off) & 0x0FFFFFFF;
        return v;
    } else {
        uint32_t v = *(uint16_t *)(fat_buf + off);
        if (v >= 0xFFF8) v |= 0x0FFFFF00;       /* normalise EOC */
        return v;
    }
}

/* Build an 8.3 name buffer from a path component.  Component is one
 * segment between '/'s (e.g. "EFI", "PAYLOAD.FD").  Outputs 11 bytes
 * upper-case, space-padded.  Returns 0 on success. */
static int make_83(const char *comp, size_t len, uint8_t out[11])
{
    memset(out, ' ', 11);
    size_t i = 0, j = 0;
    while (i < len && comp[i] != '.' && j < 8) {
        char c = comp[i++];
        if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
        out[j++] = c;
    }
    /* Skip rest of base if any (truncate beyond 8 chars before dot). */
    while (i < len && comp[i] != '.') i++;
    if (i < len && comp[i] == '.') i++;
    j = 8;
    while (i < len && j < 11) {
        char c = comp[i++];
        if (c >= 'a' && c <= 'z') c = c - 'a' + 'A';
        out[j++] = c;
    }
    return 0;
}

/* Cluster-chain reader: read up to `max_bytes` of file (starting from
 * `start_cluster`) into `dst`.  Returns bytes actually copied. */
static uint32_t read_chain(const struct fat_state *fs,
                           uint32_t start_cluster,
                           uint8_t *dst, uint32_t max_bytes)
{
    uint32_t cluster = start_cluster;
    uint32_t bytes_per_cluster = fs->bytes_per_sector
                                 * fs->sectors_per_cluster;
    uint32_t copied = 0;
    while (copied < max_bytes && cluster < (fs->is_fat32 ? 0x0FFFFFF8
                                                         : 0xFFF8)) {
        uint32_t lba = cluster_to_lba(fs, cluster);
        uint32_t want = max_bytes - copied;
        if (want > bytes_per_cluster) want = bytes_per_cluster;
        uint32_t whole_sec = want / 512;
        uint32_t tail      = want % 512;
        if (whole_sec) {
            disk_read(lba, whole_sec, dst + copied);
            copied += whole_sec * 512;
            lba    += whole_sec;
        }
        if (tail) {
            static uint8_t sec[512] __attribute__((aligned(4)));
            disk_read(lba, 1, sec);
            memcpy(dst + copied, sec, tail);
            copied += tail;
        }
        cluster = fat_next(fs, cluster);
    }
    return copied;
}

/* Scan a directory for a name; returns starting cluster and size, or -1.
 * `dir_cluster` == 0 means the FAT12/16 fixed-size root directory. */
static int dir_lookup(const struct fat_state *fs, uint32_t dir_cluster,
                      const uint8_t name[11],
                      uint32_t *cluster_out, uint32_t *size_out,
                      uint8_t *attr_out)
{
    static uint8_t buf[512] __attribute__((aligned(4)));

    if (dir_cluster == 0) {
        /* FAT16 root */
        uint32_t lba = fs->root_lba;
        uint32_t sectors = fs->root_sectors;
        for (uint32_t s = 0; s < sectors; s++) {
            disk_read(lba + s, 1, buf);
            for (uint32_t i = 0; i < 512; i += 32) {
                struct fat_dirent *de = (struct fat_dirent *)(buf + i);
                if (de->name[0] == 0) return -1;       /* end of dir */
                if ((uint8_t)de->name[0] == 0xE5) continue;  /* deleted */
                if ((de->attr & ATTR_LFN) == ATTR_LFN) continue; /* LFN */
                if (de->attr & ATTR_VOL) continue;
                if (memcmp(de->name, name, 11) == 0) {
                    *cluster_out = ((uint32_t)de->cluster_hi << 16)
                                   | de->cluster_lo;
                    *size_out    = de->size;
                    *attr_out    = de->attr;
                    return 0;
                }
            }
        }
        return -1;
    } else {
        /* FAT32-style cluster-chained directory (also valid for any
         * subdirectory in FAT16). */
        uint32_t cluster = dir_cluster;
        uint32_t bytes_per_cluster = fs->bytes_per_sector
                                     * fs->sectors_per_cluster;
        while (cluster < (fs->is_fat32 ? 0x0FFFFFF8 : 0xFFF8)) {
            uint32_t lba = cluster_to_lba(fs, cluster);
            for (uint32_t s = 0; s < fs->sectors_per_cluster; s++) {
                disk_read(lba + s, 1, buf);
                for (uint32_t i = 0; i < 512; i += 32) {
                    struct fat_dirent *de =
                        (struct fat_dirent *)(buf + i);
                    if (de->name[0] == 0) return -1;
                    if ((uint8_t)de->name[0] == 0xE5) continue;
                    if ((de->attr & ATTR_LFN) == ATTR_LFN) continue;
                    if (de->attr & ATTR_VOL) continue;
                    if (memcmp(de->name, name, 11) == 0) {
                        *cluster_out = ((uint32_t)de->cluster_hi << 16)
                                       | de->cluster_lo;
                        *size_out    = de->size;
                        *attr_out    = de->attr;
                        return 0;
                    }
                }
            }
            (void)bytes_per_cluster;
            cluster = fat_next(fs, cluster);
        }
        return -1;
    }
}

/* Open an absolute path like "/EFI/AMAZON/CHAINBIO.ELF".  Returns
 * starting cluster and size on success. */
static int fat_open(const struct fat_state *fs, const char *path,
                    uint32_t *cluster_out, uint32_t *size_out)
{
    if (*path == '/') path++;
    uint32_t cur_dir = fs->is_fat32 ? fs->root_cluster : 0;
    while (*path) {
        const char *slash = path;
        while (*slash && *slash != '/') slash++;
        size_t complen = slash - path;
        uint8_t name[11];
        make_83(path, complen, name);

        uint32_t cl, sz;
        uint8_t  attr;
        if (dir_lookup(fs, cur_dir, name, &cl, &sz, &attr) != 0) {
            return -1;
        }
        if (*slash == '/') {
            if (!(attr & ATTR_DIR)) return -1;
            cur_dir = cl;
            path = slash + 1;
        } else {
            if (attr & ATTR_DIR) return -1;
            *cluster_out = cl;
            *size_out    = sz;
            return 0;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/*  ELF64 loader                                                       */
/*                                                                     */
/*  ChainloadBios.elf is a 64-bit ELF with PT_LOAD segments at low      */
/*  physical addresses (typically 0x100000+).  We load PT_LOAD into      */
/*  p_paddr and remember e_entry as the 32-bit entry (per multiboot2,    */
/*  if e_entry32 isn't separately specified).                            */
/*                                                                     */
/*  ChainloadBios's start.S is .code32 at the multiboot2 entry, so      */
/*  ELF64.e_entry equals that entry.  We just truncate to 32 bits.       */
/* ------------------------------------------------------------------ */

#pragma pack(push, 1)
struct elf64_ehdr {
    uint8_t  ident[16];
    uint16_t type;
    uint16_t machine;
    uint32_t version;
    uint64_t entry;
    uint64_t phoff;
    uint64_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct elf64_phdr {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t align;
};
#pragma pack(pop)

#define PT_LOAD 1

/* Load the ELF (file image at `image`, total size `size`) and return its
 * 32-bit entry-point address.  Segments are copied to p_paddr (truncated
 * to 32 bits since we run in 32-bit PM with paging off). */
static uint32_t elf_load(const uint8_t *image, uint32_t size)
{
    if (size < sizeof(struct elf64_ehdr)) die("ELF: too small");
    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)image;
    static const uint8_t magic[5] = { 0x7F, 'E', 'L', 'F', 2 /* 64-bit */ };
    if (memcmp(eh->ident, magic, 5) != 0) die("ELF: bad magic");

    const struct elf64_phdr *ph =
        (const struct elf64_phdr *)(image + (uint32_t)eh->phoff);
    for (uint32_t i = 0; i < eh->phnum; i++) {
        const struct elf64_phdr *p = &ph[i];
        if (p->type != PT_LOAD) continue;
        uint32_t paddr  = (uint32_t)p->paddr;
        uint32_t filesz = (uint32_t)p->filesz;
        uint32_t memsz  = (uint32_t)p->memsz;
        uint32_t off    = (uint32_t)p->offset;
        puts("  PT_LOAD paddr="); puthex32(paddr);
        puts(" filesz=");        puthex32(filesz);
        puts(" memsz=");         puthex32(memsz);
        puts("\n");
        memcpy((void *)(uintptr_t)paddr, image + off, filesz);
        if (memsz > filesz) {
            memset((void *)(uintptr_t)(paddr + filesz),
                   0, memsz - filesz);
        }
    }
    return (uint32_t)eh->entry;
}

/* ------------------------------------------------------------------ */
/*  Multiboot2 information block builder                               */
/*                                                                     */
/*  Spec: https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html */
/*                                                                     */
/*  Total layout:                                                       */
/*    +0  total_size (uint32)                                            */
/*    +4  reserved   (uint32 = 0)                                        */
/*    +8  tags...    (each 8-byte aligned)                               */
/*        TAG_MMAP                                                       */
/*        TAG_MODULE  (one)                                              */
/*        TAG_END                                                        */
/* ------------------------------------------------------------------ */

#define MB2_TAG_END     0
#define MB2_TAG_MODULE  3
#define MB2_TAG_MMAP    6

#pragma pack(push, 1)
struct mb2_tag {
    uint32_t type;
    uint32_t size;
};
struct mb2_mmap {
    uint32_t type;        /* 6 */
    uint32_t size;
    uint32_t entry_size;  /* 24 */
    uint32_t entry_version; /* 0 */
    /* entries[] follow */
};
struct mb2_mmap_entry {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t reserved;
};
struct mb2_module {
    uint32_t type;        /* 3 */
    uint32_t size;
    uint32_t mod_start;
    uint32_t mod_end;
    /* string follows */
};
struct e820_entry {
    uint64_t base;
    uint64_t length;
    uint32_t type;
    uint32_t attrs;          /* ACPI 3.0 extended attributes */
};
#pragma pack(pop)

static uint32_t align8(uint32_t x) { return (x + 7) & ~7u; }

/* Build the MB2 info block at `dst` (32-byte aligned).  Returns size in bytes. */
static uint32_t build_mb2_info(uint8_t *dst, uint32_t payload_phys,
                               uint32_t payload_size)
{
    uint32_t off = 8;     /* room for total_size + reserved at +0 */

    /* ----- Memory map tag ----- */
    {
        struct mb2_mmap *m = (struct mb2_mmap *)(dst + off);
        m->type = MB2_TAG_MMAP;
        m->entry_size = sizeof(struct mb2_mmap_entry);
        m->entry_version = 0;
        uint32_t entries_off = off + sizeof(struct mb2_mmap);
        uint32_t n = 0;
        uint32_t cont = 0;
        struct e820_entry e;
        do {
            if (bios_int15_e820(&cont, &e) != 0) {
                puts("e820: BIOS error\n");
                break;
            }
            struct mb2_mmap_entry *out =
                (struct mb2_mmap_entry *)(dst + entries_off
                                          + n * sizeof(struct mb2_mmap_entry));
            out->base = e.base;
            out->length = e.length;
            out->type = e.type;
            out->reserved = 0;
            n++;
        } while (cont != 0);
        m->size = sizeof(struct mb2_mmap)
                  + n * sizeof(struct mb2_mmap_entry);
        off += m->size;
        off  = align8(off);
        puts("MB2: e820 entries="); putdec(n); puts("\n");
    }

    /* ----- Module tag (the payload) ----- */
    {
        struct mb2_module *m = (struct mb2_module *)(dst + off);
        m->type = MB2_TAG_MODULE;
        m->mod_start = payload_phys;
        m->mod_end   = payload_phys + payload_size;
        const char *name = "PAYLOAD.FD";
        size_t namelen = strlen(name) + 1;
        memcpy((char *)(m + 1), name, namelen);
        m->size = sizeof(struct mb2_module) + namelen;
        off += m->size;
        off  = align8(off);
    }

    /* ----- End tag ----- */
    {
        struct mb2_tag *t = (struct mb2_tag *)(dst + off);
        t->type = MB2_TAG_END;
        t->size = 8;
        off += 8;
    }

    /* Header. */
    *(uint32_t *)(dst + 0) = off;     /* total_size */
    *(uint32_t *)(dst + 4) = 0;       /* reserved */

    return off;
}

/* ------------------------------------------------------------------ */
/*  Main                                                               */
/* ------------------------------------------------------------------ */

#define CHAINLOADER_PATH "/EFI/AMAZON/CHAINBIO.ELF"
#define PAYLOAD_PATH     "/EFI/AMAZON/PAYLOAD.FD"

#define CHAINLOADER_SCRATCH 0x00200000   /* 2 MiB: temporary file image */
#define PAYLOAD_LOAD_ADDR   0x00800000   /* 8 MiB: where ChainloadBios looks */
#define MB2_INFO_ADDR       0x00080000   /* 512 KiB: low scratch */

void __attribute__((noreturn)) stage2_main(void)
{
    serial_init();
    puts("\n=== EspBoot stage 2 ===\n");
    puts("boot_drive=");
    puthex32(boot_drive);
    puts("\n");

    /* 1. Locate ESP via GPT. */
    uint64_t esp_lba = 0, esp_size = 0;
    if (find_esp(&esp_lba, &esp_size) != 0)
        die("no ESP found in GPT");
    puts("ESP at LBA="); puthex64(esp_lba);
    puts(" size_sec=");  puthex64(esp_size);
    puts("\n");

    /* 2. Mount FAT. */
    static struct fat_state fs;
    if (fat_init(esp_lba, &fs) != 0) die("FAT init failed");
    puts("FAT type=");
    puts(fs.is_fat32 ? "FAT32" : "FAT16");
    puts(" sec/cluster="); putdec(fs.sectors_per_cluster);
    puts(" data_lba=");    puthex32(fs.data_lba);
    puts("\n");

    /* 3. Open and load chainloader. */
    uint32_t cl_cluster, cl_size;
    if (fat_open(&fs, CHAINLOADER_PATH, &cl_cluster, &cl_size) != 0)
        die("CHAINBIO.ELF not found");
    puts("CHAINBIO.ELF: cluster="); puthex32(cl_cluster);
    puts(" size=");                 putdec(cl_size); puts("\n");
    if (cl_size == 0) die("chainloader is empty");
    if (cl_size > 0x00400000) die("chainloader too big (>4 MiB)");

    uint32_t got = read_chain(&fs, cl_cluster,
                              (uint8_t *)CHAINLOADER_SCRATCH, cl_size);
    if (got != cl_size) die("short read on chainloader");
    puts("Read chainloader OK\n");

    uint32_t entry = elf_load((const uint8_t *)CHAINLOADER_SCRATCH, cl_size);
    puts("Chainloader entry="); puthex32(entry); puts("\n");

    /* 4. Open and load payload. */
    uint32_t pl_cluster, pl_size;
    if (fat_open(&fs, PAYLOAD_PATH, &pl_cluster, &pl_size) != 0)
        die("PAYLOAD.FD not found");
    puts("PAYLOAD.FD: cluster="); puthex32(pl_cluster);
    puts(" size=");               putdec(pl_size); puts("\n");
    if (pl_size == 0) die("payload is empty");

    got = read_chain(&fs, pl_cluster,
                     (uint8_t *)PAYLOAD_LOAD_ADDR, pl_size);
    if (got != pl_size) die("short read on payload");
    puts("Read payload OK\n");

    /* 5. Build MB2 info. */
    uint32_t info_size = build_mb2_info((uint8_t *)MB2_INFO_ADDR,
                                        PAYLOAD_LOAD_ADDR, pl_size);
    puts("MB2 info @"); puthex32(MB2_INFO_ADDR);
    puts(" size=");     putdec(info_size); puts("\n");

    /* 6. Hand off. */
    puts("Jumping to chainloader...\n\n");
    mb2_handoff(entry, MB2_INFO_ADDR);
}
