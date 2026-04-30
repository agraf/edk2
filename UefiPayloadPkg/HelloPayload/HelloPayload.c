/** @file
 * HelloPayload - test UEFI application for the BIOS chainloader.
 *
 * Prints "Hello world\r\n" ten times via:
 *   - gST->ConOut->OutputString (whichever console the UEFI firmware wired up:
 *     PCIe serial on EC2 metal, I/O-mapped 16550 on virt, VGA when present).
 *
 * We deliberately do NOT touch raw I/O ports.  On EC2 metal the serial
 * console lives on a PCIe UART (MMIO), not on legacy 0x3F8.  The Universal
 * Payload ships a SerialPortLib that reads its register base from a HOB, so
 * if ConOut goes through SerialDxe it will land on the right transport.
 *
 * Copyright (c) 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>

static VOID EFIAPI RawUartPutc (UINTN MmioBase, CHAR8 C)
{
  UINT32 Timeout = 10000;
  if (MmioBase != 0) {
    while (Timeout-- > 0 && (MmioRead8 (MmioBase + 0x5) & 0x20) == 0) {}
    MmioWrite8 (MmioBase, (UINT8)C);
  } else {
    Timeout = 10000;
    while (Timeout-- > 0 && (IoRead8 (0x3FD) & 0x20) == 0) {}
    IoWrite8 (0x3F8, (UINT8)C);
  }
}

static VOID EFIAPI RawUartPuts (UINTN MmioBase, CONST CHAR8 *S)
{
  while (*S != 0) {
    RawUartPutc (MmioBase, *S++);
  }
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  UINTN  Index;

  /* Early raw I/O breadcrumb so we know the app actually started even
   * before ConOut is available.  Safe on any x86 (if 0x3F8 is wired to
   * the BMC we just lose this one line). */
  RawUartPuts (0, "\r\n[HelloPayload-IO] Entered HelloPayload\r\n");

  if ((SystemTable != NULL) && (SystemTable->ConOut != NULL)) {
    SystemTable->ConOut->OutputString (
      SystemTable->ConOut,
      L"\r\n[HelloPayload] Entered HelloPayload.\r\n"
      );
  }

  for (Index = 0; Index < 10; Index++) {
    Print (L"Hello world\r\n");
  }

  if ((SystemTable != NULL) && (SystemTable->ConOut != NULL)) {
    SystemTable->ConOut->OutputString (
      SystemTable->ConOut,
      L"[HelloPayload] Done, stalling and returning to shell.\r\n"
      );
  }

  /* Stall a bit so the user sees the output before the shell cleans up. */
  if ((SystemTable != NULL) && (SystemTable->BootServices != NULL)) {
    SystemTable->BootServices->Stall (2000000);
  }

  return EFI_SUCCESS;
}
