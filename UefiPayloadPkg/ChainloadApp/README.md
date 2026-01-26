# ChainloadApp

A UEFI application that chainloads UniversalPayload from a running UEFI environment.

## Overview

ChainloadApp embeds a complete UniversalPayload binary and transfers control to it after calling `ExitBootServices()`. This enables testing payload changes without reflashing firmware or modifying the boot chain.

## Supported Architectures

- **X64**: Full support
- **AARCH64**: Full support (requires GCC 12+ or equivalent cross-compiler)

## How It Works

1. **Payload Embedding**: The payload binary is embedded as a C array in `EmbeddedPayload.h`, generated at build time in the build directory from the compiled payload FD file.

2. **HOB Construction**: ChainloadApp builds Hand-Off Blocks (HOBs) to pass system configuration to the payload:
   - ACPI tables (RSDP from UEFI configuration table)
   - SMBIOS tables (entry point from UEFI configuration table)
   - Memory map (converted from UEFI memory map, including MMIO regions)
   - PCI root bridges (with ResourceAssigned=TRUE to preserve BARs)
   - Serial port configuration
   - ExtraData HOB with payload FV location

3. **Control Transfer**: After building HOBs and calling `ExitBootServices()`, ChainloadApp jumps to the payload entry point with the HOB list pointer.

## Building

### X64 Build

#### Automated Build (Recommended)

```bash
cd /path/to/edk2
source edksetup.sh
./UefiPayloadPkg/BuildChainloadEmbedded.sh
```

For DEBUG builds:
```bash
BUILD_TARGET=DEBUG ./UefiPayloadPkg/BuildChainloadEmbedded.sh
```

#### Manual Build Steps

```bash
cd /path/to/edk2
source edksetup.sh

# 1. Build the payload
build -p UefiPayloadPkg/UefiPayloadPkg.dsc -b RELEASE -t GCC5 -a X64 -D BOOTLOADER=SBL

# 2. Generate the embedded payload header
python3 UefiPayloadPkg/ChainloadApp/GenPayloadHdr.py \
    Build/UefiPayloadPkgLegacy/RELEASE_GCC5/FV/UEFIPAYLOAD.fd \
    UefiPayloadPkg/ChainloadApp/EmbeddedPayload.h

# 3. Build ChainloadApp
build -p UefiPayloadPkg/UefiPayloadPkg.dsc -b RELEASE -t GCC5 -a X64 \
      -D BOOTLOADER=SBL -D BUILD_CHAINLOAD
```

Output: `Build/UefiPayloadPkgLegacy/RELEASE_GCC5/X64/ChainloadApp.efi`

### AARCH64 Build

AARCH64 builds require a cross-compiler with GCC 12+ (older versions lack required warning flags for OpenSSL).

#### Using Nix (Recommended)

```bash
cd /path/to/edk2
source edksetup.sh

# Build payload and ChainloadApp in one nix-shell session
nix-shell -p pkgsCross.aarch64-multiplatform.buildPackages.gcc --run '
  export GCC5_AARCH64_PREFIX=aarch64-unknown-linux-gnu-

  # 1. Build the payload
  build -a AARCH64 -t GCC5 -p UefiPayloadPkg/UefiPayloadPkg.dsc -D BOOTLOADER=SBL -b DEBUG

  # 2. Generate embedded payload header
  python3 UefiPayloadPkg/ChainloadApp/GenPayloadHdr.py \
      Build/UefiPayloadPkgLegacy/DEBUG_GCC5/FV/UEFIPAYLOAD.fd \
      UefiPayloadPkg/ChainloadApp/EmbeddedPayload.h

  # 3. Build ChainloadApp with embedded payload
  build -a AARCH64 -t GCC5 -p UefiPayloadPkg/UefiPayloadPkg.dsc \
        -D BOOTLOADER=SBL -D BUILD_CHAINLOAD -b DEBUG
'
```

Output: `Build/UefiPayloadPkgLegacy/DEBUG_GCC5/AARCH64/ChainloadApp.efi`

#### Using System Cross-Compiler

If you have `aarch64-linux-gnu-gcc` (version 12+) installed:

```bash
export GCC5_AARCH64_PREFIX=aarch64-linux-gnu-
# Then follow the same build steps as above
```

## Testing with QEMU

### X64 with OVMF

```bash
qemu-system-x86_64 \
    -bios /path/to/OVMF_CODE.fd \
    -m 1G -nographic -enable-kvm \
    -netdev user,tftp=Build/UefiPayloadPkgLegacy/RELEASE_GCC5/X64/,bootfile=ChainloadApp.efi,id=nd \
    -device virtio-net-pci,netdev=nd
```

### AARCH64 with QEMU virt

Create a FAT disk image with ChainloadApp:

```bash
# Create disk image
dd if=/dev/zero of=disk.img bs=1M count=64
mkfs.vfat disk.img
mkdir -p mnt && sudo mount disk.img mnt
sudo mkdir -p mnt/EFI/BOOT
sudo cp Build/UefiPayloadPkgLegacy/DEBUG_GCC5/AARCH64/ChainloadApp.efi mnt/EFI/BOOT/BOOTAA64.EFI
sudo umount mnt && rmdir mnt

# Run QEMU
qemu-system-aarch64 \
    -M virt -cpu cortex-a57 -m 1G -nographic \
    -bios /path/to/edk2-aarch64-code.fd \
    -drive file=disk.img,format=raw,if=virtio
```

The chainloaded payload will boot automatically as the default boot option.

## Expected Output

### X64
```
Chainload Application - embedded payload (7340032 bytes)
Found SMBIOS at 0x3F91A000
Found ACPI 2.0 RSDP at 0x3FB7E014
Copying payload to 0x3DE7C000
...
UEFI Interactive Shell v2.2
Shell>
```

### AARCH64
```
Chainload Application - embedded payload (9437184 bytes)
Found SMBIOS at 0x7FED0000
Found ACPI 2.0 RSDP at 0x7CB43018
Copying payload to 0x7B545000
GCD map: 15 entries, 7 MMIO
...
UEFI Interactive Shell v2.2
Shell>
```

## Architecture-Specific Notes

### AARCH64

- **MMIO Mapping**: ChainloadApp automatically discovers MMIO regions from the GCD memory map and passes them to the payload via the SBL memory map HOB with type E820_MMIO (5). This ensures devices like the PL031 RTC are properly mapped.

- **Entry Point Detection**: AARCH64 FVs have a branch instruction at offset 0. ChainloadApp detects this and uses offset 0 as the entry point instead of parsing PE headers.

- **Cross-Compiler Requirements**: GCC 12+ is required due to OpenSSL build flags. Use nix or ensure your cross-compiler is recent enough.

## Limitations

- The payload is loaded at a dynamic address (not the preferred 0x800000) because the host firmware typically has that memory region in use
- PCI devices show "No mapping found" because the chainloaded environment doesn't have access to the original block devices
- The embedded payload increases the EFI application size significantly (~7-9MB)

## Files

- `ChainloadApp.c` - Main application source
- `ChainloadApp.inf` - EDK2 module definition
- `GenPayloadHdr.py` - Script to convert payload binary to C header
- `EmbeddedPayload.h` - Generated file containing embedded payload (not in git)
