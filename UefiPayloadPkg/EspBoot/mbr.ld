/** @file
 * Linker script for the EspBoot MBR (sector 0 boot block).
 *
 * BIOS loads the MBR at 0x7C00 in 16-bit real mode.  We produce a flat
 * binary of exactly 446 bytes -- just the boot code -- so the installer
 * can write it to sector 0 without disturbing the existing partition
 * table at offset 0x1BE.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

OUTPUT_FORMAT(elf32-i386)
OUTPUT_ARCH(i386)
ENTRY(_start)

SECTIONS
{
    . = 0x7C00;

    .text : {
        *(.text)
        *(.text.*)
        *(.rodata)
        *(.rodata.*)
        *(.data)
        *(.data.*)
    }
    _end = .;

    /DISCARD/ : { *(.note.gnu.property) *(.eh_frame) *(.comment) *(.note.*) }

    /* The boot signature 0x55 0xAA must end up at byte offset 0x1FE in
     * the on-disk sector.  The boot code + data + partition table must
     * therefore not exceed 0x1BE - 0x7C00 = 446 bytes.  install-espboot.sh
     * writes only the first 446 bytes of the resulting flat binary so the
     * existing on-disk partition table is preserved untouched.  This
     * ASSERT catches the failure at link time. */
    ASSERT((_end - 0x7C00) <= 446,
           "EspBoot MBR exceeds 446 bytes; trim mbr.S")
}
