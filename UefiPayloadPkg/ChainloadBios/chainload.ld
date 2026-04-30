/*
 * Linker script for the BIOS ChainloadBios image.
 *
 * GRUB is configured through a Multiboot2 header (in .multiboot).  The image
 * is loaded at 1 MiB and runs identity-mapped.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)

SECTIONS
{
    . = 0x00100000;                 /* GRUB loads us at 1 MiB */

    .multiboot : {
        KEEP(*(.multiboot))
    }

    .text : ALIGN(16) {
        *(.text)
        *(.text.*)
    }

    .rodata : ALIGN(16) {
        *(.rodata)
        *(.rodata.*)
    }

    .data : ALIGN(16) {
        *(.data)
        *(.data.*)
    }

    .bss : ALIGN(16) {
        __bss_start = .;
        *(.bss)
        *(.bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.note.*)
        *(.eh_frame)
        *(.eh_frame_hdr)
        *(.comment)
    }
}
