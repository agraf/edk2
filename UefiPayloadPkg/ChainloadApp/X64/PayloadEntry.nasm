;; @file
;  X64 payload entry - sets up stack and jumps to payload
;
;  Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
;  SPDX-License-Identifier: BSD-2-Clause-Patent
;;

    SECTION .text

;------------------------------------------------------------------------------
; VOID
; EFIAPI
; JumpToPayload (
;   IN UINTN  NewStack,    // rcx
;   IN UINTN  HobList,     // rdx
;   IN UINTN  EntryPoint   // r8
;   );
;------------------------------------------------------------------------------
global ASM_PFX(JumpToPayload)
ASM_PFX(JumpToPayload):
    mov     rsp, rcx        ; Set new stack
    and     rsp, ~0xF       ; Align to 16 bytes
    sub     rsp, 0x20       ; Shadow space
    mov     rcx, rdx        ; HobList as first arg
    call    r8              ; Call payload entry
    ; Never returns
.loop:
    hlt
    jmp     .loop
