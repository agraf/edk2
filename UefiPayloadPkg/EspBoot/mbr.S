/** @file
 * EspBoot MBR (LBA 0 boot block).
 *
 * BIOS (SeaBIOS) loads us at 0x0000:0x7C00 in 16-bit real mode with:
 *   - DL = boot drive number (typically 0x80 for first HDD)
 *   - CS:IP = 0x0000:0x7C00
 *   - DS/ES/SS undefined
 *
 * Our job:
 *   1. Set up a flat data segment + stack just below 0x7C00.
 *   2. INT 13h extension check (verify LBA reads supported).
 *   3. Read 30 sectors (LBA 34..63) into 0x0000:0x7E00.
 *   4. Jump to 0x7E00 with DL preserved (stage 2 needs the boot drive).
 *
 * The MBR sits in sector 0 (offsets 0..0x1BD).  The classic protective-MBR
 * partition table goes at 0x1BE..0x1FD (64 bytes), and 0x1FE..0x1FF is the
 * 0x55 0xAA boot signature.  install-espboot.sh writes the boot code to
 * sector 0 in a way that PRESERVES the existing partition table at 0x1BE,
 * so we never need to know what's in it.
 *
 * Stage 2 location is fixed at LBA 34 because GPT partition entries occupy
 * LBA 2..33 (32 sectors of 128 entries x 128 bytes).  LBA 34 is the first
 * sector after the GPT entries.  The first partition (ESP) starts at LBA 64
 * on ESXi disks (LBA 2048 on standard distro images), so LBA 34..63 is a
 * safe 30-sector / 15 KiB scratch area on every GPT-partitioned disk that
 * follows the standard alignment.  See README for layout diagram.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

    .code16
    .section .text
    .globl _start
_start:
    /* Disable interrupts and clear direction flag while we set up. */
    cli
    cld

    /* Canonicalise CS:IP from 0x07C0:0x0000 to 0x0000:0x7C00 if BIOS
     * loaded us at a non-canonical address.  Standard MBRs do this. */
    ljmp $0x0000, $1f
1:
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    /* Stack grows down from 0x7C00. */
    movw $0x7C00, %sp

    /* Save boot drive (BIOS passes it in DL). */
    movb %dl, drive

    sti

    /* INT 13h extensions check.  AH=0x41, BX=0x55AA, DL=drive.
     * On success: BX=0xAA55, CX bit 0 set if EDD packet I/O supported. */
    movb $0x41, %ah
    movw $0x55AA, %bx
    movb drive, %dl
    int  $0x13
    jc   no_ext
    cmpw $0xAA55, %bx
    jne  no_ext
    testb $0x01, %cl
    jz   no_ext

    /* Build a Disk Address Packet on the stack/in our data area and
     * issue an extended-read.
     *
     *   DAP layout (16 bytes):
     *     byte  0: size (0x10)
     *     byte  1: reserved (0)
     *     word  2: number of sectors to transfer (max 127)
     *     dword 4: destination buffer (segment:offset, little-endian)
     *     qword 8: starting LBA
     */
    movw $30,        sectors          /* LBA 34..63 inclusive = 30 sectors */
    movw $0x7E00,    buf_off
    movw $0,         buf_seg
    movl $34,        lba_lo
    movl $0,         lba_hi

    movb $0x42, %ah
    movb drive, %dl
    movw $dap, %si
    int  $0x13
    jc   read_err

    /* Hand off to stage 2.  DL still has the boot drive number; stage 2
     * uses it for any further BIOS reads. */
    movb drive, %dl
    ljmp $0x0000, $0x7E00


no_ext:
    movw $msg_no_ext, %si
    jmp  print_and_halt

read_err:
    movw $msg_read_err, %si
    /* fall through */

print_and_halt:
1:
    lodsb
    testb %al, %al
    jz    halt
    movb  $0x0E, %ah
    movw  $0x0007, %bx
    int   $0x10
    jmp   1b
halt:
    cli
1:  hlt
    jmp 1b


    /* ------------------------------------------------------------- */
    /* Strings & data                                                 */
    /* ------------------------------------------------------------- */
msg_no_ext:
    .asciz "EspBoot: no INT13h ext\r\n"
msg_read_err:
    .asciz "EspBoot: read err\r\n"

    .align 4
dap:
dap_size:        .byte 0x10
dap_reserved:    .byte 0
sectors:         .word 0
buf_off:         .word 0
buf_seg:         .word 0
lba_lo:          .long 0
lba_hi:          .long 0

drive:           .byte 0x80

    /* The protective-MBR partition table at 0x1BE..0x1FD and the boot
     * signature at 0x1FE..0x1FF are NOT laid down by this assembly.  The
     * installer (install-espboot.sh) writes ONLY the first 446 bytes of
     * mbr.bin to disk, leaving the on-disk partition table untouched.
     * The linker script verifies via ASSERT() that .text+data <= 446. */
