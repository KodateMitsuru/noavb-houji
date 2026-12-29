/** @file
  Platform firmware log persistence for Stage 2 GBL (houji / SM8650).

  GBL itself logs strictly via EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL (ConOut),
  which QcomGeniSerialPortLib captures into the UEFI RESV ring buffer.
  Before ExitBootServices (in HandleLoadedOs / FatalError), this module
  appends Stage 2's captured log directly into the trailing unused space of
  Stage 1's fixed-size 64 KiB \UefiLog0.txt inside the logfs FAT partition,
  preserving Xiaomi's native UefiLog0..4 rotation with zero stray files.

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include "GblPlatformInternal.h"
#include <Guid/FileInfo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Library/MemoryMapHelperLib.h>

#define MU_RING_LOG_MAGIC        0x474C554DU /* 'MULG' */
#define MU_RING_LOG_SEALED_MAGIC 0x444C534DU /* 'MSLD' */
#define MU_RING_LOG_CAPACITY     0xFFF0U
#define UEFI_LOG0_MAX_BYTES      65536U

typedef struct {
  UINT32 Magic;
  UINT32 WriteIdx;
  UINT32 TotalWritten;
  UINT32 Capacity;
  UINT8  Data[MU_RING_LOG_CAPACITY];
} MU_RING_LOG;

STATIC EFI_HANDLE
FindLogfsHandle (
  VOID
  )
{
  EFI_HANDLE *Handles = NULL;
  UINTN       Count = 0, i;

  EnsureGptScanned ();
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles)) ||
      Handles == NULL) {
    return NULL;
  }

  for (i = 0; i < Count; i++) {
    EFI_PARTITION_INFO_PROTOCOL *PartInfo = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&PartInfo)) &&
        PartInfo != NULL && PartInfo->Type == PARTITION_TYPE_GPT &&
        StrCmp (PartInfo->Info.Gpt.PartitionName, L"logfs") == 0) {
      EFI_HANDLE Found = Handles[i];
      FreePool (Handles);
      return Found;
    }
  }
  FreePool (Handles);
  return NULL;
}

VOID
FlushStage2LogToUefiLog0 (
  VOID
  )
{
  STATIC CONST CHAR8               Banner[] = "\r\n=== Stage2 (GBL) ===\r\n";
  ARM_MEMORY_REGION_DESCRIPTOR_EX  ResvRegion;
  CONST volatile MU_RING_LOG      *Ring;
  EFI_HANDLE                       LogfsHandle;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs = NULL;
  EFI_FILE_PROTOCOL               *Root = NULL, *File = NULL;
  EFI_FILE_INFO                   *Info = NULL;
  UINTN                            InfoSz = 0, FileSz, UsedLen, Avail, RingBytes, CopyLen, WriteSz;
  UINT8                           *FileBuf = NULL, *RingLin = NULL;
  UINT32                           WriteIdx, TotalWritten, Cap;
  EFI_STATUS                       Status;

  if (EFI_ERROR (LocateMemoryMapAreaByName ("UEFI RESV", &ResvRegion)) ||
      ResvRegion.Address == 0 || ResvRegion.Length < sizeof (MU_RING_LOG)) {
    return;
  }
  Ring = (CONST volatile MU_RING_LOG *)(UINTN)ResvRegion.Address;
  if ((Ring->Magic != MU_RING_LOG_MAGIC && Ring->Magic != MU_RING_LOG_SEALED_MAGIC) ||
      Ring->Capacity != MU_RING_LOG_CAPACITY || Ring->TotalWritten == 0) {
    return;
  }

  WriteIdx     = Ring->WriteIdx;
  TotalWritten = Ring->TotalWritten;
  Cap          = Ring->Capacity;
  RingBytes    = (TotalWritten < Cap) ? (UINTN)TotalWritten : (UINTN)Cap;
  if (WriteIdx >= Cap || RingBytes == 0) return;

  LogfsHandle = FindLogfsHandle ();
  if (LogfsHandle == NULL) return;

  /* Bind FatDxe ONLY to the logfs partition handle */
  gBS->ConnectController (LogfsHandle, NULL, NULL, FALSE);
  if (EFI_ERROR (gBS->HandleProtocol (LogfsHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
      Fs == NULL) {
    return;
  }
  if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || Root == NULL) return;

  Status = Root->Open (Root, &File, L"UefiLog0.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0ULL);
  if (EFI_ERROR (Status) || File == NULL) {
    Root->Close (Root);
    return;
  }

  Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSz, NULL);
  if (Status != EFI_BUFFER_TOO_SMALL || InfoSz == 0) goto Out;
  Info = AllocatePool (InfoSz);
  if (Info == NULL || EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &InfoSz, Info))) goto Out;

  FileSz = (UINTN)Info->FileSize;
  if (FileSz < 4096U || FileSz > UEFI_LOG0_MAX_BYTES) FileSz = UEFI_LOG0_MAX_BYTES;

  FileBuf = AllocateZeroPool (FileSz);
  RingLin = AllocatePool (RingBytes);
  if (FileBuf == NULL || RingLin == NULL) goto Out;

  WriteSz = FileSz;
  if (EFI_ERROR (File->Read (File, &WriteSz, FileBuf))) goto Out;

  /* Linearize Stage 2 ring log */
  if (TotalWritten < Cap) {
    CopyMem (RingLin, (CONST VOID *)(UINTN)Ring->Data, RingBytes);
  } else {
    UINTN Tail = (UINTN)Cap - (UINTN)WriteIdx;
    CopyMem (RingLin, (CONST VOID *)(UINTN)&Ring->Data[WriteIdx], Tail);
    if (WriteIdx > 0) CopyMem (RingLin + Tail, (CONST VOID *)(UINTN)Ring->Data, WriteIdx);
  }

  /* Find end of Stage 1 non-NUL text inside fixed-size UefiLog0.txt */
  UsedLen = WriteSz;
  while (UsedLen > 0 && FileBuf[UsedLen - 1U] == 0) UsedLen--;

  /* Avoid double-appending if already appended in this boot */
  if (UsedLen + sizeof (Banner) - 1U >= FileSz) goto Out;
  CopyMem (FileBuf + UsedLen, Banner, sizeof (Banner) - 1U);
  UsedLen += sizeof (Banner) - 1U;

  Avail   = FileSz - UsedLen;
  CopyLen = (RingBytes <= Avail) ? RingBytes : Avail;
  CopyMem (FileBuf + UsedLen, RingLin + (RingBytes - CopyLen), CopyLen);
  UsedLen += CopyLen;
  if (UsedLen < FileSz) ZeroMem (FileBuf + UsedLen, FileSz - UsedLen);

  if (!EFI_ERROR (File->SetPosition (File, 0ULL))) {
    WriteSz = FileSz;
    (VOID)File->Write (File, &WriteSz, FileBuf);
    (VOID)File->Flush (File);
  }

Out:
  if (RingLin != NULL) FreePool (RingLin);
  if (FileBuf != NULL) FreePool (FileBuf);
  if (Info != NULL)    FreePool (Info);
  if (File != NULL)    File->Close (File);
  if (Root != NULL)    Root->Close (Root);
}
