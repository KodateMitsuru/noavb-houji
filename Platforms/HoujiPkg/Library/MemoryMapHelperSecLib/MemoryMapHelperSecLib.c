/** @file
  Memory map lookup helper implementation for Xiaomi 14 (houji).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include <Library/BaseLib.h>
#include <Library/MemoryMapHelperLib.h>

EFI_STATUS
EFIAPI
LocateMemoryMapAreaByName (
  IN  CONST CHAR8                      *RegionName,
  OUT ARM_MEMORY_REGION_DESCRIPTOR_EX  *OutDescriptor
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR_EX *Entry;

  if (RegionName == NULL || OutDescriptor == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  for (Entry = GetPlatformMemoryMap (); Entry->Length != 0; Entry++) {
    if (AsciiStriCmp (RegionName, Entry->Name) == 0) {
      *OutDescriptor = *Entry;
      return EFI_SUCCESS;
    }
  }

  return EFI_NOT_FOUND;
}
