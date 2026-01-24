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
TOOL_CHAIN="${TOOL_CHAIN_TAG:-GCC5}"

cd "$EDK2_DIR"

# Source edksetup if not already done
if [ -z "$WORKSPACE" ]; then
    source edksetup.sh
fi

echo "=== Building UniversalPayload ($BUILD_TARGET) ==="
build -p UefiPayloadPkg/UefiPayloadPkg.dsc \
      -b "$BUILD_TARGET" \
      -t "$TOOL_CHAIN" \
      -a X64 \
      -D BOOTLOADER=SBL

PAYLOAD_FD="$EDK2_DIR/Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/FV/UEFIPAYLOAD.fd"

if [ ! -f "$PAYLOAD_FD" ]; then
    echo "Error: Payload not found at $PAYLOAD_FD"
    exit 1
fi

echo "=== Generating embedded payload header ==="
BUILD_DIR="$EDK2_DIR/Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/X64/UefiPayloadPkg/ChainloadApp/ChainloadApp/DEBUG"
mkdir -p "$BUILD_DIR"
PAYLOAD_HDR="$BUILD_DIR/EmbeddedPayload.h"
python3 "$SCRIPT_DIR/ChainloadApp/GenPayloadHdr.py" "$PAYLOAD_FD" "$PAYLOAD_HDR"

echo "=== Building ChainloadApp ==="
build -p UefiPayloadPkg/UefiPayloadPkg.dsc \
      -b "$BUILD_TARGET" \
      -t "$TOOL_CHAIN" \
      -a X64 \
      -D BOOTLOADER=SBL \
      -D BUILD_CHAINLOAD \
      -m UefiPayloadPkg/ChainloadApp/ChainloadApp.inf

CHAINLOAD_EFI="$EDK2_DIR/Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/X64/ChainloadApp.efi"

echo ""
echo "=== Build complete ==="
echo "Payload:      $PAYLOAD_FD"
echo "ChainloadApp: $CHAINLOAD_EFI"
echo ""
echo "Test with QEMU:"
echo "  qemu-system-x86_64 -bios /path/to/OVMF_CODE.fd -m 1G -nographic -enable-kvm \\"
echo "    -net none -netdev user,tftp=Build/UefiPayloadPkgLegacy/${BUILD_TARGET}_${TOOL_CHAIN}/X64/,bootfile=ChainloadApp.efi,id=nd \\"
echo "    -device virtio-net-pci,netdev=nd"
