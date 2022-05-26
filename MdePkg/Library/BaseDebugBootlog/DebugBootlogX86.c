/** @file
  Base Debug library instance for a RAM based boot log
  It provides functions to store debug messages in RAM and make them available as
  Bootlog Configuration Table.

  Copyright (c) 2006 - 2019, Intel Corporation. All rights reserved.<BR>
  Copyright (c) 2022, Amazon Development Center Germany GmbH.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include "BaseDebugBootlog.h"

UINT64
EFIAPI
BaseDebugLibBootlogTicksPerSecond (
  VOID
  )
{
  UINT32 MaxLeaf = 0;
  UINT32 TscKhz = 0;

  /* Look up VMware's TSC leaf first */
  AsmCpuid (0x40000000, &MaxLeaf, NULL, NULL, NULL);
  if (MaxLeaf >= 0x40000010 && MaxLeaf < 0x50000000) {
    /* We're in a VM that supports the TSC leaf. */
    AsmCpuid (0x40000010, &TscKhz, NULL, NULL, NULL);

    return (UINT64)TscKhz * 1000;
  }

  /*
   * The natural fallback path here would be to leverage TimerLib's
   * GetPerformanceCounterProperties(), but TimerLib uses DebugLib
   * so we can not use it. Let's leave TSC frequency extraction to
   * post processing for now.
   */

  return 0;
}

UINT64
EFIAPI
BaseDebugLibBootlogTicks (
  VOID
  )
{
  return AsmReadTsc();
}

