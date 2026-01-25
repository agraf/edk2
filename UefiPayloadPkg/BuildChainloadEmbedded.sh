#!/bin/bash
## @file
# Build ChainloadApp with embedded payload
#
# Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
# SPDX-License-Identifier: BSD-2-Clause-Patent
##

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
EDK2_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

# Build configuration
BUILD_TARGET="${BUILD_TARGET:-RELEASE}"
ARCH="${ARCH:-X64}"

# Select toolchain based on architecture
if [ "$ARCH" = "AARCH64" ]; then
    TOOL_CHAIN="${TOOL_CHAIN_TAG:-GCC49}"
    export GCC49_AARCH64_PREFIX="${GCC49_AARCH64_PREFIX:-aarch64-unknown-linux-gnu-}"
else
    TOOL_CHAIN="${TOOL_CHAIN_TAG:-GCC5}"
fi

cd "$EDK2_DIR"

# Source edksetup if not already done
if [ -z "$WORKSPACE" ]; then
    source edksetup.sh
fi

echo "=== Building UniversalPayload ($BUILD_TARGET, $ARCH) ==="
build -p UefiPayloadPkg/UefiPayloadPkg.dsc \
      -b "$BUILD_TARGET" \
      -t "$TOOL_CHAIN" \
      -a "$ARCH" \
      -D BOOTLOADER=SBL

PAYLOAD_FD="$EDK2_DIR/Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/FV/UEFIPAYLOAD.fd"

if [ ! -f "$PAYLOAD_FD" ]; then
    echo "Error: Payload not found at $PAYLOAD_FD"
    exit 1
fi

echo "=== Generating embedded payload header ==="
BUILD_DIR="$EDK2_DIR/Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/${ARCH}/UefiPayloadPkg/ChainloadApp/ChainloadApp/DEBUG"
mkdir -p "$BUILD_DIR"
PAYLOAD_HDR="$BUILD_DIR/EmbeddedPayload.h"
python3 "$SCRIPT_DIR/ChainloadApp/GenPayloadHdr.py" "$PAYLOAD_FD" "$PAYLOAD_HDR"

echo "=== Building ChainloadApp ==="
build -p UefiPayloadPkg/UefiPayloadPkg.dsc \
      -b "$BUILD_TARGET" \
      -t "$TOOL_CHAIN" \
      -a "$ARCH" \
      -D BOOTLOADER=SBL \
      -D BUILD_CHAINLOAD \
      -m UefiPayloadPkg/ChainloadApp/ChainloadApp.inf

CHAINLOAD_EFI="$EDK2_DIR/Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/${ARCH}/ChainloadApp.efi"

echo ""
echo "=== Build complete ==="
echo "Payload:      $PAYLOAD_FD"
echo "ChainloadApp: $CHAINLOAD_EFI"
echo ""
if [ "$ARCH" = "X64" ]; then
    echo "Test with QEMU (X64):"
    echo "  qemu-system-x86_64 -bios /path/to/OVMF_CODE.fd -m 1G -nographic -enable-kvm \\"
    echo "    -net none -netdev user,tftp=Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/${ARCH}/,bootfile=ChainloadApp.efi,id=nd \\"
    echo "    -device virtio-net-pci,netdev=nd"
else
    echo "Test with QEMU (AArch64):"
    echo "  qemu-system-aarch64 -M virt -cpu cortex-a57 -m 1G -nographic \\"
    echo "    -bios /path/to/AAVMF_CODE.fd \\"
    echo "    -net none -netdev user,tftp=Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/${ARCH}/,bootfile=ChainloadApp.efi,id=nd \\"
    echo "    -device virtio-net-pci,netdev=nd"
fi
