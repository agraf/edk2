# ChainloadBios

A **Multiboot2 BIOS-side chainloader** for the edk2 UniversalPayload. It lets you
boot a full edk2 UEFI environment (DXE + BDS + GOP + Shell + Filesystems + ...)
on a machine whose firmware is plain BIOS (SeaBIOS, legacy-mode Coreboot, or an
EC2 instance running in `legacy-bios` boot mode), by handing control from
GRUB to an edk2 payload instead of directly to the OS kernel.

See [ChainloadApp](../ChainloadApp/README.md) for the UEFI-side sibling that
does the same thing from an already-running UEFI environment.

```
             BIOS world                                 UEFI world
 +---------+     +---------+     +--------------+     +-------+     +-------+
 | SeaBIOS |---->|  GRUB   |---->| ChainloadBios|---->| edk2  |---->| OS    |
 |         |     | (i386-pc|     |   (this)     |     |Payload|     |(Linux,|
 |         |     |  core)  |     |              |     |(FV)   |     | BSD,  |
 +---------+     +---------+     +--------------+     +-------+     | Win..)|
                     ^                                              +-------+
                     |                                                  ^
                boot.img + core.img                                     |
                in MBR / BIOS-Boot-Partition                      EFI BOOTX64.EFI,
                                                                  GRUB-EFI, etc.
```

The UniversalPayload FD is passed from GRUB as a **multiboot2 module**; it is
not embedded inside the chainloader. That keeps the frontend tiny (~15 KiB) and
lets you swap payloads without rebuilding.

After the chainloader runs, the rest of the boot chain is pure UEFI: the
payload produces a full DXE/BDS environment which can launch any UEFI loader
— `\EFI\BOOT\BOOTX64.EFI`, shim, GRUB-EFI, Windows Boot Manager, the UEFI
Shell, etc.

## Supported platforms

| Target                                | Status  | Notes                                                      |
|---------------------------------------|---------|------------------------------------------------------------|
| QEMU `-M pc` (i440fx)                 | ✅      | PCI via CF8/CFC, no MCFG (ECAM) from SeaBIOS               |
| QEMU `-M q35` + `-cpu host`           | ✅      | PCIe ECAM via MCFG, uses 1 GiB pages                       |
| EC2 virt (`c5.*` etc., `legacy-bios`) | ✅      | PCI via CF8/CFC                                            |
| EC2 metal (`c7i.metal-24xl`, etc.)    | ✅      | Full PCIe ECAM, multiple PCI segments, 46-bit phys address |
| x86_64 only                           |         | No aarch64 BIOS variant (aarch64 boots UEFI natively)      |

## Directory layout

```
UefiPayloadPkg/ChainloadBios/
├── README.md         <- this file
├── Makefile          <- host-toolchain build of the ELF
├── start.S           <- multiboot2 header + 32-bit entry; sets up long mode
│                       and identity-maps 0..4 GiB, then calls the C entry
├── jump.S            <- MS-ABI trampoline that launches the payload
│                       (sets rsp = HobList + 0x3F000, rcx = HobList, calls
│                       the payload entry with proper shadow space)
├── chainload.ld      <- ELF64 linker script (load base 1 MiB, tight layout)
└── chainload.c       <- 64-bit C:
                         - parses multiboot2 info (mmap, modules, ACPI tags)
                         - scans firmware for ACPI RSDP and SMBIOS
                         - caches RSDP + SMBIOS + mmap into scratch memory
                         - synthesises a v2 RSDP + XSDT + v4 FADT in a safe
                           buffer (so the payload sees consistent ACPI even
                           if the firmware is ACPI 1.0)
                         - marks the MCFG ECAM region as EFI_RESOURCE_
                           MEMORY_RESERVED so Linux can use ExtendedConfig
                         - copies the payload FD to 0x00800000 (7 MiB)
                         - builds the HOB list the payload expects (SBL
                           memory map, serial port info, ACPI table HOB,
                           SMBIOS HOB, AcpiBoardInfo, ExtraData for the FV,
                           PCI Root Bridges descriptor, etc.)
                         - jumps to the payload's PE/COFF entry point
```

## Prerequisites

### Host tools

| Tool                                                   | Purpose                                         |
|--------------------------------------------------------|-------------------------------------------------|
| `gcc` / `ld` (host x86_64)                             | Builds the bare-metal ELF                       |
| edk2 build toolchain (`GCC5`)                          | Builds the UniversalPayload FD                  |
| `grub-mkimage` + i386-pc module set (`/usr/lib/grub/i386-pc` or `/usr/lib/grub2/i386-pc`) | Produce GRUB core.img for BIOS boot |
| `sfdisk`, `mformat`, `mcopy`, `mkfs.vfat` (mtools)     | Assemble the bootable disk image                |
| `xorriso` + `grub-mkrescue` (optional)                 | Alternative ISO assembly path                   |
| `genisoimage` / `mkisofs` (optional)                   | Fallback ISO assembly path                      |

On Amazon Linux 2023 / RHEL:
```bash
sudo dnf install -y grub2-tools-extra mtools xorriso genisoimage dosfstools gcc
```
On Debian/Ubuntu:
```bash
sudo apt install -y grub-pc-bin grub-common mtools xorriso genisoimage dosfstools build-essential
```

### EDK2 setup

From the edk2 root (this package assumes the edk2 development tree is set up as
usual):

```bash
cd /path/to/edk2
source edksetup.sh BaseTools
make -C BaseTools       # first time only
```

## Building

One-shot build (recommended):

```bash
./UefiPayloadPkg/BuildChainloadBios.sh
```

This:
1. Compiles the UniversalPayload FV (`UefiPayloadPkg.dsc`,
   `-D BOOTLOADER=SBL`, target `UEFIPAYLOAD.fd`).
2. Compiles the bare-metal `ChainloadBios.elf` via the local `Makefile`.
3. Assembles a **bootable ISO** (`ChainloadBios.iso`) with GRUB + payload.
4. Assembles a **bootable MBR+FAT32 hard-disk image** (`disk.img`) with GRUB
   i386-pc installed into the MBR and both files on the FAT partition.

Environment variables understood by the build script:

| Variable        | Default   | Meaning                                                |
|-----------------|-----------|--------------------------------------------------------|
| `BUILD_TARGET`  | `RELEASE` | `RELEASE`, `DEBUG`, or `NOOPT` for the payload FV      |
| `TOOL_CHAIN_TAG`| `GCC5`    | edk2 toolchain                                         |
| `GCC5_BIN`      | *unset*   | Path prefix for GCC, e.g. `/opt/gcc-12/bin/`           |
| `FORCE`         | *unset*   | `1` rebuilds the payload FV from scratch               |

Outputs land in `Build/ChainloadBios/`:

```
Build/ChainloadBios/
├── ChainloadBios.elf   <- the multiboot2 ELF (also used directly by QEMU -kernel)
├── ChainloadBios.iso   <- hybrid ISO bootable under SeaBIOS
├── disk.img            <- 64 MiB MBR+FAT32 disk image bootable under SeaBIOS
└── iso/                <- ISO staging tree (safe to delete)
```

## Testing with QEMU

### CD-ROM path (ISO)

```bash
qemu-system-x86_64 -m 2G -enable-kvm -cpu host -smp 2 -nographic \
    -cdrom Build/ChainloadBios/ChainloadBios.iso \
    -serial mon:stdio
```

### Hard-disk path

```bash
qemu-system-x86_64 -m 2G -enable-kvm -cpu host -smp 2 -nographic \
    -drive file=Build/ChainloadBios/disk.img,format=raw,if=ide \
    -serial mon:stdio
```

In either case you should see (abbreviated):
```
SeaBIOS (version ...)
GRUB loading...
  Loading ChainloadBios.elf...
  Loading UEFIPAYLOAD.fd module...
  Booting...
mb_magic=0x36d76289 mb_info=...
Jumping to payload entry=0x000000000080163e stack=...
UEFI Interactive Shell v2.2
EDK II
UEFI v2.70 (EDK II, 0x00010000)
```

## Turning a UEFI-only AL2023 image into a dual-boot chainloaded image

This is the interesting case: you have an **AMI or disk image that boots via
UEFI** (e.g. AL2023 ESP + root partition + GPT), and you want it to **also**
boot via BIOS by first chainloading through an edk2 payload. The end result has
two working boot paths:

- **BIOS path**: MBR → GRUB i386-pc (in BIOS-Boot-Partition) → `ChainloadBios.elf`
  + `UEFIPAYLOAD.fd` via multiboot2 → edk2 payload → GRUB EFI (from ESP) → Linux
- **UEFI path**: UEFI firmware → GRUB EFI (from ESP) → Linux (original path)

### AL2023 disk layout

An AL2023 x86_64 disk looks like this:

```
/dev/xvda   ── GPT
├── /dev/xvda128  (sectors 2048..22527,  10 MiB) EFI System Partition  [ESP / FAT16]
├── /dev/xvda127  (sectors 22528..24575,  1 MiB) BIOS Boot Partition   [bios_grub]
└── /dev/xvda1    (sectors 24576..end)           Linux root            [XFS]
```

The key point is that AL2023 already has a **BIOS Boot Partition** (GPT partition
type `bios_grub`) even though the stock AL2023 boots UEFI only. That partition
is there precisely to host GRUB's stage 2 (`core.img`) for BIOS boot. We just
need to install a suitable GRUB core into it.

### Step-by-step conversion

The workflow below assumes you've built the artefacts already (so
`Build/ChainloadBios/{ChainloadBios.elf,iso/boot/UEFIPAYLOAD.fd}` exist):

#### 1. Attach the target disk to a build host

On EC2 the easiest way is to launch a small AL2023 helper instance **with a
second EBS volume attached that was created from the AL2023 snapshot you want
to modify**. The helper's own root disk stays untouched; we modify the
second volume and later snapshot it to register a new AMI.

```bash
# Find the latest AL2023 snapshot
AL_AMI=$(aws ec2 describe-images --owners amazon --region eu-west-1 \
    --filters "Name=name,Values=al2023-ami-2023.*-x86_64" \
              "Name=state,Values=available" \
    --query 'reverse(sort_by(Images, &CreationDate))[0].ImageId' --output text)
AL_SNAP=$(aws ec2 describe-images --region eu-west-1 --image-ids $AL_AMI \
    --query 'Images[0].BlockDeviceMappings[0].Ebs.SnapshotId' --output text)

# Launch helper with root=AL2023 + /dev/sdf=AL2023-snapshot
aws ec2 run-instances --region eu-west-1 \
    --image-id $AL_AMI --instance-type c5.large \
    --key-name MY_KEY --subnet-id subnet-xxx --security-group-ids sg-xxx \
    --associate-public-ip-address \
    --block-device-mappings "[{
        \"DeviceName\":\"/dev/xvda\",
        \"Ebs\":{\"VolumeSize\":8,\"VolumeType\":\"gp3\",\"DeleteOnTermination\":true}
      },{
        \"DeviceName\":\"/dev/sdf\",
        \"Ebs\":{\"VolumeSize\":8,\"VolumeType\":\"gp3\",\"DeleteOnTermination\":true,
                \"SnapshotId\":\"$AL_SNAP\"}
      }]"
```

For local disk images, you can skip the helper and work directly with a loop
device: `losetup --find --show --partscan disk.img`.

#### 2. Copy `ChainloadBios.elf` + `UEFIPAYLOAD.fd` into `/boot`

SSH into the helper (or mount your loop device) and put the artefacts under the
root partition's `/boot` directory.

> ⚠️ **Pick the right disk.** The helper has two NVMe disks from the same
> AL2023 snapshot: its own root and the attached target. EC2 enumerates them
> in attach order, so the helper's own root is typically `/dev/nvme0n1` and
> the target (the one you want to modify) is `/dev/nvme1n1` — but don't trust
> that, confirm with `lsblk` below. Installing GRUB onto the wrong disk will
> brick the helper.

```bash
# On the helper (or after losetup on a local disk):

# 1. Identify the target disk: the non-mounted AL2023 volume with the
#    bios_grub + EFI + xfs partitions.  The helper's own root shows a mount
#    point in lsblk; the target does not.
lsblk -o NAME,SIZE,MOUNTPOINT,PARTTYPENAME
# Pick the nvme*n1 whose p1 is NOT mounted — that's the target.  Example:
TARGET_DISK=/dev/nvme1n1
TARGET_ROOT=${TARGET_DISK}p1

scp ChainloadBios.elf  helper:/tmp/
scp UEFIPAYLOAD.fd     helper:/tmp/

# 2. Mount the target volume's root.  XFS with a duplicate UUID (from same
#    snapshot) needs -o nouuid.
sudo mkdir -p /mnt/target
sudo mount -o nouuid $TARGET_ROOT /mnt/target
sudo cp /tmp/ChainloadBios.elf /mnt/target/boot/ChainloadBios.elf
sudo cp /tmp/UEFIPAYLOAD.fd    /mnt/target/boot/UEFIPAYLOAD.fd
```

#### 3. Rewrite `/boot/grub2/grub.cfg` with a `$grub_platform` dispatch

We want **one** grub.cfg that works both as BIOS GRUB (which has multiboot2) and
as UEFI GRUB (which does not). GRUB exposes a built-in variable `$grub_platform`
that is `pc` when running under BIOS and `efi` when running under UEFI:

```bash
# Discover the kernel/initramfs filenames and root filesystem UUID, so the
# UEFI-path menuentry we are about to write is correct for this image.
KERNEL=$(ls /mnt/target/boot/vmlinuz-* | head -1)
INITRD=$(ls /mnt/target/boot/initramfs-*.img | head -1)
KERNEL_REL=/boot/$(basename "$KERNEL")
INITRD_REL=/boot/$(basename "$INITRD")

# blkid needs a block device, not a mount point.  Resolve the mount back to
# the underlying device before asking for its UUID.
TARGET_ROOT=$(findmnt -n -o SOURCE /mnt/target)
ROOT_UUID=$(sudo blkid -s UUID -o value "$TARGET_ROOT")
[ -n "$ROOT_UUID" ] || { echo "ERROR: could not read root UUID"; exit 1; }

sudo tee /mnt/target/boot/grub2/grub.cfg > /dev/null << GRUBEOF
serial --speed=115200
terminal_input serial console
terminal_output serial console
set timeout=5
set default=0
insmod multiboot2

if [ "\$grub_platform" = "pc" ]; then
    # BIOS path: chainload through our edk2 payload
    menuentry "Chainload UEFI Payload" {
        echo "Loading ChainloadBios.elf..."
        multiboot2 /boot/ChainloadBios.elf
        echo "Loading UEFIPAYLOAD.fd module..."
        module2    /boot/UEFIPAYLOAD.fd uefi_fv
        echo "Booting..."
        boot
    }
else
    # UEFI path (native firmware OR from inside the chainloaded payload):
    # boot Linux directly.
    search --no-floppy --fs-uuid --set=root $ROOT_UUID
    menuentry "Amazon Linux 2023" {
        linux  $KERNEL_REL \
               root=UUID=$ROOT_UUID ro \
               console=ttyS0,115200n8 \
               nvme_core.io_timeout=4294967295 \
               rd.emergency=poweroff rd.shell=0 selinux=1 security=selinux
        initrd $INITRD_REL
    }
fi
GRUBEOF
```

The heredoc expands `\$KERNEL_REL`, `\$INITRD_REL`, and `\$ROOT_UUID` on the
host side (we want those in the resulting grub.cfg as literal paths and
UUID), while `\$grub_platform` and `\$root` stay escaped so GRUB evaluates
them at boot time.

This file is used by:
- **BIOS GRUB** (our freshly-installed core.img, step 4): sees
  `$grub_platform = "pc"` → takes the chainload branch.
- **UEFI GRUB EFI binary** (already sitting in the ESP, unchanged): sees
  `$grub_platform = "efi"` → boots Linux directly. The GRUB EFI binary in the
  ESP is used **twice**: once for native UEFI boot, and once *inside the
  chainloaded edk2 payload* (the payload's BDS auto-launches
  `\EFI\BOOT\BOOTX64.EFI` which is GRUB EFI, which then reads this same
  grub.cfg from the root partition).

#### 4. Install BIOS GRUB into the MBR + BIOS Boot Partition

AL2023's ESP stays untouched. We only need to install i386-pc GRUB into the
**MBR** (`boot.img`) and the **BIOS Boot Partition** (`core.img`). The GRUB
installer does both at once:

```bash
sudo grub2-install \
    --target=i386-pc \
    --boot-directory=/mnt/target/boot/ \
    --recheck --force \
    "$TARGET_DISK"
```

> ⚠️ **Use `$TARGET_DISK` from step 2, not a literal `/dev/nvme0n1`.** The
> helper's own root is usually `nvme0n1`; installing BIOS GRUB onto it will
> overwrite the helper's MBR and brick it. The target is the non-mounted
> NVMe disk — `findmnt -n -o SOURCE /mnt/target | sed 's/p1$//'` extracts
> it safely if you want to double-check.

`grub2-install` writes `boot.img` to sector 0 of the target disk (overwriting
any protective-MBR-style jump code that was there) and writes `core.img` into
the BIOS Boot Partition, patching `boot.img` with the correct LBA of
`core.img`.

The core image needs the `multiboot2` module — `grub2-install` embeds all
`i386-pc` modules by default, so this just works. If you ever build
`core.img` by hand with `grub-mkimage`, remember to pass
`multiboot2 part_gpt fat xfs` (or whatever your root FS is) explicitly.

> **Why not `grub2-bios-setup`?** On attached EBS volumes (and most loop
> devices) `grub2-bios-setup` refuses to run ("will not proceed with blocklists").
> `grub2-install` does the right thing — it uses the GPT's BIOS Boot Partition
> directly.

#### 5. Snapshot the modified volume and register an AMI

```bash
# Un-mount, stop the helper, and snapshot the modified volume
sudo umount /mnt/target

aws ec2 stop-instances --region eu-west-1 --instance-ids $HELPER_ID
# (wait for "stopped")

MODIFIED_VOL=<VolumeId of the /dev/sdf volume>
SNAP=$(aws ec2 create-snapshot --region eu-west-1 \
    --volume-id $MODIFIED_VOL \
    --description "AL2023 chainload" \
    --query 'SnapshotId' --output text)
# (wait for "completed")

AMI=$(aws ec2 register-image --region eu-west-1 \
    --name "al2023-chainload" \
    --architecture x86_64 --virtualization-type hvm \
    --boot-mode legacy-bios --ena-support \
    --root-device-name /dev/xvda \
    --block-device-mappings "DeviceName=/dev/xvda,Ebs={SnapshotId=$SNAP,VolumeSize=8,VolumeType=gp3,DeleteOnTermination=true}" \
    --query 'ImageId' --output text)
```

Key detail: `--boot-mode legacy-bios`. Without that, EC2 will happily UEFI-boot
the image (bypassing our chainloader entirely) since the ESP is still valid.

#### 6. Launch and verify

```bash
aws ec2 run-instances --region eu-west-1 \
    --image-id $AMI --instance-type c5.large \
    --key-name MY_KEY --subnet-id subnet-xxx --security-group-ids sg-xxx \
    --associate-public-ip-address
```

On a **virt** instance (e.g. `c5.large`) the serial console should show
SeaBIOS → GRUB menu → Chainload UEFI Payload → edk2 logs → GRUB EFI → kernel.
On **bare metal** (e.g. `c7i.metal-24xl`) the EC2 serial ring buffer is
usually already full of late-boot kernel output by the time you can retrieve
it (the PCIe enumeration alone produces tens of KiB of dmesg from 250+
devices), so the SeaBIOS / GRUB / chainloader lines have fallen out. Use the
in-band checks below instead — they work on virt and metal.

Inside the booted system:

```bash
$ cat /sys/firmware/efi/fw_vendor
0x<addr>          # "EDK II" pointer — confirms the chainloaded path
$ dmesg | grep -i 'EFI v'
[    0.000000] efi: EFI v2.70 by EDK II
$ dmesg | grep MMCONFIG
[    2.8....] PCI: MMCONFIG for domain 0000 [bus 00-ff] at [mem 0x80000000-...]
[    2.8....] PCI: MMCONFIG at [mem 0x80000000-...] reserved in E820
```

## How it works internally (for debugging & hacking)

### Entry state from GRUB

GRUB hands control at `_start` in `start.S`, 32-bit protected mode, with:

| Register | Value                                       |
|----------|---------------------------------------------|
| `eax`    | `0x36d76289` (multiboot2 magic)             |
| `ebx`    | physical address of multiboot2 info block   |
| `eip`    | our ELF entry point (by `grub-mkimage`)     |
| Paging   | off                                         |
| GDT      | GRUB's (we reload immediately)              |

`start.S` then:
1. Switches to a simple GDT (code/data long-mode entries).
2. Zeroes a PML4 + PDPTs + PDs covering `0..4 GiB` with 2-MiB pages.
3. Enables PAE, LM (via `IA32_EFER.LME`), paging, FPU, SSE.
4. Long-jumps into 64-bit code.
5. Calls `BiosChainloadEntry(magic, info)` in C.

### HOB list construction

`chainload.c` builds a single contiguous HOB list at `0x00700000` (below the FV
at `0x00800000`). This is the same HOB format the UniversalPayload entry point
(`UefiPayloadEntry.c`) is already happy with. In order:

| HOB                                   | Purpose                                            |
|---------------------------------------|----------------------------------------------------|
| `EFI_HOB_TYPE_HANDOFF`                | Memory bottom/top, free mem range                  |
| `EFI_HOB_TYPE_CPU`                    | `SizeOfMemorySpace=46` (64 TiB — covers metal BARs)|
| `gLoaderMemoryMapInfoGuid`            | SBL-format memory map (RAM + fixed MMIO + MCFG)    |
| One `EFI_HOB_TYPE_RESOURCE_DESCRIPTOR` per E820 region, split around the payload FV | DxeCore GCD |
| `EFI_HOB_TYPE_RESOURCE_DESCRIPTOR` for IOAPIC / HPET / LAPIC / BIOS flash | DxeCore GCD |
| `EFI_HOB_TYPE_RESOURCE_DESCRIPTOR` (MEMORY_RESERVED) for MCFG ECAM | Makes Linux `is_mmconf_reserved()` pass |
| `gUefiSerialPortInfoGuid`             | SBL-format legacy 16550 (IO/MMIO, base, baud)      |
| `gUniversalPayloadSerialPortInfoGuid` | UPL-format serial port HOB                         |
| `gUniversalPayloadSmbiosTableGuid`    | SMBIOS entry point                                 |
| `gUniversalPayloadAcpiTableGuid`      | RSDP pointer (synthesised v2 with XSDT)            |
| `gUefiAcpiBoardInfoGuid`              | Pm* registers, ResetReg, PcieBaseAddress from FADT |
| `gUniversalPayloadPciRootBridgeInfoGuid`| `ResourceAssigned=TRUE, Count=0` → payload will `ScanForRootBridges` |
| `gUniversalPayloadExtraDataGuid`      | Location & size of the payload FV at `0x00800000`  |
| End of HOB list                       |                                                    |

### ACPI synthesis

SeaBIOS on EC2 virt publishes only an ACPI 1.0 RSDP (20 bytes, no XSDT) and a
116-byte (ACPI 1.0b) FADT. The payload's DxeCore later reads
`FADT->XDsdt` at offset 140 unconditionally — which on a v1 FADT reads past the
end of the table, often landing on whatever table came next in memory (commonly
a valid-looking but wrong pointer), then dereferencing it → `#GP`.

We fix this by **synthesising** ACPI tables in scratch memory before the
payload copy:

- `0x7FF000`: freshly-built **ACPI 2.0 RSDP** pointing at our synthesized XSDT.
- `0x7FE000`: **XSDT** with 64-bit entries to the real FADT / APIC / HPET /
  MCFG / SSDTs (copied verbatim from the firmware's RSDT).
- `0x7FD000`: **v4 FADT** — a 244-byte copy of the firmware's FADT, padded
  with zeros past the v1 tail so `XDsdt`, `XFirmwareCtrl`, and `XPm*` fields
  are all 0. Also gets a sane `ResetReg` (`0xCF9`, value 6) if the firmware
  didn't populate one.
- `0x7F0000`: the multiboot2 mmap, page-aligned (the payload's GCD rejects
  ranges whose base or size are not 4 KiB-aligned).

All four scratch buffers live **below** the payload FV (which is at
`0x00800000..0x00F00000`), so the payload copy doesn't clobber them.

### Payload entry

`jump.S::JumpToPayload(NewStack, HobList, Entry)` follows the Microsoft x64
ABI that the payload's PE/COFF entry expects:

```
rcx = HobList               ; arg 1 = HOB list pointer
rsp = NewStack (aligned)    ; caller-provided stack
sub  rsp, 0x20              ; MS-ABI shadow space for rcx/rdx/r8/r9
call qword Entry            ; push return address on top of shadow space
```

`call` (not `jmp`) is important: the payload pops a return address off the
stack somewhere during its init, and if we `jmp` it pops garbage.

## Debugging

### Serial output

The chainloader prints its progress (HOB locations, MCFG detection, ACPI
synthesis, "Jumping to payload entry=...") to the same serial port the payload
will use. On QEMU that's I/O port `0x3F8` (legacy 16550). On EC2 metal the
0x3F8 port goes to the BMC, **not** the customer-visible serial console, so the
chainloader auto-detects a PCIe 16550 UART (scans PCI for class `07 00` / VID
16550-compatible) and writes via MMIO instead. If you see the chainloader banner
on your serial console but the payload appears silent, it's usually because the
two halves disagree about which UART to use — look at what the chainloader
printed for the serial port HOB it emits.

### DEBUG-build payload

For dev, rebuild the payload with `BUILD_TARGET=DEBUG`:

```bash
FORCE=1 BUILD_TARGET=DEBUG ./UefiPayloadPkg/BuildChainloadBios.sh
```

DEBUG builds print extensive DXE-dispatch messages, GCD contents, PCI
enumeration, BDS boot-option lookup etc. RELEASE builds are nearly silent until
BDS hands off to the OS loader.

### QEMU TCG trace

For chasing early-boot crashes (page faults, bad GDTs, etc.) add
`-d int,cpu,in_asm -D /tmp/log.tcg` (implies TCG, so drop `-enable-kvm`):

```bash
qemu-system-x86_64 -m 2G -M q35 -nographic -no-reboot \
    -cdrom Build/ChainloadBios/ChainloadBios.iso \
    -d int,cpu,in_asm -D /tmp/log.tcg -serial file:/tmp/serial.log
```

Then look at `/tmp/log.tcg` tail around the first CPU reset — the last `IN:`
basic block shows where we were executing. Works great for narrow "what's at
offset 0xXYZ in the payload" questions.

### QEMU monitor

Add `-monitor unix:/tmp/qmon,server,nowait` and then

```bash
echo info registers | socat - UNIX-CONNECT:/tmp/qmon
echo xp /64bx 0x800000 | socat - UNIX-CONNECT:/tmp/qmon
```

to inspect RAM / CPU state at any point.

## Related packages and downstream patches

The chainloader relies on a handful of small patches/PCD overrides in the
wider UefiPayloadPkg tree:

- `UefiPayloadPkg/UefiPayloadPkg.dsc`:
  - `PcdSystemMemoryUefiRegionSize = 0x10000000` (256 MiB — gives the payload
    enough contiguous memory for GRUB's ~60 MiB kernel+initrd allocation at
    `ExitBootServices` time)
  - `PcdDxeNxMemoryProtectionPolicy = 0`, `PcdImageProtectionPolicy = 0`,
    `PcdSetNxForStack = FALSE` — avoids DxeCore marking pages in the HOB pool
    read-only, which would otherwise collide with Linux's kernel-load area
  - `PcdFirstTimeWakeUpAPsBySipi = FALSE` — SeaBIOS-parked APs need
    INIT+SIPI+SIPI, not plain SIPI
- `UefiCpuPkg/CpuDxe/CpuPageTable.c`: page table pool RO marking and
  `EnableReadOnlyPageWriteProtect` are stubbed out (`CR0.WP` kept clear),
  because the page table pool otherwise overlaps with kernel load addresses on
  smaller memory configurations.
- `UefiPayloadPkg/UefiPayloadEntry/UefiPayloadEntry.c`:
  - MCFG entries are published as `EFI_RESOURCE_MEMORY_RESERVED` (not plain
    `EFI_RESOURCE_MEMORY_MAPPED_IO`) so they show up in the UEFI memory map
    and therefore in Linux's `e820` as reserved. Without this, Linux's
    `is_mmconf_reserved()` refuses to use MMCONFIG.
  - `PhysicalAddressBits` is adapted to the CPU's 1-GiB-page support: 46 bits
    with 1-G pages (covers EC2 metal's 36 TiB PCIe BARs with ~130 pages of
    page tables), 40 bits otherwise (tiny page tables).
- `MdeModulePkg/Bus/Pci/PciHostBridgeDxe/PciHostBridge.c`: overlapping PCI
  root bridge apertures (common on EC2 metal with 20+ root bridges) no longer
  fatally ASSERT — overlapping `AddMemoryMappedIoSpace` or `AllocateMemorySpace`
  calls are logged and skipped.

See the top-level `UefiPayloadPkg/CHAINLOAD_IMPLEMENTATION.md` and
`UefiPayloadPkg/TEST_RESULTS.md` for the historical context of each fix.
