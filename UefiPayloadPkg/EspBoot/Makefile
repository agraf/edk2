# @file
#  Makefile for the EspBoot loader (resilient BIOS chain to UEFI payload).
#
#  Builds two flat binaries:
#    mbr.bin     - 446 bytes, written to disk LBA 0 (boot block)
#    stage2.bin  - up to 15360 bytes (30 sectors), written to LBA 34..63
#
#  Both are pure bare-metal x86 code; no edk2 build is involved.
#
#  Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

SRCDIR  := $(dir $(lastword $(MAKEFILE_LIST)))
OUT_DIR ?= $(SRCDIR)build

CC      ?= gcc
LD      ?= ld
OBJCOPY ?= objcopy

# 32-bit i386 freestanding.  -fno-pic keeps the code position-dependent
# (matching our linker scripts pinning .text to fixed addresses).  -mno-sse
# avoids floats/SIMD which would need init we don't do.
CFLAGS  := \
    -m32 -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-pic -fno-pie -fno-asynchronous-unwind-tables \
    -mno-sse -mno-sse2 -mno-mmx -mno-80387 \
    -Os -Wall -Wextra \
    -Wno-unused-parameter -Wno-unused-function \
    -Wno-unused-variable -Wno-address-of-packed-member

# .S files include both 16-bit and 32-bit code; let the assembler pick.
ASFLAGS := -m32 -ffreestanding

LDFLAGS := -nostdlib -no-pie

MBR_OBJS    := $(OUT_DIR)/mbr.o
STAGE2_OBJS := \
    $(OUT_DIR)/stage2_entry.o \
    $(OUT_DIR)/stage2_main.o

.PHONY: all clean
all: $(OUT_DIR)/mbr.bin $(OUT_DIR)/stage2.bin

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(OUT_DIR)/mbr.o: $(SRCDIR)mbr.S | $(OUT_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(OUT_DIR)/stage2_entry.o: $(SRCDIR)stage2_entry.S | $(OUT_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(OUT_DIR)/stage2_main.o: $(SRCDIR)stage2_main.c | $(OUT_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT_DIR)/mbr.elf: $(MBR_OBJS) $(SRCDIR)mbr.ld
	$(LD) $(LDFLAGS) -T $(SRCDIR)mbr.ld -o $@ $(MBR_OBJS)

$(OUT_DIR)/stage2.elf: $(STAGE2_OBJS) $(SRCDIR)stage2.ld
	$(LD) $(LDFLAGS) -T $(SRCDIR)stage2.ld -o $@ $(STAGE2_OBJS)

# mbr.bin: pure boot code, 446 bytes.  install-espboot.sh writes only the
# first 446 bytes from this file to sector 0, leaving the on-disk
# partition table untouched.
$(OUT_DIR)/mbr.bin: $(OUT_DIR)/mbr.elf
	$(OBJCOPY) -O binary $< $@
	@size=$$(stat -c%s $@); \
	  if [ $$size -gt 446 ]; then \
	    echo "ERROR: mbr.bin is $$size bytes (>446)"; exit 1; \
	  fi
	@echo "mbr.bin    = $$(stat -c%s $@) bytes (max 446)"

# stage2.bin: the 32-bit PM landing pad + FAT16/32 reader + ELF loader +
# multiboot2 builder.  Padded with zeros to the next 512-byte boundary so
# the installer can do a clean dd.
$(OUT_DIR)/stage2.bin: $(OUT_DIR)/stage2.elf
	$(OBJCOPY) -O binary $< $@
	@size=$$(stat -c%s $@); \
	  if [ $$size -gt 15360 ]; then \
	    echo "ERROR: stage2.bin is $$size bytes (>15360)"; exit 1; \
	  fi; \
	  pad=$$(( (512 - (size % 512)) % 512 )); \
	  if [ $$pad -gt 0 ]; then dd if=/dev/zero bs=1 count=$$pad >> $@ 2>/dev/null; fi
	@echo "stage2.bin = $$(stat -c%s $@) bytes (max 15360, padded to sector)"

clean:
	rm -rf $(OUT_DIR)
