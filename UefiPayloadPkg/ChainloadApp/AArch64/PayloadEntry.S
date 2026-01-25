/** @file
  AArch64 payload entry - sets up stack and jumps to payload

  Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <AsmMacroLib.h>

// VOID
// EFIAPI
// JumpToPayload (
//   IN UINTN  NewStack,    // x0
//   IN UINTN  HobList,     // x1
//   IN UINTN  EntryPoint   // x2
//   );
ASM_FUNC(JumpToPayload)
    // x0 = NewStack, x1 = HobList, x2 = EntryPoint
    
    // Save arguments to callee-saved registers
    mov     x19, x0         // NewStack
    mov     x20, x1         // HobList
    mov     x21, x2         // EntryPoint
    
    // Disable interrupts
    msr     daifset, #0xf
    isb
    
    // Clean entire data cache to PoC
    mrs     x0, clidr_el1
    and     w3, w0, #0x07000000     // Get LoC
    lsr     w3, w3, #23
    cbz     w3, 5f                  // No cache to clean
    mov     w10, #0                 // Start at level 0
    mov     w8, #1
1:  add     w2, w10, w10, lsr #1    // Work out 3x cache level
    lsr     w1, w0, w2              // Get cache type
    and     w1, w1, #7
    cmp     w1, #2
    b.lt    4f                      // No cache or only icache
    msr     csselr_el1, x10         // Select cache level
    isb
    mrs     x1, ccsidr_el1          // Read CCSIDR
    and     w2, w1, #7              // Get line size
    add     w2, w2, #4              // Add 4 for log2(16)
    ubfx    w4, w1, #3, #10         // Get max way
    clz     w5, w4                  // Bit position of way
    lsl     w9, w4, w5              // Max way << way shift
    lsl     w12, w8, w5             // Way decrement
2:  ubfx    w7, w1, #13, #15        // Get max set
    lsl     w7, w7, w2              // Max set << set shift
    lsl     w13, w8, w2             // Set decrement
3:  orr     w11, w10, w9            // Level + way
    orr     w11, w11, w7            // + set
    dc      cisw, x11               // Clean & invalidate
    subs    w7, w7, w13             // Decrement set
    b.ge    3b
    subs    x9, x9, x12             // Decrement way
    b.ge    2b
4:  add     w10, w10, #2            // Next level
    cmp     w3, w10
    dsb     sy
    b.gt    1b
5:  
    // Invalidate instruction cache
    ic      iallu
    dsb     sy
    isb
    
    // Invalidate TLB
    tlbi    vmalle1
    dsb     sy
    isb
    
    // Read current SCTLR_EL1
    mrs     x0, sctlr_el1
    
    // Clear M (MMU), C (data cache), I (instruction cache) bits
    mov     x1, #((1 << 0) | (1 << 2) | (1 << 12))
    bic     x0, x0, x1
    
    // Write back and synchronize
    msr     sctlr_el1, x0
    isb
    
    // Additional TLB invalidation after MMU disable
    tlbi    vmalle1
    dsb     sy
    isb
    
    // Set up stack
    bic     x19, x19, #0xF  // Align stack to 16 bytes
    mov     sp, x19         // Set new stack
    
    // Prepare arguments and jump
    mov     x0, x20         // HobList as first arg to payload
    br      x21             // Branch to payload entry (no link)
    
    // Never returns
0:  wfi
    b       0b
