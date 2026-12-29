/** @file
  Internal shared definitions for GblBootApp (Generic Android Bootloader).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#ifndef __GBL_BOOT_INTERNAL_H__
#define __GBL_BOOT_INTERNAL_H__

#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/Rng.h>
#include <Protocol/GblEfiAvb.h>
#include <Protocol/GblEfiBootControl.h>
#include <Protocol/GblEfiBootMemory.h>
#include <Protocol/GblEfiDebug.h>
#include <Protocol/GblEfiFastboot.h>
#include <Protocol/GblEfiOsConfiguration.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#define ANDROID_BOOT_MAGIC          "ANDROID!"
#define VENDOR_BOOT_MAGIC           "VNDRBOOT"
#define ARM64_KERNEL_MAGIC          0x644D5241U /* 'ARMd' */
#define BOOTCONFIG_MAGIC            "#BOOTCONFIG\n"
#define BOOTCONFIG_MAGIC_LEN        12U

#define VENDOR_RAMDISK_TYPE_NONE      0U
#define VENDOR_RAMDISK_TYPE_PLATFORM  1U
#define VENDOR_RAMDISK_TYPE_RECOVERY  2U
#define VENDOR_RAMDISK_TYPE_DLKM      3U

#define ReadLe32(P)     ReadUnaligned32 ((CONST UINT32 *)(CONST VOID *)(P))
#define WriteLe32(P, V) WriteUnaligned32 ((UINT32 *)(VOID *)(P), (UINT32)(V))
#define ReadBe32(P)     SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)(CONST VOID *)(P)))
#define ReadBe64(P)     SwapBytes64 (ReadUnaligned64 ((CONST UINT64 *)(CONST VOID *)(P)))
#define NowMs()         DivU64x32 (GetTimeInNanoSecond (GetPerformanceCounter ()), 1000000U)
#define AlignUp(V, A)   (((UINT64)(V) + (UINT64)(A) - 1ULL) & ~((UINT64)(A) - 1ULL))
#define GblLog(Fmt, ...) Print (L##Fmt L"\r\n", ##__VA_ARGS__)

typedef struct _EFI_DT_FIXUP_PROTOCOL EFI_DT_FIXUP_PROTOCOL;
struct _EFI_DT_FIXUP_PROTOCOL {
  UINT64 Revision;
  EFI_STATUS (EFIAPI *Fixup)(EFI_DT_FIXUP_PROTOCOL *This, VOID *Fdt, UINTN *BufferSize, UINT32 Flags);
};

#pragma pack(1)
typedef struct {
  UINT8  Magic[8];
  UINT32 KernelSize;
  UINT32 RamdiskSize;
  UINT32 OsVersion;
  UINT32 HeaderSize;
  UINT32 Reserved[4];
  UINT32 HeaderVersion;
  CHAR8  Cmdline[1536];
} ANDROID_BOOT_HDR_V3;

typedef struct {
  UINT8  Magic[8];
  UINT32 HeaderVersion;
  UINT32 PageSize;
  UINT32 KernelAddr;
  UINT32 RamdiskAddr;
  UINT32 VendorRamdiskSize;
  CHAR8  Cmdline[2048];
  UINT32 TagsAddr;
  CHAR8  Name[16];
  UINT32 HeaderSize;
  UINT32 DtbSize;
  UINT64 DtbAddr;
  /* v4 extensions */
  UINT32 VendorRamdiskTableSize;
  UINT32 VendorRamdiskTableEntryNum;
  UINT32 VendorRamdiskTableEntrySize;
  UINT32 BootconfigSize;
} VENDOR_BOOT_HDR_V4;

typedef struct {
  UINT32 RamdiskSize;
  UINT32 RamdiskOffset;
  UINT32 RamdiskType;
  CHAR8  RamdiskName[32];
  UINT32 BoardId[16];
} VENDOR_RAMDISK_TABLE_ENTRY_V4;
#pragma pack()

/* GblDisk.c */
EFI_STATUS GblReadPartitionSlice (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CONST CHAR8                  *PartName,
  IN  UINT64                        Offset,
  IN  UINTN                         ReadLen,
  OUT VOID                         *OutBuf,
  OUT UINTN                        *ActualLen OPTIONAL
  );

EFI_STATUS GblLoadPartitionWholeOrPreloaded (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CONST CHAR8                  *PartName,
  IN  UINTN                         MaxBytes,
  OUT VOID                        **OutBuf,
  OUT UINTN                        *OutSize,
  OUT BOOLEAN                      *MustFree
  );

/* GblBootImg.c */
typedef struct {
  UINTN  KernelSize;
  UINTN  RamdiskSize;
  VOID  *VendorDtb;
  UINTN  VendorDtbSize;
  CHAR8 *VendorBootConfig;
  UINTN  VendorBootConfigSize;
} GBL_LOADED_IMAGES;

EFI_STATUS GblLoadAndroidImages (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CHAR8                         SlotSuffix,
  IN  BOOLEAN                       IsRecovery,
  OUT VOID                         *KernelBuf,
  IN  UINTN                         KernelCap,
  OUT VOID                         *RamdiskBuf,
  IN  UINTN                         RamdiskCap,
  OUT GBL_LOADED_IMAGES            *Out
  );

/* GblAvb.c */
EFI_STATUS GblVerifySlotAvb (
  IN  GBL_EFI_AVB_PROTOCOL         *Avb,
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CHAR8                         SlotSuffix,
  OUT GBL_EFI_AVB_BOOT_COLOR       *OutColor
  );

#endif /* __GBL_BOOT_INTERNAL_H__ */
