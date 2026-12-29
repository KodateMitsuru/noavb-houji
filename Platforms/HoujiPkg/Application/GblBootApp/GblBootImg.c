/** @file
  Standard Android Boot Image v3/v4, Vendor Boot v3/v4, and Init Boot v4
  loader for GblBootApp.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblBootInternal.h"

STATIC EFI_STATUS
LoadBootImage (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CHAR8                         SlotSuffix,
  OUT VOID                         *KernelBuf,
  IN  UINTN                         KernelCap,
  OUT UINTN                        *KernelSize,
  OUT VOID                         *RamdiskBuf,
  IN  UINTN                         RamdiskCap,
  IN OUT UINTN                     *RamdiskSize
  )
{
  EFI_STATUS          Status;
  CHAR8               PartName[16];
  ANDROID_BOOT_HDR_V3 Hdr;
  UINTN               Got = 0;
  UINT64              RamdiskOff;

  AsciiSPrint (PartName, sizeof (PartName), "boot_%c", SlotSuffix);
  Status = GblReadPartitionSlice (BootMem, PartName, 0ULL, sizeof (Hdr), &Hdr, &Got);
  if (EFI_ERROR (Status) || Got < sizeof (Hdr) || CompareMem (Hdr.Magic, ANDROID_BOOT_MAGIC, 8U) != 0) {
    Print (L"ERROR: invalid %a header (%r)\r\n", PartName, Status);
    return EFI_LOAD_ERROR;
  }
  if (Hdr.HeaderVersion < 3U || Hdr.KernelSize == 0 || Hdr.KernelSize > KernelCap) {
    Print (L"ERROR: unsupported %a hv=%u kernel=%u\r\n", PartName, Hdr.HeaderVersion, Hdr.KernelSize);
    return EFI_LOAD_ERROR;
  }

  Status = GblReadPartitionSlice (BootMem, PartName, 4096ULL, Hdr.KernelSize, KernelBuf, &Got);
  if (EFI_ERROR (Status) || Got < Hdr.KernelSize) return EFI_LOAD_ERROR;
  if (ReadLe32 ((CONST UINT8 *)KernelBuf + 0x38U) != ARM64_KERNEL_MAGIC) {
    Print (L"ERROR: %a kernel missing ARM64 magic\r\n", PartName);
    return EFI_LOAD_ERROR;
  }
  *KernelSize = Hdr.KernelSize;
  GblLog ("  [img] %a: hv=%u kernel=%uB ramdisk=%uB",
          PartName, Hdr.HeaderVersion, Hdr.KernelSize, Hdr.RamdiskSize);

  if (Hdr.RamdiskSize > 0) {
    if (*RamdiskSize + Hdr.RamdiskSize > RamdiskCap) return EFI_BUFFER_TOO_SMALL;
    RamdiskOff = AlignUp (4096ULL + Hdr.KernelSize, 4096ULL);
    Status     = GblReadPartitionSlice (BootMem, PartName, RamdiskOff, Hdr.RamdiskSize,
                                        (UINT8 *)RamdiskBuf + *RamdiskSize, &Got);
    if (EFI_ERROR (Status) || Got < Hdr.RamdiskSize) return EFI_LOAD_ERROR;
    *RamdiskSize += Hdr.RamdiskSize;
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
LoadVendorBootImage (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CHAR8                         SlotSuffix,
  IN  BOOLEAN                       IsRecovery,
  OUT VOID                         *RamdiskBuf,
  IN  UINTN                         RamdiskCap,
  IN OUT UINTN                     *RamdiskSize,
  OUT VOID                        **OutDtb,
  OUT UINTN                        *OutDtbSize,
  OUT CHAR8                       **OutBootConfig,
  OUT UINTN                        *OutBootConfigSize
  )
{
  EFI_STATUS         Status;
  CHAR8              PartName[24];
  VENDOR_BOOT_HDR_V4 Hdr;
  UINTN              Got = 0;
  UINT32             PageSz;
  UINT64             RamdiskOff, DtbOff, TableOff, BcOff;

  *OutDtb            = NULL;
  *OutDtbSize        = 0;
  *OutBootConfig     = NULL;
  *OutBootConfigSize = 0;

  AsciiSPrint (PartName, sizeof (PartName), "vendor_boot_%c", SlotSuffix);
  Status = GblReadPartitionSlice (BootMem, PartName, 0ULL, sizeof (Hdr), &Hdr, &Got);
  if (EFI_ERROR (Status)) return Status;
  if (Got < sizeof (Hdr) || CompareMem (Hdr.Magic, VENDOR_BOOT_MAGIC, 8U) != 0 || Hdr.HeaderVersion < 3U) {
    return EFI_VOLUME_CORRUPTED;
  }

  PageSz = (Hdr.PageSize >= 2048U && Hdr.PageSize <= 65536U) ? Hdr.PageSize : 4096U;
  RamdiskOff = AlignUp (Hdr.HeaderSize, PageSz);
  DtbOff     = RamdiskOff + AlignUp (Hdr.VendorRamdiskSize, PageSz);
  TableOff   = DtbOff + AlignUp (Hdr.DtbSize, PageSz);
  BcOff      = TableOff + AlignUp ((Hdr.HeaderVersion >= 4U) ? Hdr.VendorRamdiskTableSize : 0U, PageSz);

  if (Hdr.HeaderVersion >= 4U && Hdr.VendorRamdiskTableEntryNum > 0 &&
      Hdr.VendorRamdiskTableEntrySize >= sizeof (VENDOR_RAMDISK_TABLE_ENTRY_V4)) {
    UINT8 *TableBuf = AllocatePool (Hdr.VendorRamdiskTableSize);
    UINT32 i;
    if (TableBuf == NULL) return EFI_OUT_OF_RESOURCES;
    Status = GblReadPartitionSlice (BootMem, PartName, TableOff, Hdr.VendorRamdiskTableSize, TableBuf, &Got);
    if (EFI_ERROR (Status)) {
      FreePool (TableBuf);
      return Status;
    }
    for (i = 0; i < Hdr.VendorRamdiskTableEntryNum; i++) {
      CONST VENDOR_RAMDISK_TABLE_ENTRY_V4 *Ent =
        (CONST VENDOR_RAMDISK_TABLE_ENTRY_V4 *)(TableBuf + (UINTN)i * Hdr.VendorRamdiskTableEntrySize);
      BOOLEAN Take = (Ent->RamdiskType == VENDOR_RAMDISK_TYPE_NONE) ||
                     (Ent->RamdiskType == VENDOR_RAMDISK_TYPE_PLATFORM) ||
                     (Ent->RamdiskType == VENDOR_RAMDISK_TYPE_DLKM) ||
                     (IsRecovery && Ent->RamdiskType == VENDOR_RAMDISK_TYPE_RECOVERY);
      if (!Take || Ent->RamdiskSize == 0) continue;
      if (*RamdiskSize + Ent->RamdiskSize > RamdiskCap) {
        FreePool (TableBuf);
        return EFI_BUFFER_TOO_SMALL;
      }
      Status = GblReadPartitionSlice (BootMem, PartName, RamdiskOff + Ent->RamdiskOffset,
                                      Ent->RamdiskSize, (UINT8 *)RamdiskBuf + *RamdiskSize, &Got);
      if (EFI_ERROR (Status)) {
        FreePool (TableBuf);
        return Status;
      }
      *RamdiskSize += Ent->RamdiskSize;
    }
    FreePool (TableBuf);
  } else if (Hdr.VendorRamdiskSize > 0) {
    if (*RamdiskSize + Hdr.VendorRamdiskSize > RamdiskCap) return EFI_BUFFER_TOO_SMALL;
    Status = GblReadPartitionSlice (BootMem, PartName, RamdiskOff, Hdr.VendorRamdiskSize,
                                    (UINT8 *)RamdiskBuf + *RamdiskSize, &Got);
    if (EFI_ERROR (Status)) return Status;
    *RamdiskSize += Hdr.VendorRamdiskSize;
  }

  if (Hdr.DtbSize > 0 && Hdr.DtbSize <= 16U * 1024U * 1024U) {
    VOID *Dtb = AllocateAlignedPages (EFI_SIZE_TO_PAGES (Hdr.DtbSize), 4096U);
    if (Dtb != NULL) {
      if (!EFI_ERROR (GblReadPartitionSlice (BootMem, PartName, DtbOff, Hdr.DtbSize, Dtb, &Got)) &&
          Got == Hdr.DtbSize) {
        *OutDtb     = Dtb;
        *OutDtbSize = Hdr.DtbSize;
      } else {
        FreeAlignedPages (Dtb, EFI_SIZE_TO_PAGES (Hdr.DtbSize));
      }
    }
  }

  if (Hdr.HeaderVersion >= 4U && Hdr.BootconfigSize > 0 && Hdr.BootconfigSize <= 64U * 1024U) {
    CHAR8 *Bc = AllocatePool (Hdr.BootconfigSize + 1U);
    if (Bc != NULL) {
      if (!EFI_ERROR (GblReadPartitionSlice (BootMem, PartName, BcOff, Hdr.BootconfigSize, Bc, &Got)) &&
          Got == Hdr.BootconfigSize) {
        Bc[Hdr.BootconfigSize] = '\0';
        *OutBootConfig         = Bc;
        *OutBootConfigSize     = Hdr.BootconfigSize;
      } else {
        FreePool (Bc);
      }
    }
  }
  GblLog ("  [img] %a: hv=%u ramdisk=%uB dtb=%uB bootconfig=%uB",
          PartName, Hdr.HeaderVersion, (UINT32)*RamdiskSize, (UINT32)*OutDtbSize, (UINT32)*OutBootConfigSize);
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
LoadInitBootImage (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CHAR8                         SlotSuffix,
  OUT VOID                         *RamdiskBuf,
  IN  UINTN                         RamdiskCap,
  IN OUT UINTN                     *RamdiskSize
  )
{
  EFI_STATUS          Status;
  CHAR8               PartName[20];
  ANDROID_BOOT_HDR_V3 Hdr;
  UINTN               Got = 0, Pad;

  AsciiSPrint (PartName, sizeof (PartName), "init_boot_%c", SlotSuffix);
  Status = GblReadPartitionSlice (BootMem, PartName, 0ULL, sizeof (Hdr), &Hdr, &Got);
  if (Status == EFI_NOT_FOUND) return EFI_SUCCESS; /* Optional on pre-Android 13 */
  if (EFI_ERROR (Status) || Got < sizeof (Hdr) || CompareMem (Hdr.Magic, ANDROID_BOOT_MAGIC, 8U) != 0) {
    return EFI_LOAD_ERROR;
  }
  if (Hdr.RamdiskSize == 0) return EFI_SUCCESS;

  Pad = (4U - (*RamdiskSize & 3U)) & 3U;
  if (*RamdiskSize + Pad + Hdr.RamdiskSize > RamdiskCap) return EFI_BUFFER_TOO_SMALL;
  if (Pad > 0) { ZeroMem ((UINT8 *)RamdiskBuf + *RamdiskSize, Pad); *RamdiskSize += Pad; }

  Status = GblReadPartitionSlice (BootMem, PartName, 4096ULL, Hdr.RamdiskSize,
                                  (UINT8 *)RamdiskBuf + *RamdiskSize, &Got);
  if (EFI_ERROR (Status) || Got < Hdr.RamdiskSize) return EFI_LOAD_ERROR;
  *RamdiskSize += Hdr.RamdiskSize;
  GblLog ("  [img] %a: hv=%u ramdisk=%uB", PartName, Hdr.HeaderVersion, Hdr.RamdiskSize);
  return EFI_SUCCESS;
}

EFI_STATUS
GblLoadAndroidImages (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CHAR8                         SlotSuffix,
  IN  BOOLEAN                       IsRecovery,
  OUT VOID                         *KernelBuf,
  IN  UINTN                         KernelCap,
  OUT VOID                         *RamdiskBuf,
  IN  UINTN                         RamdiskCap,
  OUT GBL_LOADED_IMAGES            *Out
  )
{
  EFI_STATUS Status;

  ZeroMem (Out, sizeof (*Out));

  /* Android GKI initramfs order: vendor_boot ramdisks -> init_boot ramdisk -> boot ramdisk */
  Status = LoadVendorBootImage (BootMem, SlotSuffix, IsRecovery, RamdiskBuf, RamdiskCap, &Out->RamdiskSize,
                                &Out->VendorDtb, &Out->VendorDtbSize, &Out->VendorBootConfig, &Out->VendorBootConfigSize);
  if (EFI_ERROR (Status) && Status != EFI_NOT_FOUND) {
    Print (L"ERROR: vendor_boot_%c load failed (%r)\r\n", (CHAR16)SlotSuffix, Status);
    return Status;
  }

  Status = LoadInitBootImage (BootMem, SlotSuffix, RamdiskBuf, RamdiskCap, &Out->RamdiskSize);
  if (EFI_ERROR (Status)) {
    Print (L"ERROR: init_boot_%c load failed (%r)\r\n", (CHAR16)SlotSuffix, Status);
    return Status;
  }

  Status = LoadBootImage (BootMem, SlotSuffix, KernelBuf, KernelCap, &Out->KernelSize,
                          RamdiskBuf, RamdiskCap, &Out->RamdiskSize);
  if (EFI_ERROR (Status)) return Status;

  return EFI_SUCCESS;
}
