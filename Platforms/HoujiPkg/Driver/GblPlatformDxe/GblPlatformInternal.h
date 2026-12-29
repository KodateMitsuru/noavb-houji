/** @file
  Internal shared definitions for GblPlatformDxe (houji / SM8650).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#ifndef __GBL_PLATFORM_INTERNAL_H__
#define __GBL_PLATFORM_INTERNAL_H__

#include <Uefi.h>
#include <PiDxe.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/PartitionInfo.h>
#include <Protocol/GblEfiAvb.h>
#include <Protocol/GblEfiAvf.h>
#include <Protocol/GblEfiBootControl.h>
#include <Protocol/GblEfiBootMemory.h>
#include <Protocol/GblEfiDebug.h>
#include <Protocol/GblEfiFastboot.h>
#include <Protocol/GblEfiOsConfiguration.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define PABT_MAGIC               0x54424150U /* 'PABT' */
#define PABT_META_OFFSET         0x007FF000ULL
#define PABT_PAYLOAD_OFFSET      0x00800000ULL
#define BOOTCONFIG_MAGIC         "#BOOTCONFIG\n"
#define BOOTCONFIG_MAGIC_LEN     12U

#define ReadLe32(P)     ReadUnaligned32 ((CONST UINT32 *)(CONST VOID *)(P))
#define WriteLe32(P, V) WriteUnaligned32 ((UINT32 *)(VOID *)(P), (UINT32)(V))
#define ReadLe64(P)     ReadUnaligned64 ((CONST UINT64 *)(CONST VOID *)(P))
#define ReadBe32(P)     SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)(CONST VOID *)(P)))
#define ReadBe64(P)     SwapBytes64 (ReadUnaligned64 ((CONST UINT64 *)(CONST VOID *)(P)))
#define NowMs()         DivU64x32 (GetTimeInNanoSecond (GetPerformanceCounter ()), 1000000U)

#pragma pack(1)
typedef struct {
  UINT32 Magic;
  UINT16 Version;
  UINT16 HeaderSize;
  UINT64 PayloadOffset;
  UINT64 PayloadSize;
  UINT32 HeaderVersion;
  UINT32 Flags;
  UINT32 PayloadCrc32;
  UINT64 OrigImageSize;
  UINT64 OrigVbmetaOffset;
  UINT64 OrigPartitionSize;
  UINT32 MetaCrc32;
} PABT_META;
#pragma pack()

typedef struct {
  EFI_BLOCK_IO_PROTOCOL *BlkIo;
  UINT32                 BlkSize;
  UINT64                 Attrs;
  UINT64                 SizeBytes;
  BOOLEAN                Valid;
} GPT_PART_INFO;

typedef struct _EFI_DT_FIXUP_PROTOCOL EFI_DT_FIXUP_PROTOCOL;
struct _EFI_DT_FIXUP_PROTOCOL {
  UINT64 Revision;
  EFI_STATUS (EFIAPI *Fixup)(EFI_DT_FIXUP_PROTOCOL *This, VOID *Fdt, UINTN *BufferSize, UINT32 Flags);
};

/* Shared GPT storage state (GptStorage.c, backed by EDK2 PartitionDxe) */
extern GPT_PART_INFO          gBootParts[2];
extern GPT_PART_INFO          gInitBootParts[2];
extern GPT_PART_INFO          gVbmetaParts[2];
extern GPT_PART_INFO          gVbmetaSysParts[2];
extern GPT_PART_INFO          gMiscPart;
extern UINT8                  gActiveSlot;
extern UINT8                  gBootSlot;
extern UINT32                 gBootOsVer[2];
extern UINT32                 gBootOsSpl[2];
extern UINT8                  gVbhDigest[32];
extern UINT32                 gVbmTotalSize;
extern BOOLEAN                gVbhValid;

EFI_STATUS EnsureGptScanned (VOID);
BOOLEAN FindGptPartitionByName (
  IN  CONST CHAR8   *AsciiName,
  OUT GPT_PART_INFO *Out
  );
EFI_STATUS ReadAvb0Block (
  IN  CONST GPT_PART_INFO *Part,
  OUT UINT8              **OutBuf,
  OUT UINTN               *OutLen
  );
EFI_STATUS ReadAvb0BlockOrFooter (
  IN  CONST GPT_PART_INFO *Part,
  OUT UINT8              **OutBuf,
  OUT UINTN               *OutLen
  );
EFI_STATUS ReadTrailingBootAvb0 (
  IN  UINT8    Slot,
  OUT UINT8  **OutBuf,
  OUT UINTN   *OutLen
  );

/* Shared StockABL FDT/bootconfig helpers (OsConfigDt.c, backed by BaseFdtLib) */
VOID    CacheStockAblArtifacts (VOID);
UINT64  GetStockAblFdtAddress (VOID);
BOOLEAN GetStockAblInitrdRange (OUT UINT64 *OutStart, OUT UINT64 *OutEnd);
BOOLEAN GetStockAblBootConfigPtr (OUT CONST CHAR8 **OutPtr, OUT UINT32 *OutSize);

/* LkmOverlay.c */
BOOLEAN AppendLkmCpioOverlay (
  IN     CONST UINT8 *KernelBuf,
  IN     UINTN        KernelSize,
  IN     CONST UINT8 *ModulesSrcRamdisk,
  IN     UINTN        ModulesSrcSize,
  IN OUT UINT8       *DstRamdiskBuf,
  IN OUT UINTN       *DstRamdiskSize,
  IN     UINTN        DstRamdiskCap
  );

/* Protocol instances installed by GblPlatformDxe.c */
extern CONST EFI_GUID                    gEfiDtFixupProtocolGuid;
extern GBL_EFI_BOOT_MEMORY_PROTOCOL      gGblBootMemoryProtocol;
extern GBL_EFI_BOOT_CONTROL_PROTOCOL     gGblBootControlProtocol;
extern GBL_EFI_OS_CONFIGURATION_PROTOCOL gGblOsConfigProtocol;
extern EFI_DT_FIXUP_PROTOCOL             gEfiDtFixupProtocol;
extern GBL_EFI_AVB_PROTOCOL              gGblAvbProtocol;
extern GBL_EFI_DEBUG_PROTOCOL            gGblDebugProtocol;
extern GBL_EFI_AVF_PROTOCOL              gGblAvfProtocol;
extern GBL_EFI_FASTBOOT_PROTOCOL         gGblFastbootProtocol;

VOID PopulateFastbootSerialFromStockAbl (VOID);
VOID FlushStage2LogToUefiLog0 (VOID);

#endif /* __GBL_PLATFORM_INTERNAL_H__ */
