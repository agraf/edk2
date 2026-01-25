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
    bic     x0, x0, #0xF    // Align stack to 16 bytes
    mov     sp, x0          // Set new stack
    mov     x0, x1          // HobList as first arg to payload
    blr     x2              // Call payload entry
    // Never returns
0:  wfi
    b       0b
