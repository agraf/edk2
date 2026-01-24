# ChainloadApp

A UEFI application that chainloads UniversalPayload from a running UEFI environment.

## Overview

ChainloadApp embeds a complete UniversalPayload binary and transfers control to it after calling `ExitBootServices()`. This enables testing payload changes without reflashing firmware or modifying the boot chain.

## How It Works

1. **Payload Embedding**: The payload binary is embedded as a C array in `EmbeddedPayload.h`, generated at build time in the build directory from the compiled payload FD file.

2. **HOB Construction**: ChainloadApp builds Hand-Off Blocks (HOBs) to pass system configuration to the payload:
   - ACPI tables (RSDP from UEFI configuration table)
   - SMBIOS tables (entry point from UEFI configuration table)
   - Memory map (converted from UEFI memory map)
   - PCI root bridges (with ResourceAssigned=TRUE to preserve BARs)
   - Serial port configuration
   - ExtraData HOB with payload FV location

3. **Control Transfer**: After building HOBs and calling `ExitBootServices()`, ChainloadApp jumps to the payload entry point with the HOB list pointer.

## Building

### Automated Build (Recommended)

Use the build script which handles all steps automatically:

```bash
cd /path/to/edk2
source edksetup.sh
./UefiPayloadPkg/BuildChainloadEmbedded.sh
```

For DEBUG builds:
```bash
BUILD_TARGET=DEBUG ./UefiPayloadPkg/BuildChainloadEmbedded.sh
```

### Manual Build Steps

```bash
cd /path/to/edk2
source edksetup.sh

# 1. Build the payload
build -p UefiPayloadPkg/UefiPayloadPkg.dsc \
      -b RELEASE \
      -t GCC5 \
      -a X64 \
      -D BOOTLOADER=SBL

# 2. Generate the embedded payload header in build directory
mkdir -p Build/UefiPayloadPkgLegacy/RELEASE_GCC5/X64/UefiPayloadPkg/ChainloadApp/ChainloadApp/DEBUG
python3 UefiPayloadPkg/ChainloadApp/GenPayloadHdr.py \
    Build/UefiPayloadPkgLegacy/RELEASE_GCC5/FV/UEFIPAYLOAD.fd \
    Build/UefiPayloadPkgLegacy/RELEASE_GCC5/X64/UefiPayloadPkg/ChainloadApp/ChainloadApp/DEBUG/EmbeddedPayload.h

# 3. Build ChainloadApp
build -p UefiPayloadPkg/UefiPayloadPkg.dsc \
      -b RELEASE \
      -t GCC5 \
      -a X64 \
      -D BOOTLOADER=SBL \
      -D BUILD_CHAINLOAD \
      -m UefiPayloadPkg/ChainloadApp/ChainloadApp.inf
```

The resulting EFI application is at:
`Build/UefiPayloadPkgLegacy/RELEASE_GCC5/X64/ChainloadApp.efi`

For DEBUG builds, replace `RELEASE` with `DEBUG` in all commands.

## Testing with QEMU

### Using PXE/TFTP Boot (Recommended)

This method uses QEMU's built-in TFTP server to boot ChainloadApp directly:

```bash
# RELEASE build
qemu-system-x86_64 \
    -bios /path/to/OVMF_CODE.fd \
    -m 1G \
    -nographic \
    -enable-kvm \
    -net none \
    -netdev user,tftp=Build/UefiPayloadPkgLegacy/RELEASE_GCC5/X64/,bootfile=ChainloadApp.efi,id=nd \
    -device virtio-net-pci,netdev=nd

# DEBUG build
qemu-system-x86_64 \
    -bios /path/to/OVMF_CODE.fd \
    -m 1G \
    -nographic \
    -enable-kvm \
    -net none \
    -netdev user,tftp=Build/UefiPayloadPkgLegacy/DEBUG_GCC5/X64/,bootfile=ChainloadApp.efi,id=nd \
    -device virtio-net-pci,netdev=nd
```

### Using FAT Filesystem

Alternatively, copy ChainloadApp.efi to a FAT-formatted disk image or directory:

```bash
mkdir -p root
cp Build/UefiPayloadPkgLegacy/RELEASE_GCC5/X64/ChainloadApp.efi root/

qemu-system-x86_64 \
    -bios /path/to/OVMF_CODE.fd \
    -m 1G \
    -nographic \
    -enable-kvm \
    -drive file=fat:rw:root,format=raw
```

Then from the UEFI Shell:
```
Shell> fs0:
FS0:\> ChainloadApp.efi
```

## Expected Output

```
Chainload Application - embedded payload (7340032 bytes)
Found SMBIOS at 0x3F91A000
Found ACPI 2.0 RSDP at 0x3FB7E014
Failed to allocate at 0x800000, trying any address
Copying payload to 0x3DE7C000
Getting memory map...
Building HOB list...
...
[CHAIN] ExitBootServices OK
[CHAIN] Jumping to payload at 0x3DE7D634
...
UEFI Interactive Shell v2.2
EDK II
Shell>
```

## Limitations

- The payload is loaded at a dynamic address (not the preferred 0x800000) because OVMF typically has that memory region in use
- PCI devices show "No mapping found" because the chainloaded environment doesn't have access to the original block devices
- The embedded payload increases the EFI application size significantly (~7MB)

## Files

- `ChainloadApp.c` - Main application source
- `ChainloadApp.inf` - EDK2 module definition
- `GenPayloadHdr.py` - Script to convert payload binary to C header
- `EmbeddedPayload.h` - Generated file containing embedded payload (not in git)
