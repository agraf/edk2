/** @file
 * BIOS Chainloader entry point.
 *
 * GRUB loads this image per Multiboot2 spec in 32-bit protected mode:
 *   - eax = Multiboot2 magic (0x36d76289)
 *   - ebx = Physical address of the Multiboot2 information structure
 *   - CS/DS/ES/SS/FS/GS flat 32-bit, A20 enabled, paging OFF, IF clear
 *
 * This file builds a tiny boot stub that:
 *   1. Advertises a Multiboot2 header so GRUB accepts it.
 *   2. Sets up a temporary 64-bit identity-mapping page table.
 *   3. Enables PAE, long mode (EFER.LME) and paging (CR0.PG).
 *   4. Jumps to BiosChainloadEntry() in long mode with eax/ebx as args.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

    .set MULTIBOOT2_MAGIC,      0xe85250d6
    .set MULTIBOOT2_ARCH_I386,  0
    .set MULTIBOOT2_LOAD_MAGIC, 0x36d76289

    .section .multiboot, "a"
    .align 8
mb2_header:
    .long MULTIBOOT2_MAGIC
    .long MULTIBOOT2_ARCH_I386
    .long mb2_header_end - mb2_header
    .long -(MULTIBOOT2_MAGIC + MULTIBOOT2_ARCH_I386 + (mb2_header_end - mb2_header))

    /* Information request tag: ask GRUB for the basic info we need */
    .align 8
info_req_tag:
    .short 1                /* MULTIBOOT_HEADER_TAG_INFORMATION_REQUEST */
    .short 0                /* flags */
    .long  info_req_tag_end - info_req_tag
    .long  6                /* MULTIBOOT_TAG_TYPE_MMAP     */
    .long  14               /* MULTIBOOT_TAG_TYPE_ACPI_OLD */
    .long  15               /* MULTIBOOT_TAG_TYPE_ACPI_NEW */
    .long  3                /* MULTIBOOT_TAG_TYPE_MODULE   */
info_req_tag_end:

    /* End tag */
    .align 8
end_tag:
    .short 0
    .short 0
    .long  8
mb2_header_end:

    /* ----------------------------------------------------------------- */
    /* 32-bit entry point                                                */
    /* ----------------------------------------------------------------- */
    .section .text, "ax"
    .code32
    .globl _start
_start:
    /* Preserve multiboot info */
    movl %eax, mb_magic
    movl %ebx, mb_info

    /* Set up stack */
    movl $stack_top, %esp
    xorl %ebp, %ebp

    /* Build a minimal 4-level page table that identity-maps 0..4 GiB
     * using 2 MiB pages.
     *
     *   PML4  -> 1 entry pointing to PDPT
     *   PDPT  -> 4 entries, one per 1 GiB, each pointing to its PD
     *   PD[0..3] -> 512 entries each, 2 MiB PS=1 pages covering 1 GiB
     *
     *  Flags: P | RW (0x3), plus PS (0x80) on the 2 MiB leaves.
     */

    /* Zero the page table region */
    cld
    movl $pml4, %edi
    xorl %eax, %eax
    movl $((5 * 4096) / 4), %ecx   /* pml4 + pdpt + 4 PDs = 5 pages */
    rep stosl

    /* PML4[0] -> pdpt | RW | P */
    movl $pdpt, %eax
    orl  $0x3, %eax
    movl %eax, pml4

    /* PDPT[i] -> pdN | RW | P  for i in 0..3 */
    movl $pd0, %eax
    orl  $0x3, %eax
    movl %eax, pdpt + 0x00

    movl $pd1, %eax
    orl  $0x3, %eax
    movl %eax, pdpt + 0x08

    movl $pd2, %eax
    orl  $0x3, %eax
    movl %eax, pdpt + 0x10

    movl $pd3, %eax
    orl  $0x3, %eax
    movl %eax, pdpt + 0x18

    /* Fill each PD with 512 x 2MiB identity mappings.
     * Entry k at offset 8*k: (pd_base*1GiB + k*2MiB) | 0x83
     */
    xorl %edx, %edx                 /* high 32 bits = 0 for the first 1 GiB */
    movl $pd0, %edi
    movl $0x00000083, %eax          /* PS|RW|P, phys = 0 */
    movl $512, %ecx
1:
    movl %eax, (%edi)               /* low  dword */
    movl %edx, 4(%edi)              /* high dword (stays 0 for < 4 GiB) */
    addl $0x00200000, %eax          /* +2 MiB */
    addl $8, %edi
    loop 1b
    /* pd1: start at 1 GiB */
    movl $pd1, %edi
    movl $0x40000083, %eax
    movl $512, %ecx
2:
    movl %eax, (%edi)
    movl %edx, 4(%edi)
    addl $0x00200000, %eax
    addl $8, %edi
    loop 2b
    /* pd2: start at 2 GiB */
    movl $pd2, %edi
    movl $0x80000083, %eax
    movl $512, %ecx
3:
    movl %eax, (%edi)
    movl %edx, 4(%edi)
    addl $0x00200000, %eax
    addl $8, %edi
    loop 3b
    /* pd3: start at 3 GiB */
    movl $pd3, %edi
    movl $0xC0000083, %eax
    movl $512, %ecx
4:
    movl %eax, (%edi)
    movl %edx, 4(%edi)
    addl $0x00200000, %eax
    addl $8, %edi
    loop 4b

    /* Load PML4 into CR3 */
    movl $pml4, %eax
    movl %eax, %cr3

    /* Enable PAE (CR4.PAE) and FPU/SSE state (OSFXSR|OSXMMEXCPT) */
    movl %cr4, %eax
    orl  $(0x20 | 0x200 | 0x400), %eax     /* PAE | OSFXSR | OSXMMEXCPT */
    movl %eax, %cr4

    /* Set EFER.LME (MSR 0xC0000080 bit 8) */
    movl $0xC0000080, %ecx
    rdmsr
    orl  $0x100, %eax
    wrmsr

    /* Enable paging (and keep PE).
     * CR0.PG = bit 31, CR0.PE = bit 0, CR0.MP = bit 1 (monitor FPU),
     * and clear CR0.EM = bit 2 (emulate FPU) so SSE is allowed.
     */
    movl %cr0, %eax
    orl  $0x80000003, %eax          /* PG | MP | PE */
    andl $~0x00000004, %eax         /* clear EM */
    movl %eax, %cr0

    /* Load a GDT with a 64-bit code segment and jump to 64-bit code */
    lgdt gdt_desc

    ljmp $0x08, $long_mode_entry

    .code64
long_mode_entry:
    /* Reload data segments with the 64-bit data selector */
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs

    /* 16-byte align stack */
    andq $-16, %rsp

    /* Call C entry:
     *   BiosChainloadEntry(uint32_t magic, uint32_t mb_info)
     * MS ABI first args: rcx, rdx. Sysv: rdi, rsi. We build this
     * object with -mabi=sysv (default), so match Sysv.
     */
    movl mb_magic(%rip), %edi
    movl mb_info(%rip),  %esi
    call BiosChainloadEntry

    /* If C code ever returns, halt. */
.Lhalt:
    cli
    hlt
    jmp  .Lhalt

    /* ----------------------------------------------------------------- */
    /* Data                                                              */
    /* ----------------------------------------------------------------- */
    .section .data, "aw"
    .align 8
mb_magic:  .long 0
mb_info:   .long 0

    /* GDT with a 64-bit code & data segment (plus null) */
    .align 8
gdt_start:
    .quad 0x0000000000000000    /* 0x00: null */
    .quad 0x00AF9A000000FFFF    /* 0x08: 64-bit code (L=1) */
    .quad 0x00AF92000000FFFF    /* 0x10: 64-bit data */
gdt_end:

    .align 8
gdt_desc:
    .short gdt_end - gdt_start - 1
    .long  gdt_start

    /* BSS section - page tables and stack are here (not in .data). */
    .section .bss, "aw", @nobits

    /* Page tables.  Each 4 KiB.  The order matches assumptions above. */
    .align 4096
    .globl pml4
pml4:  .skip 4096
    .globl pdpt
pdpt:  .skip 4096
    .globl pd0
pd0:   .skip 4096
    .globl pd1
pd1:   .skip 4096
    .globl pd2
pd2:   .skip 4096
    .globl pd3
pd3:   .skip 4096

    /* Stack (grows down).  Placed AFTER the page tables so the initial
     * 32-bit stack doesn't collide with them. */
    .align 16
    .globl stack_bottom
stack_bottom:
    .skip 0x8000   /* 32 KiB */
    .globl stack_top
stack_top:
