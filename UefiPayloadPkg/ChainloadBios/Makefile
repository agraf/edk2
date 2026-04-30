# @file
#  Makefile for the BIOS (Multiboot2) ChainloadBios frontend.
#
#  This is NOT an EDK II build - ChainloadBios is bare-metal x86_64 code that
#  GRUB loads via Multiboot2.  We just use plain GCC + LD.
#
#  Build output:  $(OUT_DIR)/ChainloadBios.elf  (ELF64, multiboot2-tagged)
#
#  Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

SRCDIR  := $(dir $(lastword $(MAKEFILE_LIST)))
OUT_DIR ?= $(SRCDIR)build

CC  ?= gcc
LD  ?= ld

CFLAGS  := \
    -m64 -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-pic -fno-pie -mno-red-zone \
    -mcmodel=kernel -mno-sse -mno-sse2 -mno-mmx -mno-80387 \
    -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -O2 -Wall -Wextra -Wno-unused-parameter \
    -Wno-unused-function -Wno-unused-variable

ASFLAGS := -m64 -ffreestanding

LDFLAGS := -nostdlib -no-pie -z noexecstack -z max-page-size=0x1000

OBJS := \
    $(OUT_DIR)/start.o \
    $(OUT_DIR)/jump.o  \
    $(OUT_DIR)/chainload.o

all: $(OUT_DIR)/ChainloadBios.elf

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(OUT_DIR)/start.o: $(SRCDIR)start.S | $(OUT_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(OUT_DIR)/jump.o: $(SRCDIR)jump.S | $(OUT_DIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(OUT_DIR)/chainload.o: $(SRCDIR)chainload.c | $(OUT_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT_DIR)/ChainloadBios.elf: $(OBJS) $(SRCDIR)chainload.ld
	$(LD) $(LDFLAGS) -T $(SRCDIR)chainload.ld -o $@ $(OBJS)

clean:
	rm -rf $(OUT_DIR)

.PHONY: all clean
