/*
 * Read-only trailing boot image loader for noavb-houji14 Stage 2.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/LinuxLoaderLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PartitionTableUpdate.h>
#include <Library/PrintLib.h>
#include <Library/TrailingBoot.h>
#include <Library/UefiBootServicesTableLib.h>

#include "BootImage.h"

#define TRAILING_BOOT_IO_CHUNK_SIZE  (4U * 1024U * 1024U)

STATIC BOOLEAN
SafeAlignUpU64 (
  IN  UINT64 Value,
  IN  UINT64 Align,
  OUT UINT64 *OutAligned
  )
{
  UINT64 Rem;

  if ((Align == 0) || (OutAligned == NULL)) {
    return FALSE;
  }
  Rem = Value % Align;
  if (Rem == 0) {
    *OutAligned = Value;
    return TRUE;
  }
  if (Value > (MAX_UINT64 - (Align - Rem))) {
    return FALSE;
  }
  *OutAligned = Value + (Align - Rem);
  return TRUE;
}

STATIC EFI_STATUS
LocateGptPartitionBlkIo (
  IN  CONST CHAR16          *PartitionName,
  OUT EFI_BLOCK_IO_PROTOCOL **OutBlkIo
  )
{
  EFI_STATUS        Status;
  PartiSelectFilter HandleFilter;
  HandleInfo        HandleInfoList[2];
  UINT32            MaxHandles;
  UINT32            BlkIOAttrib;

  if ((PartitionName == NULL) || (PartitionName[0] == L'\0') || (OutBlkIo == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  *OutBlkIo = NULL;

  BlkIOAttrib = BLK_IO_SEL_MEDIA_TYPE_NON_REMOVABLE |
                BLK_IO_SEL_PARTITIONED_GPT |
                BLK_IO_SEL_MATCH_PARTITION_LABEL;
  ZeroMem (&HandleFilter, sizeof (HandleFilter));
  HandleFilter.PartitionLabel = (CHAR16 *)PartitionName;
  MaxHandles = ARRAY_SIZE (HandleInfoList);

  Status = GetBlkIOHandles (BlkIOAttrib, &HandleFilter, HandleInfoList, &MaxHandles);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (MaxHandles == 0) {
    return EFI_NOT_FOUND;
  }
  if (MaxHandles != 1) {
    return EFI_LOAD_ERROR;
  }
  if ((HandleInfoList[0].BlkIo == NULL) ||
      (HandleInfoList[0].BlkIo->Media == NULL) ||
      (HandleInfoList[0].BlkIo->Media->BlockSize == 0)) {
    return EFI_VOLUME_CORRUPTED;
  }

  *OutBlkIo = HandleInfoList[0].BlkIo;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
ReadBlocksInChunks (
  IN  EFI_BLOCK_IO_PROTOCOL *BlkIo,
  IN  UINT64                ByteOffset,
  OUT VOID                  *Buffer,
  IN  UINT64                ByteSize
  )
{
  EFI_STATUS Status = EFI_SUCCESS;
  UINT32     BlockSize;
  EFI_LBA    CurLba;
  UINT64     Remaining;
  UINT8      *Ptr;

  if ((BlkIo == NULL) || (Buffer == NULL) || (BlkIo->Media == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  BlockSize = BlkIo->Media->BlockSize;
  if ((BlockSize == 0) || ((ByteOffset % BlockSize) != 0) ||
      ((ByteSize % BlockSize) != 0)) {
    return EFI_INVALID_PARAMETER;
  }

  CurLba = ByteOffset / BlockSize;
  Remaining = ByteSize;
  Ptr = (UINT8 *)Buffer;

  while (Remaining > 0) {
    UINTN Chunk = (Remaining > TRAILING_BOOT_IO_CHUNK_SIZE)
                      ? TRAILING_BOOT_IO_CHUNK_SIZE
                      : (UINTN)Remaining;

    Chunk = (Chunk / BlockSize) * BlockSize;
    if (Chunk == 0) {
      Chunk = BlockSize;
    }

    Status = BlkIo->ReadBlocks (BlkIo, BlkIo->Media->MediaId, CurLba, Chunk, Ptr);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    CurLba += Chunk / BlockSize;
    Ptr += Chunk;
    Remaining -= Chunk;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
ResolveBootPartitionForSlot (
  IN  CONST CHAR16 *SlotSuffix OPTIONAL,
  OUT CHAR16       *BootPartName,
  IN  UINTN        BootPartNameMaxChars
  )
{
  CONST CHAR16 *EffectiveSuffix = SlotSuffix;

  if ((BootPartName == NULL) || (BootPartNameMaxChars < 8)) {
    return EFI_INVALID_PARAMETER;
  }

  if (!PartitionHasMultiSlot ((CONST CHAR16 *)L"boot")) {
    return StrCpyS (BootPartName, BootPartNameMaxChars, L"boot");
  }

  if ((EffectiveSuffix == NULL) || (EffectiveSuffix[0] == L'\0')) {
    Slot CurSlot = GetCurrentSlotSuffix ();
    if (CurSlot.Suffix[0] == L'\0') {
      return EFI_NOT_FOUND;
    }
    UnicodeSPrint (BootPartName, BootPartNameMaxChars * sizeof (CHAR16),
                   L"boot%s", CurSlot.Suffix);
    return EFI_SUCCESS;
  }

  if (EffectiveSuffix[0] == L'_') {
    UnicodeSPrint (BootPartName, BootPartNameMaxChars * sizeof (CHAR16),
                   L"boot%s", EffectiveSuffix);
  } else {
    UnicodeSPrint (BootPartName, BootPartNameMaxChars * sizeof (CHAR16),
                   L"boot_%s", EffectiveSuffix);
  }
  return EFI_SUCCESS;
}

EFI_STATUS
ReadTrailingBootMeta (
  IN  CONST CHAR16            *BootPartitionName,
  OUT NOAVB_TRAILING_BOOT_META *OutMeta
  )
{
  EFI_STATUS              Status;
  EFI_BLOCK_IO_PROTOCOL   *BlkIo = NULL;
  UINT32                  BlockSize;
  UINT64                  PartitionSize;
  UINT8                   *Buf;
  NOAVB_TRAILING_BOOT_META Meta;
  UINT32                  CalcCrc = 0;
  UINT64                  AlignedSize = 0;

  if ((BootPartitionName == NULL) || (OutMeta == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (OutMeta, sizeof (*OutMeta));

  Status = LocateGptPartitionBlkIo (BootPartitionName, &BlkIo);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  BlockSize = BlkIo->Media->BlockSize;
  PartitionSize = GetPartitionSize (BlkIo);
  if (((NOAVB_BOOT_META_OFFSET % BlockSize) != 0) ||
      (PartitionSize <= NOAVB_BOOT_PAYLOAD_OFFSET) ||
      (sizeof (NOAVB_TRAILING_BOOT_META) > BlockSize)) {
    return EFI_UNSUPPORTED;
  }

  Buf = AllocateZeroPool (BlockSize);
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = ReadBlocksInChunks (BlkIo, NOAVB_BOOT_META_OFFSET, Buf, BlockSize);
  if (EFI_ERROR (Status)) {
    FreePool (Buf);
    return Status;
  }

  CopyMem (&Meta, Buf, sizeof (Meta));
  FreePool (Buf);

  if (Meta.Magic != NOAVB_TRAILING_BOOT_MAGIC) {
    return EFI_NOT_FOUND;
  }

  if ((Meta.Version != NOAVB_TRAILING_BOOT_VERSION) ||
      (Meta.HeaderSize != sizeof (Meta))) {
    return EFI_CRC_ERROR;
  }

  Status = gBS->CalculateCrc32 (&Meta, OFFSET_OF (NOAVB_TRAILING_BOOT_META, MetaCrc32),
                                &CalcCrc);
  if (EFI_ERROR (Status) || (CalcCrc != Meta.MetaCrc32)) {
    DEBUG ((EFI_D_ERROR,
            "TrailingBoot meta CRC mismatch on %s (got 0x%08x, exp 0x%08x)\n",
            BootPartitionName, CalcCrc, Meta.MetaCrc32));
    return EFI_CRC_ERROR;
  }

  if ((Meta.PayloadOffset != NOAVB_BOOT_PAYLOAD_OFFSET) ||
      ((Meta.PayloadOffset % BlockSize) != 0) ||
      (Meta.PayloadSize < BOOT_IMG_MAX_PAGE_SIZE) ||
      (Meta.PayloadSize > MAX_UINT32) ||
      !SafeAlignUpU64 (Meta.PayloadSize, BlockSize, &AlignedSize) ||
      (AlignedSize > (PartitionSize - Meta.PayloadOffset))) {
    DEBUG ((EFI_D_ERROR,
            "TrailingBoot meta out of bounds on %s (off=0x%lx sz=0x%lx part=0x%lx)\n",
            BootPartitionName, Meta.PayloadOffset, Meta.PayloadSize, PartitionSize));
    return EFI_CRC_ERROR;
  }

  CopyMem (OutMeta, &Meta, sizeof (Meta));
  return EFI_SUCCESS;
}

EFI_STATUS
LoadTrailingBootImage (
  IN  CONST CHAR16            *BootPartitionName,
  OUT VOID                    **OutImageBuffer,
  OUT UINT32                  *OutImageSize,
  OUT NOAVB_TRAILING_BOOT_META *OutMeta OPTIONAL
  )
{
  EFI_STATUS              Status;
  EFI_BLOCK_IO_PROTOCOL   *BlkIo = NULL;
  NOAVB_TRAILING_BOOT_META Meta;
  UINT32                  BlockSize;
  UINT64                  ReadBytes = 0;
  UINTN                   AllocPages;
  VOID                    *Buf = NULL;
  UINT32                  CalcCrc = 0;
  boot_img_hdr            *Hdr0;
  boot_img_hdr_v3         *Hdr3;

  if ((BootPartitionName == NULL) || (OutImageBuffer == NULL) ||
      (OutImageSize == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  *OutImageBuffer = NULL;
  *OutImageSize = 0;

  Status = ReadTrailingBootMeta (BootPartitionName, &Meta);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = LocateGptPartitionBlkIo (BootPartitionName, &BlkIo);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  BlockSize = BlkIo->Media->BlockSize;
  if (!SafeAlignUpU64 (Meta.PayloadSize, BlockSize, &ReadBytes) ||
      (ReadBytes > MAX_UINTN)) {
    return EFI_BAD_BUFFER_SIZE;
  }

  AllocPages = EFI_SIZE_TO_PAGES ((UINTN)ReadBytes);
  Buf = AllocatePages (AllocPages);
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = ReadBlocksInChunks (BlkIo, Meta.PayloadOffset, Buf, ReadBytes);
  if (EFI_ERROR (Status)) {
    FreePages (Buf, AllocPages);
    return Status;
  }

  Status = gBS->CalculateCrc32 (Buf, (UINTN)Meta.PayloadSize, &CalcCrc);
  if (EFI_ERROR (Status) || (CalcCrc != Meta.PayloadCrc32)) {
    DEBUG ((EFI_D_ERROR,
            "TrailingBoot payload CRC mismatch on %s (got 0x%08x, exp 0x%08x)\n",
            BootPartitionName, CalcCrc, Meta.PayloadCrc32));
    FreePages (Buf, AllocPages);
    return EFI_CRC_ERROR;
  }

  if (CompareMem (Buf, BOOT_MAGIC, BOOT_MAGIC_SIZE) != 0) {
    FreePages (Buf, AllocPages);
    return EFI_COMPROMISED_DATA;
  }

  Hdr0 = (boot_img_hdr *)Buf;
  Hdr3 = (boot_img_hdr_v3 *)Buf;
  if (Hdr0->header_version <= BOOT_HEADER_VERSION_TWO) {
    Hdr0->cmdline[BOOT_ARGS_SIZE - 1] = '\0';
  } else {
    Hdr3->cmdline[BOOT_ARGS_SIZE + BOOT_EXTRA_ARGS_SIZE - 1] = '\0';
  }

  *OutImageBuffer = Buf;
  *OutImageSize = (UINT32)Meta.PayloadSize;
  if (OutMeta != NULL) {
    CopyMem (OutMeta, &Meta, sizeof (Meta));
  }
  return EFI_SUCCESS;
}
