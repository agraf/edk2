/** @file
  Base Debug library instance for a RAM based boot log
  It provides functions to store debug messages in RAM and make them available as
  Bootlog Configuration Table.

  Copyright (c) 2006 - 2019, Intel Corporation. All rights reserved.<BR>
  Copyright (c) 2022, Amazon Development Center Germany GmbH.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include "BaseDebugBootlog.h"
#include <Library/ArmGenericTimerCounterLib.h>

UINT64
EFIAPI
BaseDebugLibBootlogTicksPerSecond (
  VOID
  )
{
  return ArmGenericTimerGetTimerFreq();
}

UINT64
EFIAPI
BaseDebugLibBootlogTicks (
  VOID
  )
{
  return ArmGenericTimerGetSystemCount();
}

