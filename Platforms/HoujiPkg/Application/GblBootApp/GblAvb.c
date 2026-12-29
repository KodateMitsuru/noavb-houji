/** @file
  Standard GBL AVB2 verification flow consuming GBL_EFI_AVB_PROTOCOL.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblBootInternal.h"

EFI_STATUS
GblVerifySlotAvb (
  IN  GBL_EFI_AVB_PROTOCOL         *Avb,
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CHAR8                         SlotSuffix,
  OUT GBL_EFI_AVB_BOOT_COLOR       *OutColor
  )
{
  EFI_STATUS                      Status;
  GBL_EFI_AVB_DEVICE_STATUS       DevStatus = 0;
  CHAR8                           VbmName[24], VbmSysName[32];
  VOID                           *VbmBuf = NULL, *VbmSysBuf = NULL;
  UINTN                           VbmSize = 0, VbmSysSize = 0;
  BOOLEAN                         FreeVbm = FALSE, FreeVbmSys = FALSE;
  UINT64                          AuthSz, PkOff, PkSz, MetaOff, MetaSz, RbIdx, StoredRb = 0;
  UINT32                          KeyStatus = GblEfiAvbKeyValidationStatusInvalid;
  GBL_EFI_AVB_BOOT_COLOR          Color     = GBL_EFI_AVB_BOOT_COLOR_RED;
  GBL_EFI_AVB_LOADED_PARTITION    LoadedParts[2];
  UINTN                           NumLoaded = 0;
  GBL_EFI_AVB_VERIFICATION_RESULT Result;

  *OutColor = GBL_EFI_AVB_BOOT_COLOR_RED;
  if (Avb == NULL) return EFI_INVALID_PARAMETER;

  Avb->ReadDeviceStatus (Avb, &DevStatus);

  AsciiSPrint (VbmName, sizeof (VbmName), "vbmeta_%c", SlotSuffix);
  AsciiSPrint (VbmSysName, sizeof (VbmSysName), "vbmeta_system_%c", SlotSuffix);

  Status = GblLoadPartitionWholeOrPreloaded (BootMem, VbmName, 256U * 1024U, &VbmBuf, &VbmSize, &FreeVbm);
  if (!EFI_ERROR (Status) && VbmBuf != NULL && VbmSize >= 256U && CompareMem (VbmBuf, "AVB0", 4U) == 0) {
    CONST UINT8 *V = (CONST UINT8 *)VbmBuf;
    AuthSz  = ReadBe64 (V + 12);
    PkOff   = ReadBe64 (V + 64);
    PkSz    = ReadBe64 (V + 72);
    MetaOff = ReadBe64 (V + 80);
    MetaSz  = ReadBe64 (V + 88);
    RbIdx   = ReadBe64 (V + 112);

    if (256ULL + AuthSz + PkOff + PkSz <= VbmSize && PkSz > 0) {
      CONST UINT8 *PkPtr   = V + 256ULL + AuthSz + PkOff;
      CONST UINT8 *MetaPtr = (MetaSz > 0 && 256ULL + AuthSz + MetaOff + MetaSz <= VbmSize)
                               ? (V + 256ULL + AuthSz + MetaOff) : NULL;
      Avb->ValidateVbmetaPublicKey (Avb, (UINTN)PkSz, PkPtr, (UINTN)MetaSz, MetaPtr, &KeyStatus);
    }
    if (!EFI_ERROR (Avb->ReadRollbackIndex (Avb, 0U, &StoredRb)) && RbIdx < StoredRb) {
      KeyStatus = GblEfiAvbKeyValidationStatusInvalid;
    }

    LoadedParts[NumLoaded].BaseName = "vbmeta";
    LoadedParts[NumLoaded].DataSize = VbmSize;
    LoadedParts[NumLoaded].Data     = (CONST UINT8 *)VbmBuf;
    NumLoaded++;
  }

  if (!EFI_ERROR (GblLoadPartitionWholeOrPreloaded (BootMem, VbmSysName, 256U * 1024U,
                                                    &VbmSysBuf, &VbmSysSize, &FreeVbmSys)) &&
      VbmSysBuf != NULL && VbmSysSize >= 256U && CompareMem (VbmSysBuf, "AVB0", 4U) == 0) {
    LoadedParts[NumLoaded].BaseName = "vbmeta_system";
    LoadedParts[NumLoaded].DataSize = VbmSysSize;
    LoadedParts[NumLoaded].Data     = (CONST UINT8 *)VbmSysBuf;
    NumLoaded++;
  }

  if ((DevStatus & GBL_EFI_AVB_DEVICE_STATUS_UNLOCKED) != 0ULL) {
    Color = GBL_EFI_AVB_BOOT_COLOR_ORANGE;
  } else if (KeyStatus == GblEfiAvbKeyValidationStatusValid) {
    Color = GBL_EFI_AVB_BOOT_COLOR_GREEN;
  } else if (KeyStatus == GblEfiAvbKeyValidationStatusValidCustomKey) {
    Color = GBL_EFI_AVB_BOOT_COLOR_YELLOW;
  } else {
    Color = GBL_EFI_AVB_BOOT_COLOR_RED;
  }

  ZeroMem (&Result, sizeof (Result));
  Result.ColorFlags    = Color;
  Result.NumPartitions = NumLoaded;
  Result.Partitions    = LoadedParts;

  Status = Avb->HandleVerificationResult (Avb, &Result);
  GblLog ("  [avb] dev=%a parts=%u key=%u rb=%lu color=0x%lx -> %r",
          ((DevStatus & GBL_EFI_AVB_DEVICE_STATUS_UNLOCKED) != 0ULL) ? "unlocked" : "locked",
          (UINT32)NumLoaded, KeyStatus, StoredRb, (UINT64)Color, Status);
  if (FreeVbm && VbmBuf != NULL) FreePool (VbmBuf);
  if (FreeVbmSys && VbmSysBuf != NULL) FreePool (VbmSysBuf);

  *OutColor = Color;
  return Status;
}
