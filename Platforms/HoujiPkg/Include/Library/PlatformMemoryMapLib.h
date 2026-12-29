/** @file
  Platform memory map table types and region helpers for Xiaomi 14 (houji).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#ifndef __PLATFORM_MEMORY_MAP_LIB_H__
#define __PLATFORM_MEMORY_MAP_LIB_H__

#include <PiPei.h>
#include <Library/ArmLib.h>

#define MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT  128
#define MEMORY_REGION_NAME_MAX_LENGTH           32

#define SYS_MEM_CAP \
  (EFI_RESOURCE_ATTRIBUTE_PRESENT | \
   EFI_RESOURCE_ATTRIBUTE_INITIALIZED | \
   EFI_RESOURCE_ATTRIBUTE_TESTED | \
   EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE | \
   EFI_RESOURCE_ATTRIBUTE_WRITE_COMBINEABLE | \
   EFI_RESOURCE_ATTRIBUTE_WRITE_THROUGH_CACHEABLE | \
   EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE | \
   EFI_RESOURCE_ATTRIBUTE_EXECUTION_PROTECTABLE | \
   EFI_RESOURCE_ATTRIBUTE_READ_PROTECTABLE | \
   EFI_RESOURCE_ATTRIBUTE_WRITE_PROTECTABLE)

typedef enum {
  NoHob,
  AddMem,
  AddDev,
  HobOnlyNoCacheSetting,
  AllocOnly
} HOUJI_MEM_HOB_MODE;

typedef struct {
  CHAR8                        Name[MEMORY_REGION_NAME_MAX_LENGTH];
  EFI_PHYSICAL_ADDRESS         Address;
  UINT64                       Length;
  HOUJI_MEM_HOB_MODE           HobOption;
  EFI_RESOURCE_TYPE            ResourceType;
  EFI_RESOURCE_ATTRIBUTE_TYPE  ResourceAttribute;
  EFI_MEMORY_TYPE              MemoryType;
  ARM_MEMORY_REGION_ATTRIBUTES ArmAttributes;
} ARM_MEMORY_REGION_DESCRIPTOR_EX, *PARM_MEMORY_REGION_DESCRIPTOR_EX;

/* Resource types */
#define MEM_RES                 EFI_RESOURCE_MEMORY_RESERVED
#define SYS_MEM                 EFI_RESOURCE_SYSTEM_MEMORY
#define MMAP_IO                 EFI_RESOURCE_MEMORY_MAPPED_IO

/* Resource attributes */
#define INITIALIZED             EFI_RESOURCE_ATTRIBUTE_INITIALIZED
#define UNCACHEABLE             EFI_RESOURCE_ATTRIBUTE_UNCACHEABLE
#define SYS_MEM_CAP_XN          (SYS_MEM_CAP | EFI_RESOURCE_ATTRIBUTE_EXECUTION_PROTECTED)

/* Memory types */
#define BsData                  EfiBootServicesData
#define Conv                    EfiConventionalMemory
#define MmIO                    EfiMemoryMappedIO
#define Reserv                  EfiReservedMemoryType
#define RtData                  EfiRuntimeServicesData

/* ARM MMU attributes */
#define NS_DEVICE               ARM_MEMORY_REGION_ATTRIBUTE_DEVICE
#define UNCACHED_UNBUFFERED     ARM_MEMORY_REGION_ATTRIBUTE_UNCACHED_UNBUFFERED
#define UNCACHED_UNBUFFERED_XN  ARM_MEMORY_REGION_ATTRIBUTE_UNCACHED_UNBUFFERED
#define WRITE_BACK              ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
#define WRITE_BACK_XN           ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK
#define WRITE_THROUGH_XN        ARM_MEMORY_REGION_ATTRIBUTE_WRITE_THROUGH

ARM_MEMORY_REGION_DESCRIPTOR_EX *
GetPlatformMemoryMap (
  VOID
  );

#endif /* __PLATFORM_MEMORY_MAP_LIB_H__ */
