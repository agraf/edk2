/** @file
 * EspBoot stage 2 entry point and BIOS trampolines.
 *
 * This file lives at the head of the stage 2 image (which the MBR copies
 * from disk LBA 34..63 to address 0x7E00).  It does:
 *
 *   1. Establish a 16-bit real-mode environment, save the boot drive,
 *      and stash a copy of the original real-mode IDT/GDT for later.
 *   2. Set up our own GDT with flat 32-bit code/data + 16-bit code/data
 *      selectors.
 *   3. Switch to 32-bit protected mode and call stage2_main().
 *
 * It also exposes two trampolines that stage2_main.c calls in 32-bit PM:
 *
 *   bios_int13_read_lba(drive, lba, count, buffer)
 *       INT 13h AH=0x42 LBA read.  Bounces to 16-bit real mode, runs the
 *       BIOS call into a low-memory bounce buffer at 0x1000, copies to
 *       the 32-bit destination buffer, returns to PM.
 *
 *   bios_int15_e820(continuation, entry_out)
 *       INT 15h EAX=0xE820 memory-map walker.  Same bounce pattern; the
 *       caller iterates by passing the returned EBX back in.
 *
 * The PM<->RM transitions follow the standard pattern: load 16-bit code
 * selector, far-jump to a 16-bit stub, clear PE in CR0, far-jump to RM
 * (with a real-mode CS segment), do the BIOS call, set PE again, far-jump
 * back to 32-bit code.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

    /* ------------------------------------------------------------- */
    /* GDT (must be reachable from both 16-bit and 32-bit modes)      */
    /* ------------------------------------------------------------- */

    .set CODE32_SEL, 0x08
    .set DATA32_SEL, 0x10
    .set CODE16_SEL, 0x18
    .set DATA16_SEL, 0x20

    .code16
    .section .text.entry, "ax"
    .globl   stage2_start
stage2_start:
    cli
    cld

    /* DL holds the boot drive (set by the MBR right before it ljmp'd to
     * us).  Save it -- the C side needs it for every BIOS read. */
    xorw  %ax, %ax
    movw  %ax, %ds
    movw  %ax, %es
    movw  %ax, %ss
    movw  $0x7C00, %sp
    movb  %dl, boot_drive

    /* Load our GDT.  GDTR is 6 bytes: 2-byte limit, 4-byte base. */
    lgdt  gdt_descriptor

    /* Enable A20 line via fast A20 (port 0x92).  Most modern BIOSes
     * already have it on; this is belt-and-braces. */
    inb   $0x92, %al
    orb   $0x02, %al
    outb  %al, $0x92

    /* Switch to protected mode. */
    movl  %cr0, %eax
    orl   $0x1, %eax
    movl  %eax, %cr0

    ljmp  $CODE32_SEL, $pm32_entry


    /* ------------------------------------------------------------- */
    /* 32-bit protected-mode landing pad                              */
    /* ------------------------------------------------------------- */
    .code32
pm32_entry:
    movw  $DATA32_SEL, %ax
    movw  %ax, %ds
    movw  %ax, %es
    movw  %ax, %fs
    movw  %ax, %gs
    movw  %ax, %ss

    /* 32-bit stack at 0x90000 -- well above the stage 2 image and below
     * the EBDA / IVT.  We have ~64 KiB to play with here. */
    movl  $0x90000, %esp
    xorl  %ebp, %ebp

    /* Jump to C.  stage2_main() is __attribute__((noreturn)) -- it
     * eventually long-jumps into ChainloadBios.elf. */
    call  stage2_main

    /* If C ever returns, halt loudly. */
1:  hlt
    jmp 1b


    /* ------------------------------------------------------------- */
    /* BIOS trampoline: INT 13h AH=0x42 (extended LBA read)           */
    /*                                                                 */
    /* extern int bios_int13_read_lba(uint8_t drive,                   */
    /*                                uint64_t lba,                    */
    /*                                uint16_t count,                  */
    /*                                void *dst);                      */
    /*                                                                 */
    /* Returns 0 on success, BIOS error code (AH) on failure.          */
    /*                                                                 */
    /* Reads `count` sectors starting at `lba` from `drive` to `dst`.  */
    /* `count` must be <= 127.                                          */
    /* `dst` must be reachable as a 32-bit linear address; we copy from */
    /* a low-memory bounce buffer at 0x1000.                            */
    /* ------------------------------------------------------------- */

    .globl bios_int13_read_lba
bios_int13_read_lba:
    pushl %ebp
    movl  %esp, %ebp
    pushl %ebx
    pushl %esi
    pushl %edi

    /* Stack:
     *   [ebp + 8 ]  drive (uint8_t)
     *   [ebp + 12]  lba   (uint64_t, two dwords)
     *   [ebp + 20]  count (uint16_t)
     *   [ebp + 24]  dst   (void *)
     */

    /* Cap count at 32 sectors (size of our bounce buffer 0x1000..0x5000
     * = 16 KiB).  The C side loops if it needs more. */
    movl  20(%ebp), %eax
    cmpl  $32, %eax
    jbe   1f
    movl  $32, %eax
1:

    /* Build the DAP at 0x600 (in low memory, 16-bit-addressable). */
    movl  $0x600, %edi
    movl  $0x00100010, (%edi)        /* size=0x10, reserved=0, count=lo */
    movw  %ax, 2(%edi)               /* count */
    movl  $0x00001000, 4(%edi)       /* buffer = 0000:1000 */
    movl  12(%ebp), %eax
    movl  %eax, 8(%edi)              /* lba_lo */
    movl  16(%ebp), %eax
    movl  %eax, 12(%edi)             /* lba_hi */

    /* Stash inputs we still need after the BIOS call. */
    movl  20(%ebp), %eax             /* requested count (full) */
    movl  %eax, last_req_count
    movl  24(%ebp), %eax             /* dst */
    movl  %eax, last_dst

    /* Stash 32-bit caller stack -- the RM trampoline switches to a low
     * 16-bit-safe stack and restores from saved_esp on return. */
    movl  %esp, saved_esp

    /* Far jump to 16-bit code segment to drop into RM cleanly. */
    ljmp  $CODE16_SEL, $rm_int13


    .code16
rm_int13:
    /* Load 16-bit data selectors AND switch to a 16-bit-safe stack
     * before we ever reference [SS:ESP] again.  The RM SP we choose
     * is 0x7C00 -- safely below stage 2 (0x7E00) and above the bounce
     * buffer (0x5000).  CR0.PE is still 1 here. */
    movw  $DATA16_SEL, %ax
    movw  %ax, %ds
    movw  %ax, %es
    movw  %ax, %ss
    movw  $0x7C00, %sp

    /* Disable PE: clear bit 0 of CR0. */
    movl  %cr0, %eax
    andl  $0xFFFFFFFE, %eax
    movl  %eax, %cr0

    /* Far jump to flush CS into 16-bit RM mode (CS = 0). */
    ljmp  $0x0000, $rm_int13_real


rm_int13_real:
    /* Now in 16-bit real mode.  Reset segment registers to 0.  SP is
     * already 0x7C00 from the PM-side setup. */
    xorw  %ax, %ax
    movw  %ax, %ds
    movw  %ax, %es
    movw  %ax, %ss
    sti

    /* Issue INT 13h AH=0x42. */
    movb  $0x42, %ah
    movb  boot_drive, %dl
    movw  $0x0600, %si               /* DS:SI -> DAP at 0x600 */
    int   $0x13
    /* CF=0 on success.  Stash AH into a memory location for the C side
     * to inspect, regardless of CF. */
    pushf
    movb  %ah, last_ah
    popf
    /* Save CF bit explicitly. */
    sbbw  %ax, %ax
    movw  %ax, last_cf

    cli

    /* Re-enable PE and bounce back to 32-bit PM. */
    lgdt  gdt_descriptor
    movl  %cr0, %eax
    orl   $0x1, %eax
    movl  %eax, %cr0

    ljmp  $CODE32_SEL, $pm_int13_return


    .code32
pm_int13_return:
    movw  $DATA32_SEL, %ax
    movw  %ax, %ds
    movw  %ax, %es
    movw  %ax, %fs
    movw  %ax, %gs
    movw  %ax, %ss

    /* Restore the C-side 32-bit stack. */
    movl   saved_esp, %esp

    /* If CF was set in real mode, return non-zero AH. */
    movzwl last_cf, %eax
    testl  %eax, %eax
    jz     1f
    movzbl last_ah, %eax
    testl  %eax, %eax
    jnz    9f
    movl   $0xFF, %eax               /* CF set but AH=0 -- still error */
9:
    popl   %edi
    popl   %esi
    popl   %ebx
    popl   %ebp
    ret

1:
    /* Success: copy bounce buffer (0x1000) to caller's dst.  The amount
     * read is min(req, 32) sectors.  C side handles the rest by looping. */
    movl   last_req_count, %ecx
    cmpl   $32, %ecx
    jbe    2f
    movl   $32, %ecx
2:
    shll   $9, %ecx                  /* sectors -> bytes (* 512) */
    shrl   $2, %ecx                  /* bytes -> dwords */
    movl   $0x1000, %esi
    movl   last_dst, %edi
    rep movsl

    xorl   %eax, %eax                /* return 0 = success */
    popl   %edi
    popl   %esi
    popl   %ebx
    popl   %ebp
    ret


    /* ------------------------------------------------------------- */
    /* BIOS trampoline: INT 15h EAX=0xE820 (memory map)               */
    /*                                                                 */
    /* extern int bios_int15_e820(uint32_t *contp,                     */
    /*                            void *entry_out);                    */
    /*                                                                 */
    /* `*contp` is the continuation value (0 to start).  On return it  */
    /* holds the value to pass to the next call (0 = end of list).    */
    /* `entry_out` points to a 24-byte buffer we fill with the entry  */
    /* (ACPI 3.0 extended attributes included).                       */
    /*                                                                 */
    /* Returns 0 on success, non-zero on error.                        */
    /* ------------------------------------------------------------- */

    .globl bios_int15_e820
bios_int15_e820:
    pushl %ebp
    movl  %esp, %ebp
    pushl %ebx
    pushl %esi
    pushl %edi

    /* Stash inputs. */
    movl  8(%ebp), %eax              /* contp */
    movl  %eax, last_contp
    movl  (%eax), %eax               /* *contp */
    movl  %eax, e820_continuation
    movl  12(%ebp), %eax             /* entry_out */
    movl  %eax, last_dst

    /* Save 32-bit caller stack (see comment in bios_int13_read_lba). */
    movl  %esp, saved_esp

    ljmp  $CODE16_SEL, $rm_e820

    .code16
rm_e820:
    movw  $DATA16_SEL, %ax
    movw  %ax, %ds
    movw  %ax, %es
    movw  %ax, %ss
    movw  $0x7C00, %sp

    movl  %cr0, %eax
    andl  $0xFFFFFFFE, %eax
    movl  %eax, %cr0

    ljmp  $0x0000, $rm_e820_real

rm_e820_real:
    xorw  %ax, %ax
    movw  %ax, %ds
    movw  %ax, %es
    movw  %ax, %ss
    sti

    /* INT 15h EAX=0xE820, EBX=continuation, ECX=24, EDX='SMAP',
     * ES:DI=buffer (we use a low bounce at 0x600 so the BIOS can write
     * to it in any RM segment). */
    movl  e820_continuation, %ebx
    movl  $24,        %ecx
    movl  $0x534D4150, %edx          /* 'SMAP' */
    movl  $0xE820,    %eax
    movw  $0x0600,    %di            /* ES:DI = 0000:0600 */
    int   $0x15

    pushf
    movb  %ah, last_ah
    popf
    sbbw  %ax, %ax
    movw  %ax, last_cf

    /* Stash continuation for caller. */
    movl  %ebx, e820_continuation

    cli
    lgdt  gdt_descriptor
    movl  %cr0, %eax
    orl   $0x1, %eax
    movl  %eax, %cr0

    ljmp  $CODE32_SEL, $pm_e820_return

    .code32
pm_e820_return:
    movw  $DATA32_SEL, %ax
    movw  %ax, %ds
    movw  %ax, %es
    movw  %ax, %fs
    movw  %ax, %gs
    movw  %ax, %ss

    /* Restore 32-bit stack. */
    movl   saved_esp, %esp

    movzwl last_cf, %eax
    testl  %eax, %eax
    jnz    9f
    /* Copy 24 bytes from bounce 0x600 to entry_out. */
    movl   $0x600, %esi
    movl   last_dst, %edi
    movl   $6, %ecx                  /* 24 bytes / 4 = 6 dwords */
    rep movsl

    /* Update *contp. */
    movl   last_contp, %edi
    movl   e820_continuation, %eax
    movl   %eax, (%edi)

    xorl   %eax, %eax
    popl   %edi
    popl   %esi
    popl   %ebx
    popl   %ebp
    ret
9:
    movzbl last_ah, %eax
    testl  %eax, %eax
    jnz    99f
    movl   $0xFF, %eax
99:
    popl   %edi
    popl   %esi
    popl   %ebx
    popl   %ebp
    ret


    /* ------------------------------------------------------------- */
    /* Final hand-off to the chainloader.                             */
    /*                                                                 */
    /* extern void __attribute__((noreturn))                           */
    /* mb2_handoff(uint32_t entry_eip,                                 */
    /*             uint32_t mb2_info_phys);                            */
    /*                                                                 */
    /* Sets EAX = MULTIBOOT2_LOAD_MAGIC, EBX = mb2_info_phys, jumps    */
    /* to entry_eip in 32-bit PM (which is exactly what GRUB does).    */
    /* ------------------------------------------------------------- */

    .globl mb2_handoff
mb2_handoff:
    movl  4(%esp), %edx              /* entry */
    movl  8(%esp), %ebx              /* mb2 info */
    movl  $0x36D76289, %eax          /* MULTIBOOT2_LOAD_MAGIC */
    /* Clear interrupts -- ChainloadBios assumes they are off, just like
     * after a normal multiboot2 handover from GRUB. */
    cli
    jmp   *%edx
    /* unreachable */


    /* ------------------------------------------------------------- */
    /* GDT and trampoline scratch data                                */
    /* ------------------------------------------------------------- */
    .section .data
    .align 8
gdt_start:
    /* 0x00: null */
    .quad 0
    /* 0x08: 32-bit code, base 0, limit 4 GiB */
    .word 0xFFFF, 0
    .byte 0, 0x9A, 0xCF, 0
    /* 0x10: 32-bit data, base 0, limit 4 GiB */
    .word 0xFFFF, 0
    .byte 0, 0x92, 0xCF, 0
    /* 0x18: 16-bit code, base 0, limit 64 KiB */
    .word 0xFFFF, 0
    .byte 0, 0x9A, 0x00, 0
    /* 0x20: 16-bit data, base 0, limit 64 KiB */
    .word 0xFFFF, 0
    .byte 0, 0x92, 0x00, 0
gdt_end:

    .globl gdt_descriptor
gdt_descriptor:
    .word gdt_end - gdt_start - 1
    .long gdt_start

    .globl boot_drive
boot_drive:        .byte 0
    .align 4
last_ah:           .byte 0
                   .byte 0, 0, 0
last_cf:           .word 0
                   .word 0
last_req_count:    .long 0
last_dst:          .long 0
last_contp:        .long 0
e820_continuation: .long 0
saved_esp:         .long 0
