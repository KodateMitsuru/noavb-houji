/** @file
  Generic UEFI partition I/O for GblBootApp.
  Uses GBL_EFI_BOOT_MEMORY_PROTOCOL when firmware preloaded a partition,
  falling back to standard EDK2 EFI_PARTITION_INFO_PROTOCOL + EFI_BLOCK_IO_PROTOCOL.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblBootInternal.h"

STATIC EFI_STATUS
FindGptPartitionBlockIo (
  IN  CONST CHAR8            *PartName,
  OUT EFI_BLOCK_IO_PROTOCOL **OutBlkIo,
  OUT UINT64                 *OutPartBytes
  )
{
  EFI_HANDLE *Handles = NULL;
  UINTN       Count = 0, i;
  CHAR16      WideName[64];

  *OutBlkIo = NULL;
  if (OutPartBytes != NULL) *OutPartBytes = 0;
  AsciiStrToUnicodeStrS (PartName, WideName, ARRAY_SIZE (WideName));

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles)) ||
      Handles == NULL) {
    return EFI_NOT_FOUND;
  }

  for (i = 0; i < Count; i++) {
    EFI_PARTITION_INFO_PROTOCOL *Info  = NULL;
    EFI_BLOCK_IO_PROTOCOL       *BlkIo = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&Info)) ||
        Info == NULL || Info->Type != PARTITION_TYPE_GPT) {
      continue;
    }
    if (StrCmp (Info->Info.Gpt.PartitionName, WideName) != 0) continue;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiBlockIoProtocolGuid, (VOID **)&BlkIo)) &&
        BlkIo != NULL && BlkIo->Media != NULL) {
      *OutBlkIo = BlkIo;
      if (OutPartBytes != NULL) {
        *OutPartBytes = (BlkIo->Media->LastBlock + 1ULL) * (UINT64)BlkIo->Media->BlockSize;
      }
      FreePool (Handles);
      return EFI_SUCCESS;
    }
  }
  FreePool (Handles);
  return EFI_NOT_FOUND;
}

EFI_STATUS
GblReadPartitionSlice (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CONST CHAR8                  *PartName,
  IN  UINT64                        Offset,
  IN  UINTN                         ReadLen,
  OUT VOID                         *OutBuf,
  OUT UINTN                        *ActualLen OPTIONAL
  )
{
  EFI_STATUS             Status;
  VOID                  *PreAddr = NULL;
  UINTN                  PreSize = 0;
  UINT32                 PreFlag = 0;
  EFI_BLOCK_IO_PROTOCOL *BlkIo   = NULL;
  UINT64                 PartBytes = 0;
  UINT32                 BlkSz;
  UINT64                 StartLba, EndOffset;
  UINTN                  HeadOff, AlignedBytes;
  UINT8                 *Tmp;

  if (PartName == NULL || OutBuf == NULL || ReadLen == 0) return EFI_INVALID_PARAMETER;

  if (BootMem != NULL &&
      !EFI_ERROR (BootMem->GetPartitionBuffer (BootMem, PartName, &PreSize, &PreAddr, &PreFlag)) &&
      PreAddr != NULL && (PreFlag & GblEfiPartitionBufferFlagPreloaded) != 0U) {
    UINTN Avail;
    if (Offset >= PreSize) return EFI_END_OF_FILE;
    Avail = (UINTN)(PreSize - Offset);
    if (Avail > ReadLen) Avail = ReadLen;
    CopyMem (OutBuf, (CONST UINT8 *)PreAddr + Offset, Avail);
    if (ActualLen != NULL) *ActualLen = Avail;
    return EFI_SUCCESS;
  }

  Status = FindGptPartitionBlockIo (PartName, &BlkIo, &PartBytes);
  if (EFI_ERROR (Status)) return Status;
  if (Offset >= PartBytes) return EFI_END_OF_FILE;
  if (Offset + ReadLen > PartBytes) ReadLen = (UINTN)(PartBytes - Offset);

  BlkSz        = BlkIo->Media->BlockSize;
  StartLba     = DivU64x32 (Offset, BlkSz);
  HeadOff      = (UINTN)(Offset - MultU64x32 (StartLba, BlkSz));
  EndOffset    = AlignUp (Offset + ReadLen, BlkSz);
  AlignedBytes = (UINTN)(EndOffset - MultU64x32 (StartLba, BlkSz));

  if (HeadOff == 0 && AlignedBytes == ReadLen) {
    Status = BlkIo->ReadBlocks (BlkIo, BlkIo->Media->MediaId, StartLba, ReadLen, OutBuf);
    if (!EFI_ERROR (Status) && ActualLen != NULL) *ActualLen = ReadLen;
    return Status;
  }

  Tmp = AllocatePool (AlignedBytes);
  if (Tmp == NULL) return EFI_OUT_OF_RESOURCES;
  Status = BlkIo->ReadBlocks (BlkIo, BlkIo->Media->MediaId, StartLba, AlignedBytes, Tmp);
  if (!EFI_ERROR (Status)) {
    CopyMem (OutBuf, Tmp + HeadOff, ReadLen);
    if (ActualLen != NULL) *ActualLen = ReadLen;
  }
  FreePool (Tmp);
  return Status;
}

EFI_STATUS
GblLoadPartitionWholeOrPreloaded (
  IN  GBL_EFI_BOOT_MEMORY_PROTOCOL *BootMem,
  IN  CONST CHAR8                  *PartName,
  IN  UINTN                         MaxBytes,
  OUT VOID                        **OutBuf,
  OUT UINTN                        *OutSize,
  OUT BOOLEAN                      *MustFree
  )
{
  EFI_STATUS             Status;
  UINT32                 PreFlag = 0;
  EFI_BLOCK_IO_PROTOCOL *BlkIo   = NULL;
  UINT64                 PartBytes = 0;
  UINTN                  ReadLen;
  VOID                  *Buf;

  *OutBuf   = NULL;
  *OutSize  = 0;
  *MustFree = FALSE;

  if (BootMem != NULL &&
      !EFI_ERROR (BootMem->GetPartitionBuffer (BootMem, PartName, OutSize, OutBuf, &PreFlag)) &&
      *OutBuf != NULL && (PreFlag & GblEfiPartitionBufferFlagPreloaded) != 0U) {
    return EFI_SUCCESS;
  }

  Status = FindGptPartitionBlockIo (PartName, &BlkIo, &PartBytes);
  if (EFI_ERROR (Status)) return Status;
  ReadLen = (PartBytes > MaxBytes) ? MaxBytes : (UINTN)PartBytes;
  Buf     = AllocatePool (ReadLen);
  if (Buf == NULL) return EFI_OUT_OF_RESOURCES;
  Status = GblReadPartitionSlice (NULL, PartName, 0ULL, ReadLen, Buf, OutSize);
  if (EFI_ERROR (Status)) {
    FreePool (Buf);
    return Status;
  }
  *OutBuf   = Buf;
  *MustFree = TRUE;
  return EFI_SUCCESS;
}
