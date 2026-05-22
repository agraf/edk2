#!/bin/bash
# install-espboot.sh -- Install the EspBoot resilient BIOS chainloader onto
# a target disk (block device or raw image file).
#
# What it does:
#   1. Build EspBoot if not already built (mbr.bin + stage2.bin).
#   2. Locate the ESP on the target disk via GPT (type C12A7328-...).
#   3. Mount / mtools-write the ESP and copy:
#        $CHAINLOADER -> /EFI/AMAZON/CHAINBIO.ELF
#        $PAYLOAD     -> /EFI/AMAZON/PAYLOAD.FD
#   4. Write the first 446 bytes of mbr.bin to LBA 0 (preserves the
#      existing partition table at offset 0x1BE).
#   5. Write stage2.bin to LBA 34 (in the GPT/first-partition gap).
#
# Optionally:
#   --remove-bios-boot  Delete any existing BIOS Boot Partition (type EF02)
#                       since EspBoot doesn't need it and keeping it around
#                       is a noisy waste of GPT space.
#
# This is intentionally conservative: we never touch the existing GPT
# entries, never touch the ESP filesystem layout (just add files), never
# touch any other partition.  Idempotent -- re-running is safe.
#
# Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail

usage() {
    cat <<EOF
Usage: $0 [options] <target>

Arguments:
  <target>              Disk to install onto.  Can be a block device
                        (e.g. /dev/nvme1n1) or a raw image file.

Options:
  --chainloader=PATH    ChainloadBios.elf to install
                        [default: \$EDK2/Build/ChainloadBios/ChainloadBios.elf]
  --payload=PATH        UEFIPAYLOAD.fd to install
                        [default: \$EDK2/Build/UefiPayloadPkgLegacy/DEBUG_GCC5/FV/UEFIPAYLOAD.fd]
  --mbr=PATH            mbr.bin                  [default: ./build/mbr.bin]
  --stage2=PATH         stage2.bin               [default: ./build/stage2.bin]
  --remove-bios-boot    Delete any BIOS_BOOT (EF02) partition (optional)
  --dry-run             Print what would be done, do nothing
  -h | --help           This help

Environment:
  EDK2                  Path to your edk2 checkout (auto-detected from script
                        location if it lives in UefiPayloadPkg/EspBoot/)
EOF
}

DRY_RUN=0
REMOVE_BIOS_BOOT=0
TARGET=""

# Detect the edk2 root from the script's location.
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
EDK2=${EDK2:-$(cd "$SCRIPT_DIR/../.." && pwd)}

CHAINLOADER="$EDK2/Build/ChainloadBios/ChainloadBios.elf"
PAYLOAD="$EDK2/Build/UefiPayloadPkgLegacy/DEBUG_GCC5/FV/UEFIPAYLOAD.fd"
MBR_BIN="$SCRIPT_DIR/build/mbr.bin"
STAGE2_BIN="$SCRIPT_DIR/build/stage2.bin"

while [ $# -gt 0 ]; do
    case "$1" in
        --chainloader=*)     CHAINLOADER="${1#*=}";;
        --payload=*)         PAYLOAD="${1#*=}";;
        --mbr=*)             MBR_BIN="${1#*=}";;
        --stage2=*)          STAGE2_BIN="${1#*=}";;
        --remove-bios-boot)  REMOVE_BIOS_BOOT=1;;
        --dry-run)           DRY_RUN=1;;
        -h|--help)           usage; exit 0;;
        --) shift; TARGET="$1"; break;;
        -*) echo "unknown option: $1" >&2; usage; exit 1;;
        *)  TARGET="$1";;
    esac
    shift
done

[ -n "$TARGET" ] || { usage; exit 1; }
[ -e "$TARGET" ] || { echo "ERROR: target $TARGET does not exist" >&2; exit 1; }

# Build mbr.bin and stage2.bin if missing.
if [ ! -f "$MBR_BIN" ] || [ ! -f "$STAGE2_BIN" ]; then
    echo ">> building EspBoot..."
    ( cd "$SCRIPT_DIR" && make )
fi

[ -f "$MBR_BIN" ]     || { echo "ERROR: missing $MBR_BIN" >&2; exit 1; }
[ -f "$STAGE2_BIN" ]  || { echo "ERROR: missing $STAGE2_BIN" >&2; exit 1; }
[ -f "$CHAINLOADER" ] || { echo "ERROR: missing $CHAINLOADER" >&2; exit 1; }
[ -f "$PAYLOAD" ]     || { echo "ERROR: missing $PAYLOAD" >&2; exit 1; }

run() {
    if [ "$DRY_RUN" = "1" ]; then
        echo "DRY RUN: $*"
    else
        eval "$@"
    fi
}

echo "Target:      $TARGET"
echo "Chainloader: $CHAINLOADER ($(stat -c%s "$CHAINLOADER") bytes)"
echo "Payload:     $PAYLOAD ($(stat -c%s "$PAYLOAD") bytes)"
echo "MBR:         $MBR_BIN ($(stat -c%s "$MBR_BIN") bytes)"
echo "Stage 2:     $STAGE2_BIN ($(stat -c%s "$STAGE2_BIN") bytes)"

# ---------------------------------------------------------------------------
# Locate the ESP via sgdisk.  We pick the first partition whose type-code is
# EF00 (EFI System Partition).
# ---------------------------------------------------------------------------
ESP_NUM=""
ESP_TYPECODE=""
ESP_LBA=""
ESP_END_LBA=""
BIOS_BOOT_NUM=""

# Walk all partitions; sgdisk -p prints a table at the bottom.
mapfile -t parts < <(sgdisk --print "$TARGET" \
    | awk '/^ *[0-9]+ +/ { print $1, $2, $3, $6 }')

for p in "${parts[@]}"; do
    set -- $p
    num=$1; first=$2; last=$3; tcode=$4
    case "$tcode" in
        EF00)
            if [ -z "$ESP_NUM" ]; then
                ESP_NUM=$num
                ESP_LBA=$first
                ESP_END_LBA=$last
                ESP_TYPECODE=$tcode
            fi
            ;;
        EF02)
            BIOS_BOOT_NUM=$num
            ;;
    esac
done

if [ -z "$ESP_NUM" ]; then
    echo "ERROR: no ESP (type EF00) found on $TARGET" >&2
    echo "       sgdisk --print output:" >&2
    sgdisk --print "$TARGET" >&2
    exit 1
fi

ESP_OFFSET=$((ESP_LBA * 512))
ESP_BYTES=$(( (ESP_END_LBA - ESP_LBA + 1) * 512 ))

echo
echo "ESP:         partition #$ESP_NUM, LBA $ESP_LBA..$ESP_END_LBA ($((ESP_BYTES / 1024 / 1024)) MiB)"
[ -n "$BIOS_BOOT_NUM" ] && echo "BIOS_BOOT:   partition #$BIOS_BOOT_NUM (will be removed: $([ $REMOVE_BIOS_BOOT = 1 ] && echo yes || echo no))"

# Calculate ESP free space requirement.  Chainloader + payload + a tiny
# fudge factor for FAT overhead.
NEEDED=$(( $(stat -c%s "$CHAINLOADER") + $(stat -c%s "$PAYLOAD") + 65536 ))
if [ $NEEDED -gt $ESP_BYTES ]; then
    echo "ERROR: ESP is $ESP_BYTES bytes but we need $NEEDED" >&2
    echo "       grow the ESP first" >&2
    exit 1
fi

# ---------------------------------------------------------------------------
# 1. Copy chainloader + payload to ESP/EFI/AMAZON/.
# ---------------------------------------------------------------------------
echo
echo ">> copying files to ESP..."
export MTOOLS_SKIP_CHECK=1

# Make sure /EFI and /EFI/AMAZON exist; ignore "directory exists" errors.
run "mmd  -i '$TARGET'@@$ESP_OFFSET ::EFI 2>/dev/null || true"
run "mmd  -i '$TARGET'@@$ESP_OFFSET ::EFI/AMAZON 2>/dev/null || true"

# Copy with -o to overwrite an existing file.
run "mcopy -o -i '$TARGET'@@$ESP_OFFSET '$CHAINLOADER' ::EFI/AMAZON/CHAINBIO.ELF"
run "mcopy -o -i '$TARGET'@@$ESP_OFFSET '$PAYLOAD'     ::EFI/AMAZON/PAYLOAD.FD"

if [ "$DRY_RUN" = "0" ]; then
    echo ">> ESP listing:"
    mdir -i "$TARGET"@@$ESP_OFFSET ::EFI/AMAZON
fi

# ---------------------------------------------------------------------------
# 2. Write MBR boot block.  ONLY the first 446 bytes -- preserves the
#    on-disk partition table at offsets 0x1BE..0x1FD and the boot
#    signature at 0x1FE..0x1FF.
# ---------------------------------------------------------------------------
echo
echo ">> writing MBR boot block (first 446 bytes only)..."
MBR_SIZE=$(stat -c%s "$MBR_BIN")
if [ $MBR_SIZE -gt 446 ]; then
    echo "ERROR: $MBR_BIN is $MBR_SIZE bytes (>446)" >&2
    exit 1
fi
run "dd if='$MBR_BIN' of='$TARGET' bs=1 count=446 conv=notrunc status=none"

# ---------------------------------------------------------------------------
# 3. Write stage 2 to LBA 34.  The GPT entries occupy LBA 2..33; LBA 34..63
#    is the standard reserved gap before the first partition.
# ---------------------------------------------------------------------------
echo
echo ">> writing stage 2 to LBA 34..."
STAGE2_SIZE=$(stat -c%s "$STAGE2_BIN")
if [ $STAGE2_SIZE -gt 15360 ]; then
    echo "ERROR: $STAGE2_BIN is $STAGE2_SIZE bytes (>15360)" >&2
    exit 1
fi
run "dd if='$STAGE2_BIN' of='$TARGET' bs=512 seek=34 conv=notrunc status=none"

# Verify stage 2 didn't bleed into the first partition region.  ESP_LBA
# could be 64 (ESXi) or 2048 (most distros); either way LBA 34..(ESP_LBA-1)
# must be at least 30 sectors.
GAP=$(( ESP_LBA - 34 ))
if [ $GAP -lt 30 ]; then
    echo "WARNING: only $GAP sectors between LBA 34 and ESP at LBA $ESP_LBA"
    echo "         stage 2 is up to 30 sectors and may overlap the first partition."
fi

# ---------------------------------------------------------------------------
# 4. Optionally remove the BIOS_BOOT partition.  EspBoot doesn't need it.
# ---------------------------------------------------------------------------
if [ "$REMOVE_BIOS_BOOT" = "1" ] && [ -n "$BIOS_BOOT_NUM" ]; then
    echo
    echo ">> removing BIOS_BOOT partition #$BIOS_BOOT_NUM..."
    run "sgdisk --delete=$BIOS_BOOT_NUM '$TARGET' >/dev/null"
fi

echo
echo "EspBoot installed successfully."
echo
echo "On next boot, SeaBIOS will run our 446-byte MBR (LBA 0), which loads"
echo "stage 2 from LBA 34, which reads /EFI/AMAZON/CHAINBIO.ELF and"
echo "/EFI/AMAZON/PAYLOAD.FD from the ESP and hands off to edk2."
