/** @file
 * JumpToPayload for the BIOS chainloader - 64-bit long mode.
 *
 * C declaration (SysV ABI):
 *   void JumpToPayload(uint64_t NewStack,
 *                      uint64_t HobList,
 *                      uint64_t Entry);
 *
 *   rdi = NewStack, rsi = HobList, rdx = Entry.
 *
 * Payload expects MS ABI (EFIAPI on x64):
 *   rcx = HobList, rsp pre-aligned with 32-byte shadow space.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

    .code64
    .section .text
    .globl JumpToPayload
    .type   JumpToPayload, @function
JumpToPayload:
    /* Switch stack and align */
    movq %rdi, %rsp
    andq $-16, %rsp
    /* Reserve 32-byte shadow space.  call will also push a return
     * address for a total of 40 bytes on stack; this matches the
     * UEFI MS-ABI convention exactly as it appears on function entry. */
    subq $0x20, %rsp
    /* Set MS-ABI first argument */
    movq %rsi, %rcx
    /* Zero other scratch regs for hygiene */
    xorq %rax, %rax
    xorq %rbx, %rbx
    xorq %rbp, %rbp
    xorq %r8,  %r8
    xorq %r9,  %r9
    /* call pushes a return address - payload's ret will land in the
     * dead loop below. */
    callq *%rdx
.Ldeadloop:
    cli
    hlt
    jmp .Ldeadloop
