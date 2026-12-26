/*
 * Read-only trailing boot metadata & loader definitions for noavb-houji14.
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef __TRAILING_BOOT_H__
#define __TRAILING_BOOT_H__

#include <Uefi.h>

#define NOAVB_BOOT_RESERVED_SIZE     0x00800000ULL /* 8 MiB front slot */
#define NOAVB_BOOT_META_OFFSET       0x007FF000ULL /* Last 4 KiB block before trailing boot */
#define NOAVB_BOOT_PAYLOAD_OFFSET    0x00800000ULL /* Trailing Android/Linux boot offset */

#define NOAVB_TRAILING_BOOT_MAGIC    0x54424150U   /* on-disk 'PABT' little-endian ABI */
#define NOAVB_TRAILING_BOOT_VERSION  1U

#define NOAVB_TB_FLAG_AVB_STRIPPED   0x00000001U
#define NOAVB_TB_FLAG_ZERO_TRIMMED   0x00000002U
#define NOAVB_TB_FLAG_AVB_COMPACTED  0x00000004U
#define NOAVB_TB_FLAG_LOSSLESS_AVB   0x00000008U

#pragma pack (push, 1)
typedef struct {
  UINT32 Magic;
  UINT16 Version;
  UINT16 HeaderSize;
  UINT64 PayloadOffset;
  UINT64 PayloadSize;
  UINT32 HeaderVersion;
  UINT32 Flags;
  UINT32 PayloadCrc32;
  UINT64 OrigImageSize;
  UINT64 OrigVbmetaOffset;
  UINT64 OrigPartitionSize;
  UINT32 MetaCrc32;
} NOAVB_TRAILING_BOOT_META;
#pragma pack (pop)

STATIC_ASSERT (sizeof (NOAVB_TRAILING_BOOT_META) == 64,
               "NOAVB_TRAILING_BOOT_META size mismatch");

EFI_STATUS
ResolveBootPartitionForSlot (
  IN  CONST CHAR16 *SlotSuffix OPTIONAL,
  OUT CHAR16       *BootPartName,
  IN  UINTN        BootPartNameMaxChars
  );

EFI_STATUS
ReadTrailingBootMeta (
  IN  CONST CHAR16             *BootPartitionName,
  OUT NOAVB_TRAILING_BOOT_META *OutMeta
  );

EFI_STATUS
LoadTrailingBootImage (
  IN  CONST CHAR16             *BootPartitionName,
  OUT VOID                     **OutImageBuffer,
  OUT UINT32                   *OutImageSize,
  OUT NOAVB_TRAILING_BOOT_META *OutMeta OPTIONAL
  );

#endif /* __TRAILING_BOOT_H__ */
