/** @file
  GPT partition lookup and AVB0 block reader backed by EDK2 PartitionDxe
  (EFI_PARTITION_INFO_PROTOCOL + partition-scoped EFI_BLOCK_IO_PROTOCOL).

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"

GPT_PART_INFO gBootParts[2];
GPT_PART_INFO gInitBootParts[2];
GPT_PART_INFO gVbmetaParts[2];
GPT_PART_INFO gVbmetaSysParts[2];
GPT_PART_INFO gMiscPart;
UINT8         gActiveSlot   = 0U;
UINT8         gBootSlot     = 0U;
UINT32        gBootOsVer[2] = { 0, 0 };
UINT32        gBootOsSpl[2] = { 0, 0 };

STATIC BOOLEAN mGptScanned = FALSE;

STATIC VOID
RecordPartition (
  OUT GPT_PART_INFO             *Dst,
  IN  EFI_BLOCK_IO_PROTOCOL     *BlkIo,
  IN  CONST EFI_PARTITION_ENTRY *Gpt
  )
{
  UINT32 BlkSz = (BlkIo->Media->BlockSize >= 512U && BlkIo->Media->BlockSize <= 4096U)
                   ? BlkIo->Media->BlockSize : 4096U;
  Dst->BlkIo     = BlkIo;
  Dst->BlkSize   = BlkSz;
  Dst->Attrs     = Gpt->Attributes;
  Dst->SizeBytes = (BlkIo->Media->LastBlock + 1ULL) * (UINT64)BlkSz;
  Dst->Valid     = TRUE;
}

STATIC BOOLEAN
IsUfsLun0OrLun4 (
  IN EFI_HANDLE Handle
  )
{
  EFI_DEVICE_PATH_PROTOCOL *Dp = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiDevicePathProtocolGuid, (VOID **)&Dp)) || Dp == NULL) {
    return FALSE;
  }
  while (!IsDevicePathEnd (Dp)) {
    if (DevicePathType (Dp) == HARDWARE_DEVICE_PATH && DevicePathSubType (Dp) == HW_VENDOR_DP) {
      CONST EFI_GUID *G = &((VENDOR_DEVICE_PATH *)Dp)->Guid;
      if (CompareGuid (G, &gEfiUfsLU0Guid) || CompareGuid (G, &gEfiUfsLU4Guid)) {
        return TRUE;
      }
    }
    Dp = NextDevicePathNode (Dp);
  }
  return FALSE;
}

EFI_STATUS
EnsureGptScanned (
  VOID
  )
{
  EFI_HANDLE *Handles = NULL;
  UINTN       Count = 0, i;
  UINT32      Pri[2];

  if (mGptScanned) return (gBootParts[0].Valid || gBootParts[1].Valid) ? EFI_SUCCESS : EFI_NOT_FOUND;
  mGptScanned = TRUE;
  ZeroMem (gBootParts, sizeof (gBootParts));
  ZeroMem (gInitBootParts, sizeof (gInitBootParts));
  ZeroMem (gVbmetaParts, sizeof (gVbmetaParts));
  ZeroMem (gVbmetaSysParts, sizeof (gVbmetaSysParts));
  ZeroMem (&gMiscPart, sizeof (gMiscPart));

  /* Bind DiskIoDxe + PartitionDxe ONLY to UFS LUN0 and LUN4 (never touch Boot LUN1/2 or LUN3/5) */
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles)) &&
      Handles != NULL) {
    for (i = 0; i < Count; i++) {
      EFI_BLOCK_IO_PROTOCOL *BlkIo = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&BlkIo)) &&
          BlkIo != NULL && BlkIo->Media != NULL && !BlkIo->Media->LogicalPartition &&
          IsUfsLun0OrLun4 (Handles[i])) {
        gBS->ConnectController (Handles[i], NULL, NULL, FALSE);
      }
    }
    FreePool (Handles);
    Handles = NULL;
  }

  /* Enumerate GPT partitions installed by EDK2 PartitionDxe */
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles)) ||
      Handles == NULL) {
    return EFI_NOT_FOUND;
  }

  for (i = 0; i < Count; i++) {
    EFI_PARTITION_INFO_PROTOCOL *PartInfo = NULL;
    EFI_BLOCK_IO_PROTOCOL       *BlkIo    = NULL;
    CONST CHAR16                *Name;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&PartInfo)) ||
        PartInfo == NULL || PartInfo->Type != PARTITION_TYPE_GPT) {
      continue;
    }
    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&BlkIo)) ||
        BlkIo == NULL || BlkIo->Media == NULL) {
      continue;
    }

    Name = PartInfo->Info.Gpt.PartitionName;
    if (StrCmp (Name, L"boot_a") == 0) {
      RecordPartition (&gBootParts[0], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"boot_b") == 0) {
      RecordPartition (&gBootParts[1], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"init_boot_a") == 0) {
      RecordPartition (&gInitBootParts[0], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"init_boot_b") == 0) {
      RecordPartition (&gInitBootParts[1], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"xbmeta_a") == 0) {
      RecordPartition (&gVbmetaParts[0], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"vbmeta_a") == 0 && !gVbmetaParts[0].Valid) {
      RecordPartition (&gVbmetaParts[0], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"xbmeta_b") == 0) {
      RecordPartition (&gVbmetaParts[1], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"vbmeta_b") == 0 && !gVbmetaParts[1].Valid) {
      RecordPartition (&gVbmetaParts[1], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"vbmeta_system_a") == 0) {
      RecordPartition (&gVbmetaSysParts[0], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"vbmeta_system_b") == 0) {
      RecordPartition (&gVbmetaSysParts[1], BlkIo, &PartInfo->Info.Gpt);
    } else if (StrCmp (Name, L"misc") == 0) {
      RecordPartition (&gMiscPart, BlkIo, &PartInfo->Info.Gpt);
    }
  }
  FreePool (Handles);

  Pri[0] = (UINT32)((gBootParts[0].Attrs >> 48) & 0x3ULL);
  Pri[1] = (UINT32)((gBootParts[1].Attrs >> 48) & 0x3ULL);
  if (gBootParts[1].Valid && (((gBootParts[1].Attrs >> 50) & 1ULL) != 0ULL)) {
    gActiveSlot = 1U;
  } else if (gBootParts[0].Valid && (((gBootParts[0].Attrs >> 50) & 1ULL) != 0ULL)) {
    gActiveSlot = 0U;
  } else {
    gActiveSlot = (Pri[1] > Pri[0]) ? 1U : 0U;
  }
  gBootSlot = gActiveSlot;

  DEBUG ((DEBUG_WARN, "GblPlatform: PartitionDxe active=_%c (boot=%u/%u vbmeta=%u vbmeta_sys=%u misc=%u)\n",
          gActiveSlot ? 'b' : 'a', gBootParts[0].Valid, gBootParts[1].Valid,
          gVbmetaParts[gActiveSlot].Valid, gVbmetaSysParts[gActiveSlot].Valid, gMiscPart.Valid));
  return (gBootParts[0].Valid || gBootParts[1].Valid) ? EFI_SUCCESS : EFI_NOT_FOUND;
}

EFI_STATUS
ReadAvb0Block (
  IN  CONST GPT_PART_INFO *Part,
  OUT UINT8              **OutBuf,
  OUT UINTN               *OutLen
  )
{
  UINT8  *FirstBlk, *Buf;
  UINT64  AuthSz, AuxSz, TotalSz;
  UINTN   ReadSz;

  *OutBuf = NULL;
  *OutLen = 0;
  if (Part == NULL || !Part->Valid || Part->BlkIo == NULL) return EFI_NOT_FOUND;

  FirstBlk = AllocatePool (Part->BlkSize);
  if (FirstBlk == NULL) return EFI_OUT_OF_RESOURCES;
  if (EFI_ERROR (Part->BlkIo->ReadBlocks (Part->BlkIo, Part->BlkIo->Media->MediaId, 0ULL, Part->BlkSize, FirstBlk)) ||
      CompareMem (FirstBlk, "AVB0", 4) != 0) {
    FreePool (FirstBlk);
    return EFI_NOT_FOUND;
  }
  AuthSz  = ReadBe64 (FirstBlk + 12);
  AuxSz   = ReadBe64 (FirstBlk + 20);
  TotalSz = 256ULL + AuthSz + AuxSz;
  FreePool (FirstBlk);

  if (TotalSz < 256ULL || TotalSz > 256ULL * 1024ULL) return EFI_VOLUME_CORRUPTED;
  ReadSz = (UINTN)((TotalSz + Part->BlkSize - 1ULL) & ~((UINT64)Part->BlkSize - 1ULL));
  Buf    = AllocatePool (ReadSz);
  if (Buf == NULL) return EFI_OUT_OF_RESOURCES;
  if (EFI_ERROR (Part->BlkIo->ReadBlocks (Part->BlkIo, Part->BlkIo->Media->MediaId, 0ULL, ReadSz, Buf))) {
    FreePool (Buf);
    return EFI_DEVICE_ERROR;
  }
  *OutBuf = Buf;
  *OutLen = (UINTN)TotalSz;
  return EFI_SUCCESS;
}

BOOLEAN
FindGptPartitionByName (
  IN  CONST CHAR8   *AsciiName,
  OUT GPT_PART_INFO *Out
  )
{
  EFI_HANDLE *Handles = NULL;
  UINTN       Count = 0, i;
  CHAR16      Target[64];

  if (AsciiName == NULL || Out == NULL) return FALSE;
  ZeroMem (Out, sizeof (*Out));
  EnsureGptScanned ();
  AsciiStrToUnicodeStrS (AsciiName, Target, ARRAY_SIZE (Target));

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles)) ||
      Handles == NULL) {
    return FALSE;
  }
  for (i = 0; i < Count; i++) {
    EFI_PARTITION_INFO_PROTOCOL *PartInfo = NULL;
    EFI_BLOCK_IO_PROTOCOL       *BlkIo    = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&PartInfo)) ||
        PartInfo == NULL || PartInfo->Type != PARTITION_TYPE_GPT) {
      continue;
    }
    if (StrCmp (PartInfo->Info.Gpt.PartitionName, Target) != 0) continue;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&BlkIo)) &&
        BlkIo != NULL && BlkIo->Media != NULL) {
      RecordPartition (Out, BlkIo, &PartInfo->Info.Gpt);
      FreePool (Handles);
      return TRUE;
    }
  }
  FreePool (Handles);
  return FALSE;
}

STATIC EFI_STATUS
ReadAvb0AtOffset (
  IN  CONST GPT_PART_INFO *Part,
  IN  UINT64               AbsOff,
  IN  UINT64               MaxVbmSize,
  OUT UINT8              **OutBuf,
  OUT UINTN               *OutLen
  )
{
  UINT64 ReadStart, Shift, Need, AuthSz, AuxSz, TotalSz;
  UINT8 *Raw, *Out;

  *OutBuf = NULL;
  *OutLen = 0;
  if (Part == NULL || !Part->Valid || Part->BlkIo == NULL || MaxVbmSize < 256ULL || MaxVbmSize > 256ULL * 1024ULL) {
    return EFI_INVALID_PARAMETER;
  }
  ReadStart = (AbsOff / Part->BlkSize) * Part->BlkSize;
  Shift     = AbsOff - ReadStart;
  Need      = ((Shift + MaxVbmSize + Part->BlkSize - 1ULL) / Part->BlkSize) * Part->BlkSize;
  if (ReadStart + Need > Part->SizeBytes || Need > 256ULL * 1024ULL + Part->BlkSize) {
    return EFI_BAD_BUFFER_SIZE;
  }
  Raw = AllocatePool ((UINTN)Need);
  if (Raw == NULL) return EFI_OUT_OF_RESOURCES;
  if (EFI_ERROR (Part->BlkIo->ReadBlocks (Part->BlkIo, Part->BlkIo->Media->MediaId,
                                          ReadStart / Part->BlkSize, (UINTN)Need, Raw)) ||
      CompareMem (Raw + Shift, "AVB0", 4) != 0) {
    FreePool (Raw);
    return EFI_NOT_FOUND;
  }
  AuthSz  = ReadBe64 (Raw + Shift + 12);
  AuxSz   = ReadBe64 (Raw + Shift + 20);
  TotalSz = 256ULL + AuthSz + AuxSz;
  if (TotalSz < 256ULL || TotalSz > MaxVbmSize) {
    FreePool (Raw);
    return EFI_VOLUME_CORRUPTED;
  }
  Out = AllocatePool ((UINTN)TotalSz);
  if (Out == NULL) { FreePool (Raw); return EFI_OUT_OF_RESOURCES; }
  CopyMem (Out, Raw + Shift, (UINTN)TotalSz);
  FreePool (Raw);
  *OutBuf = Out;
  *OutLen = (UINTN)TotalSz;
  return EFI_SUCCESS;
}

EFI_STATUS
ReadAvb0BlockOrFooter (
  IN  CONST GPT_PART_INFO *Part,
  OUT UINT8              **OutBuf,
  OUT UINTN               *OutLen
  )
{
  EFI_STATUS Status;
  UINT8     *LastBlk;
  UINT64     LastLba, VbmOff, VbmSz;

  Status = ReadAvb0Block (Part, OutBuf, OutLen);
  if (!EFI_ERROR (Status)) return EFI_SUCCESS;
  if (Part == NULL || !Part->Valid || Part->BlkIo == NULL || Part->SizeBytes < Part->BlkSize) {
    return EFI_NOT_FOUND;
  }
  LastBlk = AllocatePool (Part->BlkSize);
  if (LastBlk == NULL) return EFI_OUT_OF_RESOURCES;
  LastLba = (Part->SizeBytes / Part->BlkSize) - 1ULL;
  if (EFI_ERROR (Part->BlkIo->ReadBlocks (Part->BlkIo, Part->BlkIo->Media->MediaId,
                                          LastLba, Part->BlkSize, LastBlk)) ||
      CompareMem (LastBlk + Part->BlkSize - 64U, "AVBf", 4) != 0) {
    FreePool (LastBlk);
    return EFI_NOT_FOUND;
  }
  VbmOff = ReadBe64 (LastBlk + Part->BlkSize - 64U + 20U);
  VbmSz  = ReadBe64 (LastBlk + Part->BlkSize - 64U + 28U);
  FreePool (LastBlk);
  return ReadAvb0AtOffset (Part, VbmOff, VbmSz, OutBuf, OutLen);
}

EFI_STATUS
ReadTrailingBootAvb0 (
  IN  UINT8    Slot,
  OUT UINT8  **OutBuf,
  OUT UINTN   *OutLen
  )
{
  CONST GPT_PART_INFO *Part;
  UINT8               *MetaBlk;
  PABT_META           *Meta;
  UINT64               VbmOff, VbmSz, AbsOff;

  *OutBuf = NULL;
  *OutLen = 0;
  EnsureGptScanned ();
  if (Slot >= 2U || !gBootParts[Slot].Valid || gBootParts[Slot].BlkIo == NULL) return EFI_NOT_FOUND;
  Part = &gBootParts[Slot];
  if (Part->SizeBytes < PABT_PAYLOAD_OFFSET + Part->BlkSize) return EFI_NOT_FOUND;

  MetaBlk = AllocatePool (Part->BlkSize);
  if (MetaBlk == NULL) return EFI_OUT_OF_RESOURCES;
  if (EFI_ERROR (Part->BlkIo->ReadBlocks (Part->BlkIo, Part->BlkIo->Media->MediaId,
                                          PABT_META_OFFSET / Part->BlkSize, Part->BlkSize, MetaBlk))) {
    FreePool (MetaBlk);
    return EFI_DEVICE_ERROR;
  }
  Meta = (PABT_META *)MetaBlk;
  if (Meta->Magic != PABT_MAGIC ||
      Meta->PayloadOffset < PABT_PAYLOAD_OFFSET ||
      Meta->PayloadSize < 4096ULL ||
      CompareMem (MetaBlk + 128U, "AVBf", 4) != 0) {
    FreePool (MetaBlk);
    return EFI_NOT_FOUND;
  }
  VbmOff = ReadBe64 (MetaBlk + 128U + 20U);
  VbmSz  = ReadBe64 (MetaBlk + 128U + 28U);
  AbsOff = Meta->PayloadOffset + VbmOff;
  FreePool (MetaBlk);
  if (VbmOff >= Meta->PayloadSize || VbmSz < 256ULL || VbmSz > Meta->PayloadSize - VbmOff) {
    return EFI_BAD_BUFFER_SIZE;
  }
  return ReadAvb0AtOffset (Part, AbsOff, VbmSz, OutBuf, OutLen);
}
