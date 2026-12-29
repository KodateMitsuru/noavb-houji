/** @file
  Memory map lookup helper for Xiaomi 14 (houji).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#ifndef __MEMORY_MAP_HELPER_LIB_H__
#define __MEMORY_MAP_HELPER_LIB_H__

#include <Library/PlatformMemoryMapLib.h>

EFI_STATUS
EFIAPI
LocateMemoryMapAreaByName (
  IN  CONST CHAR8                      *RegionName,
  OUT ARM_MEMORY_REGION_DESCRIPTOR_EX  *OutDescriptor
  );

#endif /* __MEMORY_MAP_HELPER_LIB_H__ */
