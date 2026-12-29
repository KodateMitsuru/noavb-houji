/** @file
  GBL_EFI_BOOT_CONTROL_PROTOCOL implementation (read-only GPT A/B + misc BCB).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"

STATIC EFI_STATUS EFIAPI
GblGetSlotCount (GBL_EFI_BOOT_CONTROL_PROTOCOL *This, UINT8 *SlotCount)
{
  (VOID)This;
  if (SlotCount == NULL) return EFI_INVALID_PARAMETER;
  *SlotCount = 2U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblGetSlotInfo (GBL_EFI_BOOT_CONTROL_PROTOCOL *This, UINT8 Index, GBL_EFI_SLOT_INFO *Info)
{
  UINT64 Attrs;
  (VOID)This;
  if (Info == NULL || Index >= 2U) return EFI_INVALID_PARAMETER;
  EnsureGptScanned ();
  ZeroMem (Info, sizeof (*Info));
  Attrs                = gBootParts[Index].Valid ? gBootParts[Index].Attrs : 0ULL;
  Info->Suffix         = (Index == 0U) ? (UINT32)'a' : (UINT32)'b';
  Info->Priority       = (UINT8)((Attrs >> 48) & 0x3ULL);
  if (Info->Priority == 0U) Info->Priority = (Index == gActiveSlot) ? 15U : 14U;
  Info->RemainingTries = (UINT8)((Attrs >> 51) & 0x7ULL);
  Info->Successful     = (UINT8)((Attrs >> 54) & 0x1ULL);
  if (!gBootParts[Index].Valid) {
    Info->UnbootableReason = GblEfiUnbootableReasonNoMoreTries;
  } else if (((Attrs >> 55) & 0x1ULL) != 0ULL) {
    Info->UnbootableReason = GblEfiUnbootableReasonUserRequested;
  } else if (Info->RemainingTries == 0U && Info->Successful == 0U) {
    Info->UnbootableReason = GblEfiUnbootableReasonNoMoreTries;
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblGetCurrentSlot (GBL_EFI_BOOT_CONTROL_PROTOCOL *This, GBL_EFI_SLOT_INFO *Info)
{
  EnsureGptScanned ();
  return GblGetSlotInfo (This, gBootSlot, Info);
}

STATIC EFI_STATUS EFIAPI
GblSetActiveSlot (GBL_EFI_BOOT_CONTROL_PROTOCOL *This, UINT8 Index)
{
  (VOID)This;
  EnsureGptScanned ();
  if (Index >= 2U || !gBootParts[Index].Valid) return EFI_INVALID_PARAMETER;
  /* Stage 2 keeps GPT read-only; switch the active boot target in memory for fallback */
  gBootSlot = Index;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblGetOneShotBootMode (GBL_EFI_BOOT_CONTROL_PROTOCOL *This, UINT32 *Mode)
{
  UINT8 *Bcb;
  (VOID)This;
  if (Mode == NULL) return EFI_INVALID_PARAMETER;
  *Mode = GblEfiOneShotBootModeNone;
  EnsureGptScanned ();
  if (gMiscPart.Valid && gMiscPart.BlkIo != NULL) {
    Bcb = AllocateZeroPool (gMiscPart.BlkSize);
    if (Bcb != NULL) {
      if (!EFI_ERROR (gMiscPart.BlkIo->ReadBlocks (gMiscPart.BlkIo, gMiscPart.BlkIo->Media->MediaId, 0ULL, gMiscPart.BlkSize, Bcb))) {
        if (AsciiStrnCmp ((CONST CHAR8 *)Bcb, "boot-recovery", 13) == 0) {
          *Mode = GblEfiOneShotBootModeRecovery;
        }
        /* Note: bootonce-bootloader was already handled by Stage 1 StockABL
         * before launching Stage 2 (e.g. via fastboot boot). */
      }
      FreePool (Bcb);
    }
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblHandleLoadedOs (GBL_EFI_BOOT_CONTROL_PROTOCOL *This, CONST GBL_EFI_LOADED_OS *Os)
{
  (VOID)This;
  if (Os == NULL) return EFI_INVALID_PARAMETER;
  DEBUG ((DEBUG_WARN, "GblPlatform: HandleLoadedOs Kernel=0x%lx(%lu) Ramdisk=0x%lx(%lu) FDT=0x%lx(%lu)\n",
          (UINT64)Os->Kernel, (UINT64)Os->KernelSize,
          (UINT64)Os->Ramdisk, (UINT64)Os->RamdiskSize,
          (UINT64)Os->DeviceTree, (UINT64)Os->DeviceTreeSize));
  FlushStage2LogToUefiLog0 ();
  return EFI_SUCCESS;
}

GBL_EFI_BOOT_CONTROL_PROTOCOL gGblBootControlProtocol = {
  GBL_EFI_BOOT_CONTROL_PROTOCOL_REVISION,
  GblGetSlotCount,
  GblGetSlotInfo,
  GblGetCurrentSlot,
  GblSetActiveSlot,
  GblGetOneShotBootMode,
  GblHandleLoadedOs
};
