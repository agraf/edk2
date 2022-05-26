/** @file
  Base Debug library instance for a RAM based boot log
  It provides functions to store debug messages in RAM and make them available as
  Bootlog Configuration Table.

  Copyright (c) 2006 - 2019, Intel Corporation. All rights reserved.<BR>
  Copyright (c) 2012, Red Hat, Inc.<BR>
  Copyright (c) 2022, Amazon Development Center Germany GmbH.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include "BaseDebugBootlog.h"
#include <Library/PeiServicesLib.h>

RETURN_STATUS
EFIAPI
DebugBootlogAppend (
  IN  CONST CHAR8  *String,
  IN        UINTN  Length,
  IN        UINTN  ErrorLevel
  )
{
  BOOTLOG_ENTRY_EDK2 *Entry;

  Entry = BuildGuidHob (&gBootlogConfigTableGuid, sizeof(*Entry) + Length + 1);
  if (Entry == NULL)
    return EFI_NOT_FOUND;

  Entry->ErrorLevel = ErrorLevel;
  Entry->Log.Ticks = BaseDebugLibBootlogTicks();
  CopyMem (&Entry->Log.String, String, Length);
  Entry->Log.String[Length] = '\0';

  return EFI_SUCCESS;
}
