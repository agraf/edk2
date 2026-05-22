#!/bin/bash
# Build a QEMU test disk image to exercise EspBoot end-to-end.
#
# Layout produced:
#   LBA 0           our mbr.bin (193 bytes, partition table preserved)
#   LBA 1-33        GPT primary header + entries
#   LBA 34-63       our stage2.bin (~5 KiB, padded to 30 sectors)
#   LBA 64..        ESP (FAT16 100 MiB)
#                     /EFI/AMAZON/CHAINBIO.ELF
#                     /EFI/AMAZON/PAYLOAD.FD
set -euo pipefail

cd "$(dirname "$0")"

EDK2=$(cd "$(dirname "$0")/../.." && pwd)
OUT_DIR=${OUT_DIR:-./build}
DISK=${DISK:-/tmp/espboot-test.img}
MBR_BIN=$OUT_DIR/mbr.bin
STAGE2_BIN=$OUT_DIR/stage2.bin
CHAINLOADER=${CHAINLOADER:-$EDK2/Build/ChainloadBios/ChainloadBios.elf}
PAYLOAD=${PAYLOAD:-$EDK2/Build/UefiPayloadPkgLegacy/DEBUG_GCC5/FV/UEFIPAYLOAD.fd}

[ -f "$MBR_BIN" ]     || { echo "missing $MBR_BIN -- run make first";    exit 1; }
[ -f "$STAGE2_BIN" ]  || { echo "missing $STAGE2_BIN -- run make first"; exit 1; }
[ -f "$CHAINLOADER" ] || { echo "missing $CHAINLOADER";                  exit 1; }
[ -f "$PAYLOAD" ]     || { echo "missing $PAYLOAD";                      exit 1; }

DISK_BYTES=$((128 * 1024 * 1024))    # 128 MiB

echo ">> creating disk image $DISK ($DISK_BYTES bytes)"
rm -f "$DISK"
truncate -s $DISK_BYTES "$DISK"

# Create GPT with one ESP partition.  Use 1-sector alignment so the
# partition layout matches ESXi exactly (ESP at LBA 64).  --align-end
# keeps sgdisk from re-aligning the end to a 1-MiB boundary.
echo ">> partitioning..."
sgdisk --clear --set-alignment=1 \
       --new=1:64:204863 --typecode=1:EF00 --change-name=1:BOOT \
       "$DISK" >/dev/null

# Discover the actual partition offset (in case sgdisk re-aligned anyway).
ESP_LBA=$(sgdisk --info=1 "$DISK" | awk -F': ' '/First sector/ { print $2 }' | awk '{print $1}')
ESP_END=$(sgdisk --info=1 "$DISK" | awk -F': ' '/Last sector/  { print $2 }' | awk '{print $1}')
ESP_BYTES=$(( (ESP_END - ESP_LBA + 1) * 512 ))
echo ">> ESP at LBA $ESP_LBA, $((ESP_BYTES / 1024 / 1024)) MiB"

# Format the ESP as FAT16 (matches ESXi)
echo ">> formatting ESP as FAT16..."
LOOP=$(losetup --find --show --offset=$((ESP_LBA*512)) --sizelimit=$ESP_BYTES "$DISK")
trap "losetup -d $LOOP 2>/dev/null || true" EXIT
mkfs.fat -F 16 -n BOOT "$LOOP" >/dev/null
sync
losetup -d "$LOOP"
trap - EXIT

# Populate the ESP via mtools (no kernel mount needed).
export MTOOLS_SKIP_CHECK=1
echo ">> populating ESP..."
ESP_OFF=$((ESP_LBA*512))
mmd  -i "$DISK"@@$ESP_OFF ::EFI
mmd  -i "$DISK"@@$ESP_OFF ::EFI/AMAZON
mcopy -i "$DISK"@@$ESP_OFF "$CHAINLOADER" ::EFI/AMAZON/CHAINBIO.ELF
mcopy -i "$DISK"@@$ESP_OFF "$PAYLOAD"     ::EFI/AMAZON/PAYLOAD.FD

# Verify
echo ">> ESP contents:"
mdir -i "$DISK"@@$ESP_OFF ::EFI/AMAZON

# Write our boot blocks.
# IMPORTANT: write only the first 446 bytes of mbr.bin so we don't clobber
# the partition table that sgdisk just laid down at byte 0x1BE.
echo ">> writing MBR boot code (first 446 bytes only) to LBA 0..."
dd if="$MBR_BIN" of="$DISK" bs=1 count=446 conv=notrunc status=none

echo ">> writing stage 2 to LBA 34..."
dd if="$STAGE2_BIN" of="$DISK" bs=512 seek=34 conv=notrunc status=none

# Sanity check
echo ">> final layout:"
sgdisk --print "$DISK" 2>&1 | grep -A 20 "Number"

echo ">> done.  $DISK is $(stat -c%s "$DISK") bytes"
