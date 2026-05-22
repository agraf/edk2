/** @file
 * Linker script for EspBoot stage 2 (LBA 34..63 boot blob).
 *
 * The MBR loads us at physical address 0x7E00 in 16-bit real mode.  The
 * stage 2 image must fit in 30 sectors (15,360 bytes).
 *
 * Layout:
 *   0x7E00:  .text.entry      (16-bit RM landing pad + GDT setup +
 *                              switch to 32-bit PM)
 *   0x7Eyy:  .text            (32-bit PM C code: stage2_main, FAT/GPT
 *                              parser, ELF loader, MB2 builder, BIOS
 *                              trampolines)
 *   .rodata, .data, .bss     (also live within the 15 KiB budget; .bss
 *                              is zero-filled in the binary so we don't
 *                              have to do it at runtime)
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

OUTPUT_FORMAT(elf32-i386)
OUTPUT_ARCH(i386)
ENTRY(stage2_start)

SECTIONS
{
    . = 0x7E00;

    .text : {
        KEEP(*(.text.entry))           /* must be first: BIOS jumps to 0x7E00 */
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
        __bss_end = .;
    }

    _end = .;

    /DISCARD/ : { *(.eh_frame) *(.comment) *(.note.*) *(.note.gnu.property) }

    /* Hard limit: 30 sectors * 512 = 15360 bytes.  We reserve 32 bytes for
     * safety so install-espboot.sh can pad to a sector boundary. */
    ASSERT((_end - 0x7E00) <= (15360 - 32),
           "EspBoot stage 2 exceeds 30-sector budget; trim stage2_main.c")
}
