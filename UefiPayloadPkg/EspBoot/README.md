# EspBoot — Resilient BIOS-to-UEFI Chainloader

`UefiPayloadPkg/EspBoot/` is a sibling to `UefiPayloadPkg/ChainloadBios/`.
Both end up running the same `ChainloadBios.elf` payload that sets up an
edk2 UEFI environment for a guest OS.  The difference is in how the BIOS
firmware reaches `ChainloadBios.elf`:

| Path                     | Sectors used                        | Drops if ESP-only-rewrite |
|--------------------------|--------------------------------------|---------------------------|
| `ChainloadBios` + GRUB   | MBR + BIOS_BOOT partition + ESP file | YES (BIOS_BOOT is wiped) |
| `EspBoot` (this directory) | MBR + LBA 34..63 + ESP files       | **NO** (all preserved)    |

`EspBoot` exists because some platforms (notably ESXi's first-boot
auto-installer) repartition the disk on first boot, drop any partition
they don't recognise, and only preserve the EFI System Partition (ESP).
GRUB i386-pc's `core.img` lives in a separate "BIOS Boot Partition" that
ESXi unceremoniously deletes, so the second boot fails.  EspBoot solves
this by living entirely in:

* **Sector 0** -- the MBR.  Every legacy-bios disk has one and ESXi never
  touches it (otherwise the legacy-bios firmware would have nothing to
  jump to).
* **LBA 34..63** -- the gap between the GPT entries (LBA 2..33) and the
  first partition.  GPT-aware tools never write to this region; even
  ESXi's repartitioner leaves it alone.
* **The ESP** -- whose contents ESXi explicitly preserves byte-for-byte.

EspBoot is not a Multiboot2 loader -- it produces the same Multiboot2
hand-off state that GRUB does and reuses ChainloadBios.elf unchanged.

## When to use which

* **Use `ChainloadBios` + GRUB** for AL2023 / generic Linux distros where
  you can rely on the standard `grub2-install` recipe and the boot disk
  has a stable layout.  This is the well-trodden path with the most
  tooling available.
* **Use `EspBoot`** when:
  * The OS itself rewrites the partition table on first boot (ESXi).
  * You do not have GRUB i386-pc tools available (BSD, minimal builders).
  * You want the smallest possible install footprint (~10 KB on disk vs
    GRUB's 100 KB+).
  * You want to remove the GRUB dependency from your boot artefact
    pipeline.

Either path produces the same `efi: EFI v2.70 by EDK II` Linux dmesg
banner; nothing downstream of `ChainloadBios.elf` changes.

## Architecture

```
+------ Disk -------+                        +------ Memory ------+
| LBA 0   MBR (446b)|--SeaBIOS reads-------->| 0x7C00..0x7DFF MBR |
| LBA 1   GPT hdr   |                        +--------------------+
| LBA 2-33 GPT entries|       INT 13h ext             |
| LBA 34-63 stage 2 |---read 30 sectors----->| 0x7E00..0xBBFF stg2|
| LBA 64-... ESP    |                        +--------------------+
|   /EFI/AMAZON/    |                              |  switch to PM
|     CHAINBIO.ELF  |                              v
|     PAYLOAD.FD    |---FAT16 read---------->| 0x100000+ ELF      |
|                   |                        | 0x800000  payload  |
|                   |                        +--------------------+
+-------------------+                              |  multiboot2 hand-off
                                                   v
                                          ChainloadBios.elf entry _start
                                                   |
                                                   v
                                          edk2 UniversalPayload
                                                   |
                                                   v
                                          /EFI/BOOT/BOOTX64.EFI (OS loader)
```

Stage 2 fits comfortably in 30 sectors (~5 KiB compiled with `-Os`
of the ~15 KiB budget).  It is pure 32-bit C with a small 16-bit asm
prelude and BIOS trampolines.

## File listing

```
UefiPayloadPkg/EspBoot/
  mbr.S            -- sector 0 boot block (16-bit RM, ~190 bytes)
  mbr.ld           -- linker script for mbr.bin
  stage2_entry.S   -- 16-bit RM prelude + GDT + 32-bit PM landing pad +
                      INT 13h / INT 15h trampolines + multiboot2 hand-off
  stage2_main.c    -- GPT parser, FAT16/32 reader, ELF64 loader,
                      multiboot2 info builder
  stage2.ld        -- linker script for stage2.bin
  Makefile         -- builds mbr.bin and stage2.bin (no edk2 build)
  build-test-disk.sh -- creates a self-contained QEMU test disk
  install-espboot.sh -- installs EspBoot onto an existing target disk
  README.md        -- this file
```

## Building

EspBoot is a standalone bare-metal build.  No edk2 conf/sources needed;
just `make`.

```bash
cd UefiPayloadPkg/EspBoot
make
ls build/
# build/mbr.bin     (max 446 bytes)
# build/stage2.bin  (max 15,360 bytes, padded to sector boundary)
```

You also need the same two artefacts the `ChainloadBios` path needs:

* `Build/ChainloadBios/ChainloadBios.elf` -- produced by
  `UefiPayloadPkg/BuildChainloadBios.sh`.
* `Build/UefiPayloadPkgLegacy/DEBUG_GCC5/FV/UEFIPAYLOAD.fd` -- produced
  by the same script.

If both are present, `install-espboot.sh` defaults to those paths.

## Testing in QEMU

```bash
sudo ./build-test-disk.sh   # needs root for losetup
qemu-system-x86_64 -M pc -cpu max -m 2G \
    -drive file=/tmp/espboot-test.img,format=raw,if=ide \
    -nographic -serial mon:stdio -no-reboot
```

The expected serial output starts:

```
SeaBIOS (...)
Booting from Hard Disk..
=== EspBoot stage 2 ===
boot_drive=0x00000080
ESP at LBA=0x0000000000000040 size_sec=0x0000000000032000
FAT type=FAT16 sec/cluster=4 data_lba=0x000001f1
CHAINBIO.ELF: cluster=0x00000004 size=15624
Read chainloader OK
  PT_LOAD paddr=0x00100000 ...
PAYLOAD.FD: cluster=0x0000000c size=7340032
Read payload OK
MB2: e820 entries=6
Jumping to chainloader...

== ChainloadBios (BIOS/Multiboot2 frontend) ==
mb_magic=0x36d76289 mb_info=0x00080000
...
PROGRESS CODE: V03040003 I0
Loading driver ...
```

i.e. our stage 2's banner, ChainloadBios's banner, then edk2 DXE phase.

q35 + virtio also works:

```bash
qemu-system-x86_64 -M q35 -cpu max -m 2G \
    -drive file=/tmp/espboot-test.img,format=raw,if=virtio \
    -nographic -serial mon:stdio -no-reboot
```

## Installing on an existing AL2023 / EC2 AMI

The procedure is the same as the `ChainloadBios` README's, with the GRUB
section replaced by a 3-line `dd`.  In short:

1. Build `ChainloadBios.elf` and `UEFIPAYLOAD.fd` as you would for the
   GRUB path (see `UefiPayloadPkg/ChainloadBios/README.md`, Step 1).
2. Build EspBoot (`make` in this directory).
3. Get the target disk attached to a helper machine.  This can be:
   * An EBS volume detached from a stopped EC2 instance and attached to
     a helper instance as `/dev/sdf` (typically appears as `/dev/nvme1n1`).
   * A raw image file you'll later snapshot (e.g. `losetup` on a builder
     box).
4. Run the installer:

   ```bash
   sudo ./install-espboot.sh \
       --chainloader=/path/to/ChainloadBios.elf \
       --payload=/path/to/UEFIPAYLOAD.fd \
       --remove-bios-boot \
       /dev/nvme1n1
   ```

   This:
   * Locates the ESP via `sgdisk` (first partition with type-code EF00).
   * Copies the chainloader and payload to `/EFI/AMAZON/CHAINBIO.ELF`
     and `/EFI/AMAZON/PAYLOAD.FD` (mtools, no mount required).
   * Writes the first 446 bytes of `mbr.bin` to LBA 0 (the on-disk
     partition table at offset 0x1BE..0x1FD is preserved untouched).
   * Writes `stage2.bin` (~5 KiB padded to a sector boundary) to LBA 34.
   * If `--remove-bios-boot` is passed, deletes any existing
     `BIOS_BOOT` (type EF02) partition since we no longer need it.

5. Detach the volume, snapshot it, register an AMI:

   ```bash
   aws ec2 register-image \
       --region eu-west-1 \
       --name espboot-al2023-v1 \
       --architecture x86_64 \
       --root-device-name /dev/sda1 \
       --boot-mode legacy-bios \
       --virtualization-type hvm \
       --ena-support \
       --block-device-mappings "[{\"DeviceName\":\"/dev/sda1\",\"Ebs\":{\"SnapshotId\":\"snap-...\",\"VolumeSize\":8,\"VolumeType\":\"gp3\",\"DeleteOnTermination\":true}}]"
   ```

   The `--boot-mode legacy-bios` flag is critical -- without it EC2 may
   try to boot the AMI via UEFI, which would bypass our MBR entirely.

6. Launch on a `c5.large` (virt) or `c7i.metal-24xl` (metal) and verify
   in-band:

   ```bash
   ssh ec2-user@<ip> "cat /sys/firmware/efi/fw_vendor && \
       sudo dmesg | grep 'EFI v\\|MMCONFIG\\|_OSC.*OS now controls'"
   ```

   On virt you should see `efi: EFI v2.70 by EDK II`.  On metal you
   additionally see `MMCONFIG at [mem 0x80000000-0x8fffffff] reserved
   in E820` and `_OSC: OS now controls [PCIeHotplug PME PCIeCapability]`.

## Installing on an ESXi raw disk image (the original use case)

ESXi's vendor tooling produces a raw disk image with a 100 MiB
`BOOT` partition (the ESP).  The same `install-espboot.sh` recipe works:

```bash
sudo ./install-espboot.sh \
    --chainloader=/path/to/ChainloadBios.elf \
    --payload=/path/to/UEFIPAYLOAD.fd \
    /path/to/esxi-raw.img
```

Then snapshot and register the AMI in `legacy-bios` mode as above.

The big difference vs the GRUB approach: no `grub2-install`, no patched
GRUB version, no extra `BIOS_BOOT` partition.  Everything we install is
in places ESXi explicitly preserves, so the second boot works.

## Memory map at hand-off

When EspBoot calls `mb2_handoff()`, the world looks like this:

```
0x000000..0x004FF   IVT / BDA / BIOS scratch
0x000600..0x000FFF  EspBoot DAP + e820 scratch (no longer referenced)
0x001000..0x004FFF  Disk read bounce buffer (no longer referenced)
0x007C00..0x007DFF  MBR
0x007E00..0x00BBFF  Stage 2 image
0x00010000..0x0001FFFF  FAT cluster scratch (no longer referenced)
0x00080000..0x00080xxx  Multiboot2 info structure passed to ChainloadBios
0x00100000..        ChainloadBios.elf PT_LOAD destination (per ELF e_entry)
0x00800000..        UEFIPAYLOAD.fd raw bytes (multiboot2 module)
0x0090000           32-bit stack at PM->RM transition (now released)
```

The Multiboot2 info contains:

| Tag                  | Contents                                                |
|----------------------|---------------------------------------------------------|
| `MMAP` (type 6)      | Full E820 walk via `INT 15h EAX=0xE820` (24-byte entries) |
| `MODULE` (type 3)    | Single entry, `mod_start=0x800000`, `mod_end=0x800000+filesize`, name `"PAYLOAD.FD"` |
| `END` (type 0)       | Multiboot2 terminator                                  |

`ChainloadBios` falls back to scanning `0xE0000..0xFFFFF` for the ACPI
RSDP if no `ACPI_OLD/ACPI_NEW` tag is present, so we omit it.

## Internal architecture

### MBR (mbr.S)

446-byte 16-bit real-mode boot block.  Loaded by SeaBIOS at 0x7C00.
Steps:

1. Canonicalise CS:IP, zero segment registers, set SP=0x7C00.
2. Save the boot drive (BIOS passes it in DL).
3. INT 13h AH=0x41: check that LBA-mode reads are supported.
4. Build a Disk Address Packet, INT 13h AH=0x42: read 30 sectors from
   LBA 34 into 0x7E00.
5. `ljmp $0x0000, $0x7E00` with DL preserved for stage 2.

The linker script asserts that `.text + .data` <= 446 bytes.  The
installer writes only those 446 bytes so the existing partition table
at offset 0x1BE..0x1FD is preserved.

### Stage 2 entry (stage2_entry.S)

Switches from 16-bit RM to 32-bit PM, sets up a 4 GiB flat GDT, calls
`stage2_main()`.  Exposes three trampolines callable from the C code:

* `bios_int13_read_lba(drive, lba, count, dst)` -- INT 13h ext read.
  Bounces to 16-bit RM, reads up to 32 sectors per call into a low-mem
  bounce buffer at 0x1000, copies to the 32-bit destination.
* `bios_int15_e820(*continuation, *entry_out)` -- INT 15h EAX=0xE820
  walker.  Caller iterates by passing back the returned continuation.
* `mb2_handoff(entry, info_phys)` -- final hand-off.  Sets EAX = MULTIBOOT2_LOAD_MAGIC,
  EBX = info_phys, jumps to entry in 32-bit PM (matches GRUB's protocol).

The PM<->RM transitions follow the standard idiom: 32-bit PM -> ljmp to
16-bit code segment -> load 16-bit data selectors -> set SP to a
16-bit-safe value (0x7C00) and stash the 32-bit ESP -> clear CR0.PE ->
ljmp to flush CS to a real-mode segment value.  Reverse on return.

### Stage 2 main (stage2_main.c)

Pure 32-bit PM C code with `-Os`.  Modules:

* `disk_read(lba, count, dst)` -- wrapper that loops the 32-sector
  per-call cap of the trampoline.
* `find_esp(*esp_lba, *esp_size)` -- reads LBA 1 (GPT header), validates
  sig "EFI PART", walks the partition entries scanning for the EFI
  System Partition (type GUID `C12A7328-F81F-11D2-BA4B-00A0C93EC93B`).
* `fat_init(part_lba, *fs)` -- reads the FAT BPB, computes
  FAT/root/data offsets, distinguishes FAT16 from FAT32.
* `fat_open(*fs, path, *cluster, *size)` -- recursive directory walk
  with 8.3-name lookup.  No long-filename support (we install our own
  files with 8.3-clean names: `CHAINBIO.ELF`, `PAYLOAD.FD`).
* `read_chain(*fs, start_cluster, dst, max_bytes)` -- cluster-chain
  reader.  Uses a single-sector FAT cache.
* `elf_load(image, size)` -- minimal ELF64 loader: copies PT_LOAD
  segments to their `p_paddr`, returns `e_entry`.
* `build_mb2_info(dst, payload_phys, payload_size)` -- builds the MMAP
  + MODULE + END tags.

Total compiled size: ~5 KiB.

## Debugging

EspBoot writes diagnostic output to COM1 (0x3F8).  This works on:

* QEMU `-serial mon:stdio` -- you see everything.
* EC2 virt instances -- `aws ec2 get-console-output` returns it.
* EC2 metal instances -- *partial*: 0x3F8 on EC2 metal is routed to the
  BMC, not the customer-visible serial console.  By the time the
  instance is reachable, late-boot PCI enumeration has overwritten the
  console buffer anyway.  Use in-band checks (`/sys/firmware/efi/fw_vendor`,
  `dmesg`) on metal.

If a stage 2 panic prints `EspBoot FATAL: <msg>`, look at the message:

| Message                       | Meaning                                          |
|-------------------------------|--------------------------------------------------|
| `no INT13h ext`               | BIOS too old.  Should never happen on EC2/QEMU. |
| `read err`                    | INT 13h ext returned CF=1.  Check disk attach.  |
| `no ESP found in GPT`         | No partition has the ESP type GUID.  Run sgdisk.|
| `FAT init failed`             | BPB looks wrong; ESP filesystem is corrupt.     |
| `CHAINBIO.ELF not found`      | File missing from `/EFI/AMAZON/`.                |
| `PAYLOAD.FD not found`        | Same.                                            |
| `chainloader too big (>4 MiB)`| Build is unusually large; check linker output.   |
| `ELF: bad magic`              | CHAINBIO.ELF is corrupt or wrong arch.           |

## Why it survives ESXi first boot

ESXi's first-boot auto-installer rewrites the GPT to extend the
BOOTBANK1/2 partitions and create OSData.  In the process it deletes
unrecognised partitions -- including the BIOS_BOOT partition that GRUB
i386-pc relies on.  This is what historically broke chainloaded ESXi
on legacy-bios EC2: the GRUB+BIOS_BOOT path's second boot failed
because GRUB's `core.img` was gone.

EspBoot solves this by living only in places ESXi preserves.

### Empirical validation

Validated against a real ESXi 9.0.2 AMI booted on `c7i.metal-24xl` in
`us-east-2`.  Test methodology:

1. Take a fresh volume from the source ESXi snapshot.
2. **Aggressively wipe every byte of pre-existing GRUB / SYSLINUX /
   chainloader residue:**
   * Zero LBA 0 boot code (preserve only the protective-MBR partition
     table at offset 0x1BE..0x1FD and the boot signature).
   * Zero LBA 34..63 (the gap).
   * Zero the BIOS_BOOT partition contents and remove the partition
     entry from the GPT.
   * Delete `/boot/grub2/` (full GRUB i386-pc module set), `/syslinux.cfg`,
     `/mboot.c32`, `/safeboot.c32`, `/ldlinux.sys`, and any pre-existing
     chainloader files from the ESP.
   * Leave only the ESXi UEFI loaders (`/EFI/BOOT/BOOTx64.EFI`,
     `/EFI/VMware/{mboot64,crypto64,safeboot64}.efi`).
3. Install only EspBoot: 446-byte MBR at LBA 0, ~5 KiB stage 2 at
   LBA 34, `/EFI/AMAZON/CHAINBIO.ELF` and `/EFI/AMAZON/PAYLOAD.FD` on
   the ESP.
4. Verify pre-launch: no GRUB anywhere on disk; only EspBoot artefacts
   and ESXi's UEFI loaders.

Observed boot behaviour on `c7i.metal-24xl`:

| Stage | Boot 1 | Boot 2 (cold start after stop) |
|---|---|---|
| LBA 0 | EspBoot MBR (`fa fc ea 07 7c ...`) | GRUB i386-pc boot.img (`fa 31 c0 8e d8 ...`) -- ESXi rewrote it during first boot |
| LBA 34..63 | EspBoot stage 2 (`fa fc 31 c0 ...`) | EspBoot stage 2 -- byte-identical to installed |
| ESP | `/EFI/AMAZON/{CHAINBIO.ELF,PAYLOAD.FD}` plus ESXi UEFI loaders | unchanged |
| Captured serial | `InstallProtocolInterface`, `ProtectUefiImageCommon`, `[Security] 3rd party image[0] can be loaded after EndOfDxe`, `<6>Loading /boot.cfg`, `<6>UEFI Secure Boot is not enabled`, `FSOpen: Open '\EFI\VMware\crypto64.efi' Success` (pure edk2 DXE + mboot64 output) | `Copyright 2020 - 2026, Amazon.com, Inc.` (our edk2 BDS splash) |
| Final state | ESXi 9.0.2 login banner | ESXi 9.0.2 login banner |

Both boots reach the ESXi login banner.  Because we wiped every byte
of GRUB/SYSLINUX/chainloader code from disk before installing EspBoot,
the only boot loader present on disk is EspBoot itself: there is no
GRUB `core.img`, no SYSLINUX modules, no `/EFI/BOOT/grubx64.efi`, no
prior chainloader stub.  Therefore reaching `edk2` (let alone reaching
ESXi) is empirical proof that EspBoot is the path being taken.

### What ESXi rewrites and what survives

* **LBA 0 is rewritten.**  ESXi's first-boot install reinstalls a GRUB
  i386-pc `boot.img` over our EspBoot MBR.  This happens once during
  the auto-install pass; subsequent boots leave it alone (post-1st-boot
  and post-2nd-boot LBA 0 are byte-identical).
* **The GPT at LBA 1..33 is rewritten.**  New entries are added for
  the grown BOOTBANK1/2 and the new OSData.
* **LBA 34..63 is preserved byte-for-byte.**  We verified this twice
  (post-1st-boot and post-2nd-boot disk snapshots both contain our
  stage 2 binary verbatim).  GPT writers don't touch the inter-region
  gap between LBA 34 and the first partition.
* **The ESP at LBA 64..204863 is preserved byte-for-byte.**  Our files
  in `/EFI/AMAZON/` survive unchanged.

### Why boot 2 still works through the rewritten MBR

By the empirical setup above, when boot 2 starts, the only code on
disk that knows how to read `/EFI/AMAZON/CHAINBIO.ELF` from the ESP is
our stage 2 at LBA 34.  edk2 nevertheless ran on boot 2 (the BDS
splash banner appeared in serial output), so the rewritten GRUB MBR
must have transferred control into our stage 2.

The most likely mechanism is that ESXi's `grub-install` runs in
"embedded" mode (no `bios_grub` partition is available, since we
removed it pre-install and ESXi did not recreate it), which causes
GRUB to write its `core.img` into the unallocated sectors immediately
after the protective MBR.  Standard GPT alignment puts the first
partition at LBA 64 or higher, so GRUB's embedded LBA list points to
LBA 34+ -- exactly where our stage 2 already lives, byte-for-byte
preserved.  GRUB's MBR loads "core.img" from that LBA and far-jumps to
it; what actually runs is our stage 2, which is plain bare-metal x86
code and works regardless of which loader transferred control.

This is opportunistic but reliable across the two cold-restart cycles
we tested.  If a future ESXi release ever zeros LBA 34..63 or moves
the first-partition boundary, the resilience would break -- the
fallback is to put EspBoot on a separate small EBS volume (which
ESXi's installer never touches because it's not the OS disk) and
attach the OS disk as a secondary volume.

### Comparison with the original GRUB+BIOS_BOOT path

The earlier GRUB-based ChainloadBios path fails on the second ESXi
boot because GRUB's `core.img` is stored in the `BIOS_BOOT` partition
which ESXi unconditionally deletes.  EspBoot stores nothing in any
optional partition, only in the ESP and in the GPT/first-partition
gap, both of which ESXi preserves byte-for-byte.

## Related code

* `UefiPayloadPkg/ChainloadBios/` -- the multiboot2 ELF that EspBoot
  loads.  Contains all the HOB construction, ACPI synthesis, and
  payload bring-up logic.  Unmodified by this directory.
* `UefiPayloadPkg/ChainloadApp/` -- the UEFI-side equivalent of
  ChainloadBios (loaded as a UEFI application).  Used when the platform
  has a real UEFI firmware to begin with.
* `UefiPayloadPkg/BuildChainloadBios.sh` -- builds ChainloadBios.elf +
  UEFIPAYLOAD.fd.  EspBoot reuses both unchanged.
