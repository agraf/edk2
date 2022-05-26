/** @file
  Base Debug library instance for a RAM based boot log
  It provides functions to store debug messages in RAM and make them available as
  Bootlog Configuration Table.

  Copyright (c) 2006 - 2019, Intel Corporation. All rights reserved.<BR>
  Copyright (c) 2012, Red Hat, Inc.<BR>
  Copyright (c) 2022, Amazon Development Center Germany GmbH.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Base.h>
#include <Uefi.h>
#include <PiPei.h>
#include <Library/BaseLib.h>
#include <Library/HobLib.h>
#include <Library/PcdLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugPrintErrorLevelLib.h>
#include <Library/DebugBootlog.h>

//
// Starting size of the log buffer
//
#define BOOTLOG_MIN_SIZE 0x80000

//
// Maximum number of parallel boot logs
//
#define MAX_LOGS 16

UINT64
EFIAPI
BaseDebugLibBootlogTicksPerSecond (
  VOID
  );

UINT64
EFIAPI
BaseDebugLibBootlogTicks (
  VOID
  );
