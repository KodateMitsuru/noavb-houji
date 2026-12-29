/** @file
  GBL_EFI_OS_CONFIGURATION_PROTOCOL & EFI_DT_FIXUP_PROTOCOL implementation
  (StockABL FDT/cmdline/bootconfig passthrough + SPMI batt_capa_pro).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"
#include <Library/MemoryMapHelperLib.h>

STATIC CONST EFI_GUID mQcomSpmiProtocolGuid = {
  0xfa5f306b, 0xf47d, 0x4ac4, { 0xa4, 0x7d, 0x88, 0x2f, 0x82, 0x04, 0xec, 0x30 }
};

typedef struct _HOUJI_SPMI_PROTOCOL HOUJI_SPMI_PROTOCOL;
struct _HOUJI_SPMI_PROTOCOL {
  UINT64 Revision;
  UINT32 (EFIAPI *ReadLong)(HOUJI_SPMI_PROTOCOL *This, UINT32 BusId, UINT32 SlaveId, UINT32 Priority, UINT32 RegAddr, UINT8 *Data, UINT32 DataLen, UINT32 *TotalBytesRead);
};

STATIC VOID   *mCachedStockFdt   = NULL;
STATIC UINT32  mCachedStockFdtSz = 0;
STATIC CHAR8  *mCachedStockBc    = NULL;
STATIC UINT32  mCachedStockBcSz  = 0;
STATIC UINT64  mCachedInitrdStart = 0;
STATIC UINT64  mCachedInitrdEnd   = 0;

#define HOUJI_FDT_HANDOFF_OFFSET 0x10080ULL
#define HOUJI_FDT_HANDOFF_MAGIC  0x54444648U /* 'HFDT' */

UINT64
GetStockAblFdtAddress (VOID)
{
  ARM_MEMORY_REGION_DESCRIPTOR_EX Resv;
  CONST volatile UINT32          *Hdr;

  if (EFI_ERROR (LocateMemoryMapAreaByName ("UEFI RESV", &Resv)) ||
      Resv.Address == 0 || Resv.Length < HOUJI_FDT_HANDOFF_OFFSET + 16ULL) {
    return 0;
  }
  Hdr = (CONST volatile UINT32 *)(UINTN)(Resv.Address + HOUJI_FDT_HANDOFF_OFFSET);
  if (Hdr[0] == HOUJI_FDT_HANDOFF_MAGIC) {
    return *(CONST volatile UINT64 *)(UINTN)(Resv.Address + HOUJI_FDT_HANDOFF_OFFSET + 8ULL);
  }
  return 0;
}

STATIC BOOLEAN
FindFdtChosenInitrd (CONST VOID *Fdt, UINT64 *OutStart, UINT64 *OutEnd)
{
  INT32               Chosen, StartLen = 0, EndLen = 0;
  CONST FDT_PROPERTY *StartProp, *EndProp;
  UINT64              StartVal, EndVal;

  if (Fdt == NULL || FdtCheckHeader (Fdt) != 0) return FALSE;
  Chosen = FdtSubnodeOffset (Fdt, 0, "chosen");
  if (Chosen < 0) return FALSE;
  StartProp = FdtGetProperty (Fdt, Chosen, "linux,initrd-start", &StartLen);
  EndProp   = FdtGetProperty (Fdt, Chosen, "linux,initrd-end", &EndLen);
  if (StartProp == NULL || EndProp == NULL || (StartLen != 4 && StartLen != 8) || (EndLen != 4 && EndLen != 8)) {
    return FALSE;
  }
  StartVal = (StartLen == 8) ? ReadBe64 (StartProp->Data) : (UINT64)ReadBe32 (StartProp->Data);
  EndVal   = (EndLen == 8)   ? ReadBe64 (EndProp->Data)   : (UINT64)ReadBe32 (EndProp->Data);
  if (StartVal != 0 && EndVal > StartVal) {
    *OutStart = StartVal;
    *OutEnd   = EndVal;
    return TRUE;
  }
  return FALSE;
}

VOID
CacheStockAblArtifacts (VOID)
{
  UINT64       FdtAddr = GetStockAblFdtAddress ();
  CONST VOID  *StockFdt;
  UINT32       Sz;
  UINT64       Start = 0, End = 0;

  if (FdtAddr == 0 || mCachedStockFdt != NULL) return;
  StockFdt = (CONST VOID *)(UINTN)FdtAddr;
  if (FdtCheckHeader (StockFdt) != 0) return;
  Sz = FdtTotalSize (StockFdt);
  if (Sz > 0 && Sz <= 4U * 1024U * 1024U) {
    mCachedStockFdt = AllocatePool (Sz);
    if (mCachedStockFdt != NULL) {
      CopyMem (mCachedStockFdt, StockFdt, Sz);
      mCachedStockFdtSz = Sz;
    }
  }
  if (FindFdtChosenInitrd (StockFdt, &Start, &End) && End > Start) {
    mCachedInitrdStart = Start;
    mCachedInitrdEnd   = End;
    if (End - Start >= 20ULL) {
      CONST UINT8 *Tail = (CONST UINT8 *)(UINTN)(End - 20ULL);
      if (CompareMem (Tail + 8, BOOTCONFIG_MAGIC, BOOTCONFIG_MAGIC_LEN) == 0) {
        UINT32 BcSz = ReadLe32 (Tail);
        if (BcSz > 0 && (UINT64)BcSz + 20ULL <= (End - Start)) {
          mCachedStockBc = AllocatePool (BcSz + 1U);
          if (mCachedStockBc != NULL) {
            CopyMem (mCachedStockBc, (CONST VOID *)(UINTN)(End - 20ULL - (UINT64)BcSz), BcSz);
            mCachedStockBc[BcSz] = '\0';
            mCachedStockBcSz     = BcSz;
          }
        }
      }
    }
  }
}

BOOLEAN
GetStockAblInitrdRange (OUT UINT64 *OutStart, OUT UINT64 *OutEnd)
{
  if (OutStart == NULL || OutEnd == NULL) return FALSE;
  if (mCachedInitrdEnd > mCachedInitrdStart) {
    *OutStart = mCachedInitrdStart;
    *OutEnd   = mCachedInitrdEnd;
    return TRUE;
  }
  {
    UINT64 FdtAddr = GetStockAblFdtAddress ();
    if (FdtAddr == 0) return FALSE;
    return FindFdtChosenInitrd ((CONST VOID *)(UINTN)FdtAddr, OutStart, OutEnd);
  }
}

BOOLEAN
GetStockAblBootConfigPtr (OUT CONST CHAR8 **OutPtr, OUT UINT32 *OutSize)
{
  *OutPtr = NULL; *OutSize = 0;
  if (mCachedStockBc != NULL && mCachedStockBcSz > 0) {
    *OutPtr  = mCachedStockBc;
    *OutSize = mCachedStockBcSz;
    return TRUE;
  }
  return FALSE;
}

STATIC BOOLEAN
LineMatchesKey (CONST CHAR8 *Line, UINTN Len, CONST CHAR8 *Key)
{
  UINTN KLen = AsciiStrLen (Key);
  return (Len > KLen && CompareMem (Line, Key, KLen) == 0 && (Line[KLen] == '=' || Line[KLen] == ' '));
}

STATIC UINTN
CopyFilteredBootConfig (
  OUT CHAR8       *Dst,
  IN  UINTN        DstCap,
  IN  CONST CHAR8 *Src,
  IN  UINTN        SrcLen,
  IN  BOOLEAN      StripForceNormal
  )
{
  STATIC CONST CHAR8 * CONST StripKeys[] = {
    "androidboot.slot_suffix",
    "androidboot.verifiedbootstate",
    "androidboot.keymaster",
    "androidboot.veritymode",
    "androidboot.vbmeta.device_state",
    "androidboot.vbmeta.avb_version",
    "androidboot.vbmeta.hash_alg",
    "androidboot.vbmeta.size",
    "androidboot.vbmeta.digest",
  };
  UINTN Pos = 0, OutLen = 0;

  while (Pos < SrcLen) {
    UINTN Start = Pos, LineLen, k;
    BOOLEAN Drop = FALSE;
    while (Pos < SrcLen && Src[Pos] != '\n' && Src[Pos] != '\0') Pos++;
    LineLen = Pos - Start;
    if (Pos < SrcLen) Pos++;
    while (LineLen > 0 && (Src[Start + LineLen - 1] == '\r' || Src[Start + LineLen - 1] == ' ')) LineLen--;
    if (LineLen == 0) continue;
    if (StripForceNormal && LineMatchesKey (Src + Start, LineLen, "androidboot.force_normal_boot")) {
      Drop = TRUE;
    }
    for (k = 0; !Drop && k < ARRAY_SIZE (StripKeys); k++) {
      if (LineMatchesKey (Src + Start, LineLen, StripKeys[k])) Drop = TRUE;
    }
    if (!Drop && OutLen + LineLen + 1U <= DstCap) {
      CopyMem (Dst + OutLen, Src + Start, LineLen);
      OutLen += LineLen;
      Dst[OutLen++] = '\n';
    }
  }
  return OutLen;
}

STATIC EFI_STATUS EFIAPI
GblFixupBootConfig (
  IN     GBL_EFI_OS_CONFIGURATION_PROTOCOL *This,
  IN     UINTN                              BootConfigSize,
  IN     CONST CHAR8                       *BootConfig,
  IN OUT UINTN                             *FixupBufferSize,
  OUT    CHAR8                             *Fixup
  )
{
  CONST CHAR8         *BcData = NULL;
  UINT32               BcSize = 0;
  BOOLEAN              IsRecovery = FALSE;
  BOOLEAN              HasBattCapa = FALSE;
  HOUJI_SPMI_PROTOCOL *Spmi = NULL;
  CHAR8               *Tmp;
  UINTN                OutLen = 0, Cap = 4096U, i;

  (VOID)This;
  if (FixupBufferSize == NULL) return EFI_INVALID_PARAMETER;

  if (BootConfig != NULL && BootConfigSize >= 31U) {
    for (i = 0; i + 31U <= BootConfigSize; i++) {
      if (CompareMem (BootConfig + i, "androidboot.force_normal_boot=0", 31U) == 0) {
        IsRecovery = TRUE;
        break;
      }
    }
  }

  GetStockAblBootConfigPtr (&BcData, &BcSize);
  if ((BcData == NULL || BcSize == 0) && BootConfig != NULL && BootConfigSize > 0) {
    BcData = BootConfig;
    BcSize = (UINT32)BootConfigSize;
  }

  Tmp = AllocateZeroPool (Cap);
  if (Tmp == NULL) return EFI_OUT_OF_RESOURCES;

  if (BcData != NULL && BcSize > 0) {
    OutLen = CopyFilteredBootConfig (Tmp, Cap - 1024U, BcData, BcSize, !IsRecovery);
  }

  /* Match Qualcomm partial-goods QSPA properties expected by houji userspace */
  {
    BOOLEAN HasQspa = FALSE;
    for (i = 0; i + 28U <= OutLen; i++) {
      if (CompareMem (Tmp + i, "androidboot.vendor.qspa.gpu=", 28U) == 0) {
        HasQspa = TRUE;
        break;
      }
    }
    if (!HasQspa) {
      OutLen += AsciiSPrint (
                  Tmp + OutLen, Cap - OutLen,
                  "androidboot.vendor.qspa.gpu=enabled\n"
                  "androidboot.vendor.qspa.video=enabled\n"
                  "androidboot.vendor.qspa.camera=enabled\n"
                  "androidboot.vendor.qspa.display=enabled\n"
                  "androidboot.vendor.qspa.audio=enabled\n"
                  "androidboot.vendor.qspa.modem=enabled\n"
                  "androidboot.vendor.qspa.wlan=enabled\n"
                  "androidboot.vendor.qspa.comp=enabled\n"
                  "androidboot.vendor.qspa.sensors=enabled\n"
                  "androidboot.vendor.qspa.npu=enabled\n"
                  "androidboot.vendor.qspa.spss=enabled\n"
                  "androidboot.vendor.qspa.nav=enabled\n"
                  "androidboot.vendor.qspa.comp1=enabled\n"
                  "androidboot.vendor.qspa.display1=enabled\n"
                  "androidboot.vendor.qspa.nsp=enabled\n"
                  "androidboot.vendor.qspa.eva=enabled\n");
    }
  }

  if (!IsRecovery) {
    OutLen += AsciiSPrint (Tmp + OutLen, Cap - OutLen, "androidboot.force_normal_boot=1\n");
  }
  OutLen += AsciiSPrint (Tmp + OutLen, Cap - OutLen, "androidboot.slot_suffix=_%c\n", gBootSlot ? 'b' : 'a');
  OutLen += AsciiSPrint (
              Tmp + OutLen, Cap - OutLen,
              "androidboot.verifiedbootstate=green\n"
              "androidboot.keymaster=1\n"
              "androidboot.veritymode=enforcing\n"
              "androidboot.vbmeta.device_state=locked\n"
              "androidboot.vbmeta.avb_version=1.2\n"
              "androidboot.vbmeta.hash_alg=sha256\n");
  if (gVbhValid) {
    CHAR8 Hex[65];
    STATIC CONST CHAR8 HexCh[] = "0123456789abcdef";
    for (i = 0; i < 32U; i++) {
      Hex[i * 2U]      = HexCh[(gVbhDigest[i] >> 4) & 0xFU];
      Hex[i * 2U + 1U] = HexCh[gVbhDigest[i] & 0xFU];
    }
    Hex[64] = '\0';
    OutLen += AsciiSPrint (Tmp + OutLen, Cap - OutLen,
                           "androidboot.vbmeta.size=%u\nandroidboot.vbmeta.digest=%a\n",
                           gVbmTotalSize, Hex);
  }

  for (i = 0; i + 25U <= OutLen; i++) {
    if (CompareMem (Tmp + i, "androidboot.batt_capa_pro", 25U) == 0) {
      HasBattCapa = TRUE;
      break;
    }
  }
  if (!HasBattCapa &&
      !EFI_ERROR (gBS->LocateProtocol ((EFI_GUID *)&mQcomSpmiProtocolGuid, NULL, (VOID **)&Spmi)) &&
      Spmi != NULL) {
    UINT8 Val = 0; UINT32 Got = 0;
    if (Spmi->ReadLong (Spmi, 0U, 0U, 1U, 0x8252U, &Val, 1U, &Got) == 0U && Got == 1U) {
      OutLen += AsciiSPrint (Tmp + OutLen, Cap - OutLen, "androidboot.batt_capa_pro=%u\n", Val ? 1U : 0U);
    }
  }

  if (*FixupBufferSize < OutLen) {
    *FixupBufferSize = OutLen;
    FreePool (Tmp);
    return EFI_BUFFER_TOO_SMALL;
  }
  if (Fixup == NULL) {
    FreePool (Tmp);
    return EFI_INVALID_PARAMETER;
  }
  CopyMem (Fixup, Tmp, OutLen);
  FreePool (Tmp);
  *FixupBufferSize = OutLen;
  DEBUG ((DEBUG_WARN, "GblPlatform: FixupBootConfig stock=%uB -> merged=%uB (rec=%u)\n",
          BcSize, (UINT32)OutLen, IsRecovery ? 1U : 0U));
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblSelectDeviceTrees (GBL_EFI_OS_CONFIGURATION_PROTOCOL *This, UINTN NumDeviceTrees, GBL_EFI_VERIFIED_DEVICE_TREE *DeviceTrees)
{
  UINTN i;
  (VOID)This;
  if (DeviceTrees == NULL) return EFI_INVALID_PARAMETER;
  for (i = 0; i < NumDeviceTrees; i++) {
    if (DeviceTrees[i].Metadata.Type == GblEfiDeviceTreeTypeDeviceTree) {
      DeviceTrees[i].Selected = TRUE;
      break;
    }
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblSelectFitConfiguration (GBL_EFI_OS_CONFIGURATION_PROTOCOL *This, UINTN FitSize, CONST UINT8 *Fit, UINTN MetaSz, CONST UINT8 *Meta, UINTN *SelOff)
{
  (VOID)This; (VOID)FitSize; (VOID)Fit; (VOID)MetaSz; (VOID)Meta; (VOID)SelOff;
  return EFI_UNSUPPORTED;
}

GBL_EFI_OS_CONFIGURATION_PROTOCOL gGblOsConfigProtocol = {
  GBL_EFI_OS_CONFIGURATION_PROTOCOL_REVISION,
  GblFixupBootConfig,
  GblSelectDeviceTrees,
  GblSelectFitConfiguration
};

STATIC EFI_STATUS EFIAPI
GblDtFixup (EFI_DT_FIXUP_PROTOCOL *This, VOID *Fdt, UINTN *BufferSize, UINT32 Flags)
{
  CONST VOID *StockFdt;
  UINT32      StockSize;

  (VOID)This; (VOID)Flags;
  if (Fdt == NULL || BufferSize == NULL) return EFI_INVALID_PARAMETER;
  if (mCachedStockFdt != NULL && mCachedStockFdtSz > 0) {
    StockFdt  = mCachedStockFdt;
    StockSize = mCachedStockFdtSz;
  } else {
    UINT64 StockFdtAddr = GetStockAblFdtAddress ();
    if (StockFdtAddr == 0) return EFI_NOT_FOUND;
    StockFdt = (CONST VOID *)(UINTN)StockFdtAddr;
    if (FdtCheckHeader (StockFdt) != 0) return EFI_VOLUME_CORRUPTED;
    StockSize = FdtTotalSize (StockFdt);
  }
  if (StockSize == 0 || *BufferSize < StockSize) { *BufferSize = StockSize; return EFI_BUFFER_TOO_SMALL; }
  CopyMem (Fdt, StockFdt, StockSize);
  *BufferSize = StockSize;
  DEBUG ((DEBUG_WARN, "GblPlatform: DtFixup StockABL FDT -> 0x%p (%uB)\n", Fdt, StockSize));
  return EFI_SUCCESS;
}

EFI_DT_FIXUP_PROTOCOL gEfiDtFixupProtocol = {
  0x00010000ULL,
  GblDtFixup
};
