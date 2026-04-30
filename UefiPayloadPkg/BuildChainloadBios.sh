#!/bin/bash
## @file
# Build the BIOS (Multiboot2) chainloader frontend and assemble a bootable
# hybrid ISO containing GRUB + ChainloadBios + UEFIPAYLOAD.fd.
#
# Prerequisites:
#   - Host gcc/ld (used via $CC/$LD or the EDK2 GCC5_BIN).
#   - edk2 toolchain (GCC5 / SRC tree bootstrapped via edksetup.sh + BaseTools).
#   - GRUB i386-pc module set (/usr/lib/grub/i386-pc or /usr/lib/grub2/i386-pc)
#     + mtools (mformat / mcopy / mkfs.vfat) for the bootable hard-disk image.
#   - An ISO-assembly toolchain for the optional hybrid ISO output. Any of
#     (a) grub-mkrescue + xorriso, or (b) grub2-mkimage + genisoimage will
#     do; the script picks whichever is available and skips the ISO step if
#     neither is present.
#
# Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
# SPDX-License-Identifier: BSD-2-Clause-Patent
##

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
EDK2_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

BUILD_TARGET="${BUILD_TARGET:-RELEASE}"
TOOL_CHAIN="${TOOL_CHAIN_TAG:-GCC5}"

# Host toolchain for the bare-metal frontend itself
CC="${CC:-${GCC5_BIN}gcc}"
LD="${LD:-ld}"

PAYLOAD_FD="$EDK2_DIR/Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/FV/UEFIPAYLOAD.fd"
OUT_DIR="$EDK2_DIR/Build/ChainloadBios"
ELF="$OUT_DIR/ChainloadBios.elf"
ISO="$OUT_DIR/ChainloadBios.iso"

cd "$EDK2_DIR"

if [ -z "$WORKSPACE" ]; then
    source edksetup.sh >/dev/null 2>&1
fi

# 1. Build the payload FV (same as UEFI build path)
if [ ! -f "$PAYLOAD_FD" ] || [ "$FORCE" = "1" ]; then
    echo "=== Building UniversalPayload FV ==="
    build -p UefiPayloadPkg/UefiPayloadPkg.dsc \
          -b "$BUILD_TARGET" -t "$TOOL_CHAIN" -a X64 \
          -D BOOTLOADER=SBL
fi
if [ ! -f "$PAYLOAD_FD" ]; then
    echo "ERROR: Payload FV not found at $PAYLOAD_FD"
    exit 1
fi

# 2. Build the BIOS chainloader ELF
echo "=== Building ChainloadBios ==="
make -C "$SCRIPT_DIR/ChainloadBios" CC="$CC" LD="$LD" \
     OUT_DIR="$OUT_DIR"

# 3. Assemble a bootable ISO (prefers xorriso via grub-mkrescue, falls back to
#    genisoimage + manual El Torito via grub2-mkimage).
ISO_ROOT="$OUT_DIR/iso"
rm -rf "$ISO_ROOT"
mkdir -p "$ISO_ROOT/boot/grub"
cp "$ELF" "$ISO_ROOT/boot/ChainloadBios.elf"
cp "$PAYLOAD_FD" "$ISO_ROOT/boot/UEFIPAYLOAD.fd"
cat > "$ISO_ROOT/boot/grub/grub.cfg" <<EOF
set timeout=0
set default=0
serial --unit=0 --speed=115200
terminal_input console serial
terminal_output console serial

menuentry "UefiPayload via BIOS Chainloader" {
    echo "Loading ChainloadBios.elf..."
    multiboot2 /boot/ChainloadBios.elf
    echo "Loading UEFIPAYLOAD.fd module..."
    module2    /boot/UEFIPAYLOAD.fd uefi_fv
    echo "Booting..."
    boot
}
EOF

if command -v grub-mkrescue >/dev/null 2>&1; then
    echo "=== Assembling GRUB rescue ISO via grub-mkrescue ==="
    grub-mkrescue -o "$ISO" "$ISO_ROOT" >/dev/null 2>&1
elif command -v grub2-mkrescue >/dev/null 2>&1 && command -v xorriso >/dev/null 2>&1; then
    echo "=== Assembling GRUB rescue ISO via grub2-mkrescue ==="
    grub2-mkrescue -o "$ISO" "$ISO_ROOT" >/dev/null 2>&1
elif command -v genisoimage >/dev/null 2>&1; then
    echo "=== Assembling GRUB ISO via genisoimage + grub2-mkimage ==="
    GRUB_PC=/usr/lib/grub/i386-pc
    if [ ! -d "$GRUB_PC" ]; then
        GRUB_PC=/usr/lib/grub2/i386-pc
    fi
    if [ ! -f "$GRUB_PC/cdboot.img" ]; then
        echo "ERROR: Cannot find GRUB i386-pc CD boot assets ($GRUB_PC)."
        exit 1
    fi
    GRUB_MKIMAGE="${GRUB_MKIMAGE:-grub2-mkimage}"
    command -v "$GRUB_MKIMAGE" >/dev/null 2>&1 || GRUB_MKIMAGE="grub-mkimage"
    command -v "$GRUB_MKIMAGE" >/dev/null 2>&1 || { echo "No grub mkimage found"; exit 1; }
    mkdir -p "$ISO_ROOT/boot/grub/i386-pc"
    "$GRUB_MKIMAGE" -O i386-pc-eltorito \
        -o "$OUT_DIR/cdcore.img" -p /boot/grub \
        biosdisk iso9660 multiboot2 serial configfile normal echo help \
        part_msdos fat ls cat
    cat "$GRUB_PC/cdboot.img" "$OUT_DIR/cdcore.img" > \
        "$ISO_ROOT/boot/grub/i386-pc/eltorito.img"
    # Copy module set so grub can look things up
    cp "$GRUB_PC"/*.mod "$GRUB_PC"/*.lst "$ISO_ROOT/boot/grub/i386-pc/" 2>/dev/null || true
    genisoimage -quiet -o "$ISO" -R -J \
        -b boot/grub/i386-pc/eltorito.img -no-emul-boot \
        -boot-load-size 4 -boot-info-table "$ISO_ROOT"
else
    echo "(no ISO tooling found - skipping ISO assembly.)"
fi

[ -f "$ISO" ] && echo "ISO: $ISO"

# 4. Assemble a bootable MBR/FAT32 hard-disk image (SeaBIOS-friendly).
HDD="$OUT_DIR/disk.img"
GRUB_PC=/usr/lib/grub/i386-pc
[ -d "$GRUB_PC" ] || GRUB_PC=/usr/lib/grub2/i386-pc
if [ -d "$GRUB_PC" ] && command -v sfdisk >/dev/null 2>&1 \
     && command -v mformat >/dev/null 2>&1 \
     && command -v mcopy   >/dev/null 2>&1; then
    echo "=== Assembling bootable hard-disk image ==="
    rm -f "$HDD"
    dd if=/dev/zero of="$HDD" bs=1M count=64 status=none
    sfdisk "$HDD" <<EOF >/dev/null 2>&1
label: dos
unit: sectors
start=2048, type=c, bootable
EOF
    # FAT32 partition image
    PART="$OUT_DIR/part1.img"
    dd if=/dev/zero of="$PART" bs=512 count=129024 status=none
    mkfs.vfat "$PART" >/dev/null
    mmd -i "$PART" ::/boot
    mmd -i "$PART" ::/boot/grub
    mmd -i "$PART" ::/boot/grub/i386-pc
    mcopy -i "$PART" "$ELF" ::/boot/ChainloadBios.elf
    mcopy -i "$PART" "$PAYLOAD_FD" ::/boot/UEFIPAYLOAD.fd
    for m in "$GRUB_PC"/*.mod "$GRUB_PC"/*.lst; do
        [ -e "$m" ] && mcopy -i "$PART" "$m" "::/boot/grub/i386-pc/$(basename $m)" 2>/dev/null || true
    done
    cat > "$OUT_DIR/grub.cfg" <<EOF
set timeout=0
set default=0
serial --unit=0 --speed=115200
terminal_input console serial
terminal_output console serial
menuentry "UefiPayload via BIOS Chainloader" {
    echo "Loading ChainloadBios.elf..."
    multiboot2 /boot/ChainloadBios.elf
    echo "Loading UEFIPAYLOAD.fd module..."
    module2 /boot/UEFIPAYLOAD.fd uefi_fv
    echo "Booting..."
    boot
}
EOF
    mcopy -i "$PART" "$OUT_DIR/grub.cfg" ::/boot/grub/grub.cfg
    dd if="$PART" of="$HDD" bs=512 seek=2048 conv=notrunc status=none

    # Core image + MBR
    cat > "$OUT_DIR/embed.cfg" <<EOF
serial --unit=0 --speed=115200
terminal_input console serial
terminal_output console serial
insmod part_msdos
insmod fat
insmod multiboot2
set root=(hd0,msdos1)
set prefix=(hd0,msdos1)/boot/grub
configfile (hd0,msdos1)/boot/grub/grub.cfg
EOF
    GRUB_MKIMAGE="${GRUB_MKIMAGE:-grub2-mkimage}"
    command -v "$GRUB_MKIMAGE" >/dev/null 2>&1 || GRUB_MKIMAGE="grub-mkimage"
    "$GRUB_MKIMAGE" -O i386-pc -o "$OUT_DIR/core.img" \
        -p "(hd0,msdos1)/boot/grub" -c "$OUT_DIR/embed.cfg" \
        biosdisk part_msdos fat multiboot2 serial configfile normal \
        echo help ls cat terminfo terminal
    python3 - <<PYEOF
with open("$HDD","r+b") as f:
    mbr = f.read(512)
    with open("$GRUB_PC/boot.img","rb") as g:
        new_mbr = g.read(512)
    out = bytearray(new_mbr)
    out[0x1b0:0x200] = mbr[0x1b0:0x200]
    out[0x1fe] = 0x55
    out[0x1ff] = 0xaa
    f.seek(0); f.write(bytes(out))
    with open("$OUT_DIR/core.img","rb") as c:
        core = c.read()
    f.seek(512); f.write(core)
PYEOF
    rm -f "$PART" "$OUT_DIR/core.img" "$OUT_DIR/grub.cfg" "$OUT_DIR/embed.cfg"
    echo "Hard disk image: $HDD"
fi

echo ""
echo "=== Build complete ==="
echo "ELF:      $ELF"
[ -f "$ISO" ] && echo "ISO:      $ISO"
echo "Payload:  $PAYLOAD_FD"
echo ""
echo "Test with QEMU (BIOS / SeaBIOS):"
echo "  qemu-system-x86_64 -m 1G -nographic -enable-kvm \\"
echo "    -cdrom $ISO -serial mon:stdio"
