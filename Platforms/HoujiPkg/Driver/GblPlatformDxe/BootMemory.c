/** @file
  GBL_EFI_BOOT_MEMORY_PROTOCOL implementation (boot buffers + PABT/vbmeta preload).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"
#include <Library/MemoryMapHelperLib.h>

STATIC UINT64  mKernelRegionBase = 0;
STATIC UINT64  mKernelRegionLen  = 0;

STATIC BOOLEAN
EnsureKernelRegion (
  VOID
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR_EX Region;

  if (mKernelRegionBase != 0 && mKernelRegionLen >= 256ULL * 1024ULL * 1024ULL) {
    return TRUE;
  }
  if (!EFI_ERROR (LocateMemoryMapAreaByName ("Kernel", &Region)) &&
      Region.Address != 0 && Region.Length >= 256ULL * 1024ULL * 1024ULL) {
    mKernelRegionBase = Region.Address;
    mKernelRegionLen  = Region.Length;
    return TRUE;
  }
  return FALSE;
}

STATIC VOID  *mGeneralLoadBuf       = NULL;
STATIC VOID  *mPvmfwBuf             = NULL;
STATIC VOID  *mFastbootDlBuf        = NULL;
STATIC VOID  *mPreloadedBootBuf[2]   = { NULL, NULL };
STATIC UINTN  mPreloadedBootSize[2]  = { 0, 0 };
STATIC VOID  *mPreloadedVbootBuf     = NULL;
STATIC UINTN  mPreloadedVbootSize    = 0;
STATIC UINT8  mEmptyInitBootHdr[4096];
STATIC BOOLEAN mEmptyInitBootReady   = FALSE;
STATIC VOID  *mPreloadedInitBuf[2]   = { NULL, NULL };
STATIC UINTN  mPreloadedInitSize[2]  = { 0, 0 };
STATIC VOID  *mPreloadedVbmBuf[2]    = { NULL, NULL };
STATIC UINTN  mPreloadedVbmSize[2]  = { 0, 0 };
STATIC VOID  *mPreloadedVbmSysBuf[2]  = { NULL, NULL };
STATIC UINTN  mPreloadedVbmSysSize[2] = { 0, 0 };

STATIC EFI_STATUS
PreloadTrailingBootSlot (
  IN  UINT8   Slot,
  OUT VOID  **OutAddr,
  OUT UINTN  *OutSize
  )
{
  EFI_STATUS  Status;
  UINT8      *MetaBlk;
  PABT_META  *Meta;
  UINT64      PartBytes, MetaLba, PayloadLba;
  UINTN       ReadSize;
  VOID       *Buf;

  if (Slot >= 2U) return EFI_INVALID_PARAMETER;
  if (mPreloadedBootBuf[Slot] != NULL && mPreloadedBootSize[Slot] > 0) {
    *OutAddr = mPreloadedBootBuf[Slot];
    *OutSize = mPreloadedBootSize[Slot];
    return EFI_SUCCESS;
  }

  Status = EnsureGptScanned ();
  if (EFI_ERROR (Status) || !gBootParts[Slot].Valid || gBootParts[Slot].BlkIo == NULL) return EFI_NOT_FOUND;

  PartBytes = gBootParts[Slot].SizeBytes;
  if (PartBytes < PABT_PAYLOAD_OFFSET + gBootParts[Slot].BlkSize) return EFI_VOLUME_CORRUPTED;

  MetaBlk = AllocatePool (gBootParts[Slot].BlkSize);
  if (MetaBlk == NULL) return EFI_OUT_OF_RESOURCES;

  MetaLba = PABT_META_OFFSET / gBootParts[Slot].BlkSize;
  Status  = gBootParts[Slot].BlkIo->ReadBlocks (
              gBootParts[Slot].BlkIo, gBootParts[Slot].BlkIo->Media->MediaId,
              MetaLba, gBootParts[Slot].BlkSize, MetaBlk);
  if (EFI_ERROR (Status)) {
    FreePool (MetaBlk);
    return Status;
  }

  Meta = (PABT_META *)MetaBlk;
  if (Meta->Magic != PABT_MAGIC ||
      Meta->PayloadOffset < PABT_PAYLOAD_OFFSET ||
      Meta->PayloadSize == 0 ||
      Meta->PayloadOffset + Meta->PayloadSize > PartBytes) {
    FreePool (MetaBlk);
    return EFI_VOLUME_CORRUPTED;
  }

  PayloadLba = Meta->PayloadOffset / gBootParts[Slot].BlkSize;
  ReadSize   = (UINTN)((Meta->PayloadSize + gBootParts[Slot].BlkSize - 1ULL) & ~((UINT64)gBootParts[Slot].BlkSize - 1ULL));
  Buf        = AllocateAlignedPages (EFI_SIZE_TO_PAGES (ReadSize), 4096U);
  if (Buf == NULL) {
    FreePool (MetaBlk);
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gBootParts[Slot].BlkIo->ReadBlocks (
             gBootParts[Slot].BlkIo, gBootParts[Slot].BlkIo->Media->MediaId,
             PayloadLba, ReadSize, Buf);
  if (EFI_ERROR (Status)) {
    FreeAlignedPages (Buf, EFI_SIZE_TO_PAGES (ReadSize));
    FreePool (MetaBlk);
    return Status;
  }

  if (Meta->PayloadSize >= 64U && CompareMem (Buf, "ANDROID!", 8) == 0) {
    UINT32 RawOs = ReadLe32 ((CONST UINT8 *)Buf + 16);
    gBootOsVer[Slot] = (RawOs >> 11) & 0x1FFFFFU;
    gBootOsSpl[Slot] = RawOs & 0x7FFU;
  }

  mPreloadedBootBuf[Slot]  = Buf;
  mPreloadedBootSize[Slot] = (UINTN)Meta->PayloadSize;
  DEBUG ((DEBUG_WARN, "GblPlatform: preloaded boot_%c @ 0x%p (%luB hv=%u OsVer=0x%x SPL=0x%x)\n",
          Slot ? 'b' : 'a', Buf, Meta->PayloadSize, Meta->HeaderVersion,
          gBootOsVer[Slot], gBootOsSpl[Slot]));
  FreePool (MetaBlk);
  *OutAddr = mPreloadedBootBuf[Slot];
  *OutSize = mPreloadedBootSize[Slot];
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
PreloadVendorBootFromStockAbl (
  IN  UINT8   Slot,
  OUT VOID  **OutAddr,
  OUT UINTN  *OutSize
  )
{
  EFI_STATUS Status;
  VOID      *BootAddr = NULL;
  UINTN      BootSize = 0, PureInitrdSize, AllocCap, FinalRamdiskSize;
  UINT32     KernelSize;
  UINT64     StockStart = 0, StockEnd = 0;
  UINT8     *Buf;

  if (Slot != gActiveSlot) return EFI_UNSUPPORTED;
  if (mPreloadedVbootBuf != NULL && mPreloadedVbootSize > 0) {
    *OutAddr = mPreloadedVbootBuf;
    *OutSize = mPreloadedVbootSize;
    return EFI_SUCCESS;
  }

  if (!GetStockAblInitrdRange (&StockStart, &StockEnd) || StockEnd <= StockStart) {
    return EFI_UNSUPPORTED;
  }

  Status = PreloadTrailingBootSlot (Slot, &BootAddr, &BootSize);
  if (EFI_ERROR (Status) || BootAddr == NULL || BootSize < 4096U) return Status;
  KernelSize = ReadLe32 ((CONST UINT8 *)BootAddr + 8);
  if (KernelSize == 0 || 4096ULL + KernelSize > BootSize) return EFI_LOAD_ERROR;

  PureInitrdSize = (UINTN)(StockEnd - StockStart);
  if (PureInitrdSize >= 20U) {
    CONST UINT8 *Tail = (CONST UINT8 *)(UINTN)(StockEnd - 20ULL);
    if (CompareMem (Tail + 8, BOOTCONFIG_MAGIC, BOOTCONFIG_MAGIC_LEN) == 0) {
      UINT32 OldBcSz = ReadLe32 (Tail);
      if ((UINTN)OldBcSz + 20U < PureInitrdSize) PureInitrdSize -= ((UINTN)OldBcSz + 20U);
    }
  }

  AllocCap = 4096U + PureInitrdSize + 512U * 1024U;
  Buf      = AllocateAlignedPages (EFI_SIZE_TO_PAGES (AllocCap), 4096U);
  if (Buf == NULL) return EFI_OUT_OF_RESOURCES;

  /* Synthesize standard VNDRBOOT v3 header wrapping StockABL's in-RAM initrd + LKM overlay */
  ZeroMem (Buf, 4096U);
  CopyMem (Buf, "VNDRBOOT", 8U);
  WriteLe32 (Buf + 8, 3U);     /* header_version = 3 */
  WriteLe32 (Buf + 12, 4096U); /* page_size = 4096 */
  WriteLe32 (Buf + 2096, 2112U); /* header_size = 2112 */

  CopyMem (Buf + 4096U, (CONST VOID *)(UINTN)StockStart, PureInitrdSize);
  FinalRamdiskSize = PureInitrdSize;
  if (!AppendLkmCpioOverlay ((CONST UINT8 *)BootAddr + 4096U, KernelSize,
                             Buf + 4096U, PureInitrdSize,
                             Buf + 4096U, &FinalRamdiskSize, AllocCap - 4096U)) {
    DEBUG ((DEBUG_WARN, "GblPlatform: LKM overlay failed on StockABL initrd passthrough\n"));
  }
  WriteLe32 (Buf + 24, (UINT32)FinalRamdiskSize); /* vendor_ramdisk_size */

  mPreloadedVbootBuf  = Buf;
  mPreloadedVbootSize = 4096U + FinalRamdiskSize;
  DEBUG ((DEBUG_WARN, "GblPlatform: StockABL initrd passthrough -> vendor_boot_%c (%luB, 0 UFS reads)\n",
          Slot ? 'b' : 'a', (UINT64)FinalRamdiskSize));
  *OutAddr = mPreloadedVbootBuf;
  *OutSize = mPreloadedVbootSize;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
PreloadInitBootWithLkmOverlay (
  IN  UINT8   Slot,
  OUT VOID  **OutAddr,
  OUT UINTN  *OutSize
  )
{
  EFI_STATUS  Status;
  VOID       *BootAddr = NULL;
  UINTN       BootSize = 0;
  UINT32      KernelSize, OrigRamdiskSize, BlkSz;
  UINTN       OrigReadBytes, AllocCap, RamdiskSize;
  UINT8      *HdrBlk, *Buf;
  UINT64      StockStart = 0, StockEnd = 0;

  if (Slot >= 2U) return EFI_INVALID_PARAMETER;
  if (mPreloadedInitBuf[Slot] != NULL && mPreloadedInitSize[Slot] > 0) {
    *OutAddr = mPreloadedInitBuf[Slot];
    *OutSize = mPreloadedInitSize[Slot];
    return EFI_SUCCESS;
  }

  Status = PreloadTrailingBootSlot (Slot, &BootAddr, &BootSize);
  if (EFI_ERROR (Status) || BootAddr == NULL || BootSize < 4096U) return Status;
  KernelSize = ReadLe32 ((CONST UINT8 *)BootAddr + 8);
  if (KernelSize == 0 || 4096ULL + KernelSize > BootSize) return EFI_LOAD_ERROR;

  if (!gInitBootParts[Slot].Valid || gInitBootParts[Slot].BlkIo == NULL) return EFI_NOT_FOUND;
  BlkSz  = gInitBootParts[Slot].BlkSize;
  HdrBlk = AllocatePool (BlkSz);
  if (HdrBlk == NULL) return EFI_OUT_OF_RESOURCES;

  Status = gInitBootParts[Slot].BlkIo->ReadBlocks (
             gInitBootParts[Slot].BlkIo, gInitBootParts[Slot].BlkIo->Media->MediaId,
             0ULL, BlkSz, HdrBlk);
  if (EFI_ERROR (Status) || CompareMem (HdrBlk, "ANDROID!", 8) != 0) {
    FreePool (HdrBlk);
    return EFI_VOLUME_CORRUPTED;
  }
  OrigRamdiskSize = ReadLe32 (HdrBlk + 12);
  FreePool (HdrBlk);

  OrigReadBytes = (UINTN)((4096ULL + OrigRamdiskSize + BlkSz - 1ULL) & ~((UINT64)BlkSz - 1ULL));
  AllocCap      = OrigReadBytes + 512U * 1024U;
  Buf           = AllocateAlignedPages (EFI_SIZE_TO_PAGES (AllocCap), 4096U);
  if (Buf == NULL) return EFI_OUT_OF_RESOURCES;

  Status = gInitBootParts[Slot].BlkIo->ReadBlocks (
             gInitBootParts[Slot].BlkIo, gInitBootParts[Slot].BlkIo->Media->MediaId,
             0ULL, OrigReadBytes, Buf);
  if (EFI_ERROR (Status)) {
    FreeAlignedPages (Buf, EFI_SIZE_TO_PAGES (AllocCap));
    return Status;
  }

  RamdiskSize = OrigRamdiskSize;
  if (GetStockAblInitrdRange (&StockStart, &StockEnd) && StockEnd > StockStart) {
    if (!AppendLkmCpioOverlay ((CONST UINT8 *)BootAddr + 4096U, KernelSize,
                               (CONST UINT8 *)(UINTN)StockStart, (UINTN)(StockEnd - StockStart),
                               Buf + 4096U, &RamdiskSize, AllocCap - 4096U)) {
      DEBUG ((DEBUG_WARN, "GblPlatform: LKM overlay failed for init_boot_%c\n", Slot ? 'b' : 'a'));
    } else {
      WriteLe32 (Buf + 12, (UINT32)RamdiskSize);
    }
  }

  mPreloadedInitBuf[Slot]  = Buf;
  mPreloadedInitSize[Slot] = 4096U + RamdiskSize;
  *OutAddr = mPreloadedInitBuf[Slot];
  *OutSize = mPreloadedInitSize[Slot];
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblGetPartitionBuffer (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *This,
  IN  CONST CHAR8                  *BaseName,
  OUT UINTN                        *Size,
  OUT VOID                        **Addr,
  OUT UINT32                       *Flag
  )
{
  EFI_STATUS Status;
  UINT8      Slot;

  (VOID)This;
  if (BaseName == NULL || Size == NULL || Addr == NULL || Flag == NULL) return EFI_INVALID_PARAMETER;
  EnsureGptScanned ();

  if (AsciiStrCmp (BaseName, "boot_a") == 0 || (AsciiStrCmp (BaseName, "boot") == 0 && gActiveSlot == 0U)) {
    Status = PreloadTrailingBootSlot (0U, Addr, Size);
    if (!EFI_ERROR (Status)) { *Flag = GblEfiPartitionBufferFlagPreloaded; return EFI_SUCCESS; }
    return Status;
  }
  if (AsciiStrCmp (BaseName, "boot_b") == 0 || (AsciiStrCmp (BaseName, "boot") == 0 && gActiveSlot == 1U)) {
    Status = PreloadTrailingBootSlot (1U, Addr, Size);
    if (!EFI_ERROR (Status)) { *Flag = GblEfiPartitionBufferFlagPreloaded; return EFI_SUCCESS; }
    return Status;
  }
  if (AsciiStrCmp (BaseName, "vendor_boot_a") == 0 || AsciiStrCmp (BaseName, "vendor_boot_b") == 0 ||
      AsciiStrCmp (BaseName, "vendor_boot") == 0) {
    Slot = (AsciiStrCmp (BaseName, "vendor_boot_b") == 0 || (AsciiStrCmp (BaseName, "vendor_boot") == 0 && gActiveSlot == 1U)) ? 1U : 0U;
    Status = PreloadVendorBootFromStockAbl (Slot, Addr, Size);
    if (!EFI_ERROR (Status)) { *Flag = GblEfiPartitionBufferFlagPreloaded; return EFI_SUCCESS; }
    return Status;
  }
  if (AsciiStrCmp (BaseName, "init_boot_a") == 0 || AsciiStrCmp (BaseName, "init_boot_b") == 0 ||
      AsciiStrCmp (BaseName, "init_boot") == 0) {
    Slot = (AsciiStrCmp (BaseName, "init_boot_b") == 0 || (AsciiStrCmp (BaseName, "init_boot") == 0 && gActiveSlot == 1U)) ? 1U : 0U;
    if (Slot == gActiveSlot && mPreloadedVbootBuf != NULL) {
      /* StockABL initrd already includes init_boot + LKM overlay via vendor_boot passthrough */
      if (!mEmptyInitBootReady) {
        ZeroMem (mEmptyInitBootHdr, sizeof (mEmptyInitBootHdr));
        CopyMem (mEmptyInitBootHdr, "ANDROID!", 8U);
        WriteLe32 (mEmptyInitBootHdr + 40, 4U); /* header_version = 4, ramdisk_size = 0 */
        mEmptyInitBootReady = TRUE;
      }
      *Addr = mEmptyInitBootHdr;
      *Size = sizeof (mEmptyInitBootHdr);
      *Flag = GblEfiPartitionBufferFlagPreloaded;
      return EFI_SUCCESS;
    }
    Status = PreloadInitBootWithLkmOverlay (Slot, Addr, Size);
    if (!EFI_ERROR (Status)) { *Flag = GblEfiPartitionBufferFlagPreloaded; return EFI_SUCCESS; }
    return Status;
  }
  if (AsciiStrCmp (BaseName, "vbmeta_a") == 0 || AsciiStrCmp (BaseName, "vbmeta_b") == 0 ||
      AsciiStrCmp (BaseName, "vbmeta") == 0) {
    Slot = (AsciiStrCmp (BaseName, "vbmeta_b") == 0 || (AsciiStrCmp (BaseName, "vbmeta") == 0 && gActiveSlot == 1U)) ? 1U : 0U;
    if (mPreloadedVbmBuf[Slot] == NULL) {
      UINT8 *Buf = NULL; UINTN Len = 0;
      Status = ReadAvb0Block (&gVbmetaParts[Slot], &Buf, &Len);
      if (EFI_ERROR (Status)) return Status;
      mPreloadedVbmBuf[Slot] = Buf; mPreloadedVbmSize[Slot] = Len;
    }
    *Addr = mPreloadedVbmBuf[Slot]; *Size = mPreloadedVbmSize[Slot];
    *Flag = GblEfiPartitionBufferFlagPreloaded;
    return EFI_SUCCESS;
  }
  if (AsciiStrCmp (BaseName, "vbmeta_system_a") == 0 || AsciiStrCmp (BaseName, "vbmeta_system_b") == 0 ||
      AsciiStrCmp (BaseName, "vbmeta_system") == 0) {
    Slot = (AsciiStrCmp (BaseName, "vbmeta_system_b") == 0 || (AsciiStrCmp (BaseName, "vbmeta_system") == 0 && gActiveSlot == 1U)) ? 1U : 0U;
    if (mPreloadedVbmSysBuf[Slot] == NULL) {
      UINT8 *Buf = NULL; UINTN Len = 0;
      Status = ReadAvb0Block (&gVbmetaSysParts[Slot], &Buf, &Len);
      if (EFI_ERROR (Status)) return Status;
      mPreloadedVbmSysBuf[Slot] = Buf; mPreloadedVbmSysSize[Slot] = Len;
    }
    *Addr = mPreloadedVbmSysBuf[Slot]; *Size = mPreloadedVbmSysSize[Slot];
    *Flag = GblEfiPartitionBufferFlagPreloaded;
    return EFI_SUCCESS;
  }
  return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI
GblSyncPartitionBuffer (GBL_EFI_BOOT_MEMORY_PROTOCOL *This, BOOLEAN SyncPreloaded)
{
  (VOID)This; (VOID)SyncPreloaded;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
GblGetBootBuffer (GBL_EFI_BOOT_MEMORY_PROTOCOL *This, UINT32 BufType, UINTN *Size, VOID **Addr)
{
  (VOID)This;
  if (Size == NULL || Addr == NULL) return EFI_INVALID_PARAMETER;
  switch (BufType) {
    case GblEfiBootBufferTypeKernel:
      if (!EnsureKernelRegion ()) return EFI_OUT_OF_RESOURCES;
      *Addr = (VOID *)(UINTN)mKernelRegionBase;
      *Size = 128U * 1024U * 1024U;
      return EFI_SUCCESS;
    case GblEfiBootBufferTypeFdt:
      if (!EnsureKernelRegion ()) return EFI_OUT_OF_RESOURCES;
      *Addr = (VOID *)(UINTN)(mKernelRegionBase + 204ULL * 1024ULL * 1024ULL);
      *Size = 2U * 1024U * 1024U;
      return EFI_SUCCESS;
    case GblEfiBootBufferTypeRamdisk:
      if (!EnsureKernelRegion ()) return EFI_OUT_OF_RESOURCES;
      *Addr = (VOID *)(UINTN)(mKernelRegionBase + 206ULL * 1024ULL * 1024ULL);
      *Size = (UINTN)(mKernelRegionLen - 206ULL * 1024ULL * 1024ULL);
      return EFI_SUCCESS;
    case GblEfiBootBufferTypeGeneralLoad:
      if (mGeneralLoadBuf == NULL) mGeneralLoadBuf = AllocateAlignedPages (EFI_SIZE_TO_PAGES (16U * 1024U * 1024U), 4096U);
      if (mGeneralLoadBuf == NULL) return EFI_OUT_OF_RESOURCES;
      *Addr = mGeneralLoadBuf; *Size = 16U * 1024U * 1024U; return EFI_SUCCESS;
    case GblEfiBootBufferTypePvmfwData:
      if (mPvmfwBuf == NULL) mPvmfwBuf = AllocateAlignedPages (EFI_SIZE_TO_PAGES (16U * 1024U * 1024U), 4096U);
      if (mPvmfwBuf == NULL) return EFI_OUT_OF_RESOURCES;
      *Addr = mPvmfwBuf; *Size = 16U * 1024U * 1024U; return EFI_SUCCESS;
    case GblEfiBootBufferTypeFastbootDownload:
      if (mFastbootDlBuf == NULL) mFastbootDlBuf = AllocateAlignedPages (EFI_SIZE_TO_PAGES (64U * 1024U * 1024U), 4096U);
      if (mFastbootDlBuf == NULL) return EFI_OUT_OF_RESOURCES;
      *Addr = mFastbootDlBuf; *Size = 64U * 1024U * 1024U; return EFI_SUCCESS;
    default:
      return EFI_UNSUPPORTED;
  }
}

GBL_EFI_BOOT_MEMORY_PROTOCOL gGblBootMemoryProtocol = {
  GBL_EFI_BOOT_MEMORY_PROTOCOL_REVISION,
  GblGetPartitionBuffer,
  GblSyncPartitionBuffer,
  GblGetBootBuffer
};
