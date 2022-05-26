/** @file
  Null Debug library instance for a RAM based boot log.
  It provides function stubs for boot log that do nothing.

  Copyright (c) 2006 - 2019, Intel Corporation. All rights reserved.<BR>
  Copyright (c) 2012, Red Hat, Inc.<BR>
  Copyright (c) 2022, Amazon Development Center Germany GmbH.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Base.h>

UINT32
EFIAPI
GetDebugBootlogErrorLevel (
  VOID
  )
{
  return 0;
}

RETURN_STATUS
EFIAPI
DebugBootlogAppend (
  IN  CONST CHAR8  *String,
  IN        UINTN  Length,
  IN        UINTN  ErrorLevel
  )
{
  return RETURN_SUCCESS;
}
