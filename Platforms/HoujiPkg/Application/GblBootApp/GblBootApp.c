/** @file
  Generic Bootloader (GBL) UEFI application entry point.
  Pure-C, board-agnostic Android GBL implementing the standard Android boot
  flow over EDK2 EmbeddedPkg GBL EFI protocols and MdePkg BaseFdtLib.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblBootInternal.h"

STATIC CONST EFI_GUID mEfiDtFixupProtocolGuid = {
  0x60ed6ba9, 0xdfef, 0x4799, { 0xac, 0x7b, 0x75, 0xe0, 0xf8, 0x33, 0x45, 0x6c }
};

STATIC
__attribute__ ((noinline))
VOID
JumpToLinuxArm64 (
  IN UINT64 KernelEntry,
  IN UINT64 DtbAddr
  )
{
  register UINT64 EntryReg __asm__ ("x19") = KernelEntry;
  register UINT64 DtbReg   __asm__ ("x20") = DtbAddr;

  __asm__ __volatile__ (
    "mrs   x0, CurrentEL\n"
    "lsr   x0, x0, #2\n"
    "cmp   x0, #2\n"
    "b.eq  2f\n"
    "mrs   x1, sctlr_el1\n"
    "mov   x2, #0x1005\n"
    "bic   x1, x1, x2\n"
    "msr   sctlr_el1, x1\n"
    "dsb   sy\n"
    "isb\n"
    "tlbi  vmalle1\n"
    "b     3f\n"
    "2:\n"
    "mrs   x1, sctlr_el2\n"
    "mov   x2, #0x1005\n"
    "bic   x1, x1, x2\n"
    "msr   sctlr_el2, x1\n"
    "dsb   sy\n"
    "isb\n"
    "tlbi  alle2\n"
    "3:\n"
    "ic    iallu\n"
    "dsb   sy\n"
    "isb\n"
    "mov   x0, %1\n"
    "mov   x1, xzr\n"
    "mov   x2, xzr\n"
    "mov   x3, xzr\n"
    "br    %0\n"
    :
    : "r" (EntryReg), "r" (DtbReg)
    : "x0", "x1", "x2", "x3", "cc", "memory"
    );
  for (;;) {}
}

STATIC BOOLEAN
FdtPatchChosen (
  IN OUT VOID   *Fdt,
  IN     UINTN   FdtCap,
  IN     UINT64  StartVal,
  IN     UINT64  EndVal,
  OUT    BOOLEAN *OutRngSeeded
  )
{
  INT32             Chosen;
  EFI_RNG_PROTOCOL *Rng = NULL;
  UINT64            KaslrSeed = 0;
  UINT8             RngSeed[64];

  if (OutRngSeeded != NULL) *OutRngSeeded = FALSE;
  if (FdtOpenInto (Fdt, Fdt, (INT32)FdtCap) != 0) return FALSE;
  Chosen = FdtSubnodeOffset (Fdt, 0, "chosen");
  if (Chosen < 0) return FALSE;
  if (FdtSetPropU64 (Fdt, Chosen, "linux,initrd-start", StartVal) != 0 ||
      FdtSetPropU64 (Fdt, Chosen, "linux,initrd-end", EndVal) != 0) {
    return FALSE;
  }

  /* Refresh /chosen/kaslr-seed and /chosen/rng-seed with fresh hardware entropy */
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiRngProtocolGuid, NULL, (VOID **)&Rng)) && Rng != NULL) {
    if (!EFI_ERROR (Rng->GetRNG (Rng, NULL, sizeof (KaslrSeed), (UINT8 *)&KaslrSeed)) &&
        !EFI_ERROR (Rng->GetRNG (Rng, NULL, sizeof (RngSeed), RngSeed))) {
      if (FdtSetPropU64 (Fdt, Chosen, "kaslr-seed", KaslrSeed) == 0 &&
          FdtSetProp (Fdt, Chosen, "rng-seed", RngSeed, sizeof (RngSeed)) == 0 &&
          OutRngSeeded != NULL) {
        *OutRngSeeded = TRUE;
      }
    }
  }

  FdtPack (Fdt);
  return TRUE;
}

STATIC EFI_STATUS
ShutdownBootServices (
  IN EFI_HANDLE ImageHandle
  )
{
  EFI_STATUS             Status = EFI_SUCCESS;
  UINTN                  MapSize = 0, MapKey = 0, DescSize = 0, Try;
  UINT32                 DescVer = 0;
  EFI_MEMORY_DESCRIPTOR *Map = NULL;

  for (Try = 0; Try < 5U; Try++) {
    MapSize = 0;
    Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);
    if (Status != EFI_BUFFER_TOO_SMALL) return Status;
    MapSize += DescSize * 8U;
    Map = AllocatePool (MapSize);
    if (Map == NULL) return EFI_OUT_OF_RESOURCES;
    Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
    if (!EFI_ERROR (Status)) {
      Status = gBS->ExitBootServices (ImageHandle, MapKey);
      if (!EFI_ERROR (Status)) return EFI_SUCCESS;
    }
    FreePool (Map);
    Map = NULL;
  }
  return Status;
}

EFI_STATUS
EFIAPI
GblBootAppMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  EFI_STATUS                         Status;
  GBL_EFI_BOOT_CONTROL_PROTOCOL     *BootCtrl = NULL;
  GBL_EFI_BOOT_MEMORY_PROTOCOL      *BootMem  = NULL;
  GBL_EFI_OS_CONFIGURATION_PROTOCOL *OsCfg    = NULL;
  GBL_EFI_AVB_PROTOCOL              *Avb      = NULL;
  GBL_EFI_DEBUG_PROTOCOL            *GblDbg   = NULL;
  GBL_EFI_FASTBOOT_PROTOCOL         *Fastboot = NULL;
  EFI_DT_FIXUP_PROTOCOL             *DtFixup  = NULL;
  UINT32                             OneShot  = GblEfiOneShotBootModeNone;
  BOOLEAN                            IsRecovery = FALSE, RngSeeded = FALSE, BootedSlotOk = FALSE;
  GBL_EFI_SLOT_INFO                  Slot, CandSlots[4];
  UINT8                              CandIdx[4], SlotCount = 0, NumCands = 0, c;
  CHAR8                              SlotCh = 'a';
  VOID                              *KernelBuf = NULL, *RamdiskBuf = NULL, *FdtBuf = NULL;
  UINTN                              KernelCap = 0, RamdiskCap = 0, FdtCap = 0, FdtSize = 0;
  GBL_LOADED_IMAGES                  Images;
  GBL_EFI_AVB_BOOT_COLOR             AvbColor = GBL_EFI_AVB_BOOT_COLOR_RED;
  CHAR8                             *BaseBc   = NULL;
  UINTN                              BaseBcLen = 0, BcLen, Pad, i;
  UINT32                             BcSum = 0;
  GBL_EFI_LOADED_OS                  LoadedOs;
  UINT64                             TStart = NowMs ();

  (VOID)SystemTable;
  GblLog ("**** Generic Bootloader (GBL) ****");
  GblLog ("[%4lums] Locating GBL EFI protocols...", (UINT64)(NowMs () - TStart));

  gBS->LocateProtocol (&gGblEfiDebugProtocolGuid, NULL, (VOID **)&GblDbg);
  gBS->LocateProtocol (&gGblEfiFastbootProtocolGuid, NULL, (VOID **)&Fastboot);
  if (EFI_ERROR (gBS->LocateProtocol (&gGblEfiBootControlProtocolGuid, NULL, (VOID **)&BootCtrl)) ||
      EFI_ERROR (gBS->LocateProtocol (&gGblEfiBootMemoryProtocolGuid, NULL, (VOID **)&BootMem)) ||
      EFI_ERROR (gBS->LocateProtocol (&gGblEfiOsConfigurationProtocolGuid, NULL, (VOID **)&OsCfg)) ||
      EFI_ERROR (gBS->LocateProtocol (&gGblEfiAvbProtocolGuid, NULL, (VOID **)&Avb))) {
    Print (L"ERROR: required GBL protocols missing\r\n");
    if (GblDbg != NULL) GblDbg->FatalError (GblDbg, NULL, GblEfiDebugErrorTagBootError);
    return EFI_NOT_FOUND;
  }
  gBS->LocateProtocol ((EFI_GUID *)&mEfiDtFixupProtocolGuid, NULL, (VOID **)&DtFixup);

  if (!EFI_ERROR (BootCtrl->GetOneShotBootMode (BootCtrl, &OneShot))) {
    if (OneShot == GblEfiOneShotBootModeBootloader) {
      Print (L"One-shot boot mode: fastboot (serial=%a)\r\n",
             (Fastboot != NULL) ? (CONST CHAR8 *)Fastboot->SerialNumber : "unknown");
      return EFI_ABORTED;
    } else if (OneShot == GblEfiOneShotBootModeRecovery) {
      IsRecovery = TRUE;
      Print (L"One-shot boot mode: recovery\r\n");
    }
  }

  Print (L"Try booting as Android\r\n");

  ZeroMem (&Slot, sizeof (Slot));
  if (EFI_ERROR (BootCtrl->GetCurrentSlot (BootCtrl, &Slot))) {
    if (GblDbg != NULL) GblDbg->FatalError (GblDbg, NULL, GblEfiDebugErrorTagPartition);
    return EFI_NOT_FOUND;
  }

  /* Build priority-ordered boot candidate list (active slot first, then bootable alternates) */
  if (EFI_ERROR (BootCtrl->GetSlotCount (BootCtrl, &SlotCount)) || SlotCount == 0 || SlotCount > 4U) {
    SlotCount = 1U;
  }
  CandSlots[0] = Slot;
  CandIdx[0]   = (Slot.Suffix == (UINT32)'b') ? 1U : 0U;
  NumCands     = 1U;
  for (c = 0; c < SlotCount && NumCands < 4U; c++) {
    GBL_EFI_SLOT_INFO Alt;
    ZeroMem (&Alt, sizeof (Alt));
    if (EFI_ERROR (BootCtrl->GetSlotInfo (BootCtrl, c, &Alt))) continue;
    if (Alt.Suffix == Slot.Suffix) continue;
    if (Alt.UnbootableReason != 0U) continue;
    CandSlots[NumCands] = Alt;
    CandIdx[NumCands]   = c;
    NumCands++;
  }

  if (EFI_ERROR (BootMem->GetBootBuffer (BootMem, GblEfiBootBufferTypeKernel, &KernelCap, &KernelBuf)) ||
      EFI_ERROR (BootMem->GetBootBuffer (BootMem, GblEfiBootBufferTypeRamdisk, &RamdiskCap, &RamdiskBuf)) ||
      EFI_ERROR (BootMem->GetBootBuffer (BootMem, GblEfiBootBufferTypeFdt, &FdtCap, &FdtBuf))) {
    return EFI_OUT_OF_RESOURCES;
  }

  GblLog ("[%4lums] Buffers: kernel=0x%lx(%uM) ramdisk=0x%lx(%uM) fdt=0x%lx(%uM)",
          (UINT64)(NowMs () - TStart),
          (UINT64)(UINTN)KernelBuf, (UINT32)(KernelCap >> 20),
          (UINT64)(UINTN)RamdiskBuf, (UINT32)(RamdiskCap >> 20),
          (UINT64)(UINTN)FdtBuf, (UINT32)(FdtCap >> 20));

  for (c = 0; c < NumCands; c++) {
    Slot   = CandSlots[c];
    SlotCh = (CHAR8)Slot.Suffix;
    if (c > 0) {
      GblLog ("[%4lums] Falling back to alternate slot _%c...", (UINT64)(NowMs () - TStart), SlotCh);
      (VOID)BootCtrl->SetActiveSlot (BootCtrl, CandIdx[c]);
    }
    GblLog ("[%4lums] Active slot: _%c (pri=%u tries=%u ok=%u, recovery=%u)",
            (UINT64)(NowMs () - TStart), SlotCh, Slot.Priority, Slot.RemainingTries,
            Slot.Successful, IsRecovery ? 1U : 0U);

    Status = GblLoadAndroidImages (BootMem, SlotCh, IsRecovery, KernelBuf, KernelCap, RamdiskBuf, RamdiskCap, &Images);
    if (EFI_ERROR (Status)) {
      GblLog ("WARN: slot _%c image load failed (%r)", SlotCh, Status);
      continue;
    }

    Status = GblVerifySlotAvb (Avb, BootMem, SlotCh, &AvbColor);
    if (EFI_ERROR (Status) || AvbColor == GBL_EFI_AVB_BOOT_COLOR_RED) {
      GblLog ("WARN: slot _%c AVB failed (%r, color=0x%lx)", SlotCh, Status, (UINT64)AvbColor);
      if (Images.VendorDtb != NULL) FreeAlignedPages (Images.VendorDtb, EFI_SIZE_TO_PAGES (Images.VendorDtbSize));
      if (Images.VendorBootConfig != NULL) FreePool (Images.VendorBootConfig);
      continue;
    }

    BootedSlotOk = TRUE;
    break;
  }

  if (!BootedSlotOk) {
    Print (L"ERROR: all bootable slots failed\r\n");
    if (GblDbg != NULL) GblDbg->FatalError (GblDbg, NULL, GblEfiDebugErrorTagBootError);
    return EFI_LOAD_ERROR;
  }

  /* Select device tree from vendor_boot (if present) and run firmware EFI_DT_FIXUP_PROTOCOL */
  if (Images.VendorDtb != NULL && Images.VendorDtbSize >= 40U && FdtCheckHeader (Images.VendorDtb) == 0) {
    GBL_EFI_VERIFIED_DEVICE_TREE DtEntry;
    ZeroMem (&DtEntry, sizeof (DtEntry));
    DtEntry.Metadata.Source = GblEfiDeviceTreeSourceVendorBoot;
    DtEntry.Metadata.Type   = GblEfiDeviceTreeTypeDeviceTree;
    DtEntry.DeviceTree      = Images.VendorDtb;
    OsCfg->SelectDeviceTrees (OsCfg, 1U, &DtEntry);
    if (DtEntry.Selected) {
      UINT32 Sz = FdtTotalSize (DtEntry.DeviceTree);
      if (Sz > 0 && Sz <= FdtCap) {
        CopyMem (FdtBuf, DtEntry.DeviceTree, Sz);
        FdtSize = Sz;
      }
    }
    FreeAlignedPages (Images.VendorDtb, EFI_SIZE_TO_PAGES (Images.VendorDtbSize));
  }

  if (DtFixup != NULL) {
    UINTN FixupSz = FdtCap;
    Status = DtFixup->Fixup (DtFixup, FdtBuf, &FixupSz, 7U);
    if (!EFI_ERROR (Status)) FdtSize = FixupSz;
  }
  if (FdtSize == 0 || FdtCheckHeader (FdtBuf) != 0) {
    Print (L"ERROR: no valid FDT available\r\n");
    return EFI_NOT_FOUND;
  }

  /* Assemble base bootconfig (vendor_boot + slot_suffix + force_normal_boot) and run FixupBootConfig */
  BaseBc = AllocateZeroPool (Images.VendorBootConfigSize + 256U);
  if (BaseBc != NULL) {
    if (Images.VendorBootConfig != NULL && Images.VendorBootConfigSize > 0) {
      CopyMem (BaseBc, Images.VendorBootConfig, Images.VendorBootConfigSize);
      BaseBcLen = Images.VendorBootConfigSize;
    }
    BaseBcLen += AsciiSPrint (BaseBc + BaseBcLen, 256U,
                              "\nandroidboot.slot_suffix=_%c\nandroidboot.force_normal_boot=%u\n",
                              SlotCh, IsRecovery ? 0U : 1U);
  }
  if (Images.VendorBootConfig != NULL) FreePool (Images.VendorBootConfig);

  BcLen  = RamdiskCap - Images.RamdiskSize - 32U;
  Status = OsCfg->FixupBootConfig (OsCfg, BaseBcLen, BaseBc, &BcLen, (CHAR8 *)RamdiskBuf + Images.RamdiskSize);
  if (BaseBc != NULL) FreePool (BaseBc);
  if (EFI_ERROR (Status)) return Status;

  if (BcLen > 0) {
    UINT8 *BcStart = (UINT8 *)RamdiskBuf + Images.RamdiskSize;
    Pad = (4U - (BcLen & 3U)) & 3U;
    if (Pad > 0) ZeroMem (BcStart + BcLen, Pad);
    BcLen += Pad;
    for (i = 0; i < BcLen; i++) BcSum += BcStart[i];
    WriteLe32 (BcStart + BcLen, (UINT32)BcLen);
    WriteLe32 (BcStart + BcLen + 4U, BcSum);
    CopyMem (BcStart + BcLen + 8U, BOOTCONFIG_MAGIC, BOOTCONFIG_MAGIC_LEN);
    Images.RamdiskSize += BcLen + 20U;
  }

  if (!FdtPatchChosen (FdtBuf, FdtCap,
                       (UINT64)(UINTN)RamdiskBuf,
                       (UINT64)(UINTN)RamdiskBuf + Images.RamdiskSize,
                       &RngSeeded)) {
    return EFI_DEVICE_ERROR;
  }
  FdtSize = FdtTotalSize (FdtBuf);

  GblLog ("[%4lums] FDT ready (%uB, rng=%u), bootconfig=%uB, total ramdisk=%uB",
          (UINT64)(NowMs () - TStart), (UINT32)FdtSize, RngSeeded ? 1U : 0U,
          (UINT32)BcLen, (UINT32)Images.RamdiskSize);

  BootMem->SyncPartitionBuffer (BootMem, TRUE);
  gBS->SetWatchdogTimer (0, 0, 0, NULL);

  ZeroMem (&LoadedOs, sizeof (LoadedOs));
  LoadedOs.Kernel         = (EFI_PHYSICAL_ADDRESS)(UINTN)KernelBuf;
  LoadedOs.KernelSize     = Images.KernelSize;
  LoadedOs.Ramdisk        = (EFI_PHYSICAL_ADDRESS)(UINTN)RamdiskBuf;
  LoadedOs.RamdiskSize    = Images.RamdiskSize;
  LoadedOs.DeviceTree     = (EFI_PHYSICAL_ADDRESS)(UINTN)FdtBuf;
  LoadedOs.DeviceTreeSize = FdtSize;
  GblLog ("Booting kernel @ 0x%lx (%uB), ramdisk @ 0x%lx (%uB), fdt @ 0x%lx (%uB) [%lums]",
          (UINT64)LoadedOs.Kernel, (UINT32)LoadedOs.KernelSize,
          (UINT64)LoadedOs.Ramdisk, (UINT32)LoadedOs.RamdiskSize,
          (UINT64)LoadedOs.DeviceTree, (UINT32)LoadedOs.DeviceTreeSize,
          (UINT64)(NowMs () - TStart));
  BootCtrl->HandleLoadedOs (BootCtrl, &LoadedOs);

  Status = ShutdownBootServices (ImageHandle);
  if (EFI_ERROR (Status)) return Status;

  ArmDisableInterrupts ();
  ArmDisableAsynchronousAbort ();
  WriteBackInvalidateDataCacheRange (KernelBuf, KernelCap);
  WriteBackInvalidateDataCacheRange (RamdiskBuf, Images.RamdiskSize);
  WriteBackInvalidateDataCacheRange (FdtBuf, FdtSize);
  WriteBackDataCacheRange ((VOID *)(UINTN)JumpToLinuxArm64, 4096U);
  ArmInvalidateInstructionCache ();
  ArmDataSynchronizationBarrier ();

  JumpToLinuxArm64 ((UINT64)(UINTN)KernelBuf, (UINT64)(UINTN)FdtBuf);
  return EFI_SUCCESS;
}
