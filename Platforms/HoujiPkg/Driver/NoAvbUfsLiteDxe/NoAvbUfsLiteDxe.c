/** @file
  Minimal zero-reinit UFS BlockIo DXE driver for Xiaomi 14 (houji) Stage 2.

  Stage 1 (abl_307) has already powered, clocked, link-trained, and enabled
  the UFS 4.0 host controller at 0x01D84000.  This driver intentionally does
  NOT touch clocks, resets, PHY, UIC, HCE, SMMU, RPMB, or Hibern8.  It simply
  installs a clean single-slot UTRD ring and issues SCSI READ CAPACITY /
  READ(10) / WRITE(10) commands to expose LUN 0..5 as EFI_BLOCK_IO_PROTOCOL
  with standard Qualcomm gEfiUfsLU0Guid..gEfiUfsLU5Guid device paths.
**/
#include <Uefi.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

#define UFS_HCI_BASE       0x01D84000ULL
#define UFS_REG_VER        0x08U
#define UFS_REG_IS         0x20U
#define UFS_REG_IE         0x24U
#define UFS_REG_HCS        0x30U
#define UFS_REG_HCE        0x34U
#define UFS_REG_UTRLBA     0x50U
#define UFS_REG_UTRLBAU    0x54U
#define UFS_REG_UTRLDBR    0x58U
#define UFS_REG_UTRLRSR    0x60U
#define UFS_REG_UTMRLBA    0x70U
#define UFS_REG_UTMRLBAU   0x74U

#define UFS_HCS_DP         (1U << 0)
#define UFS_HCS_UTRLRDY    (1U << 1)

#define UFS_DIR_NONE       0U
#define UFS_DIR_WRITE      1U
#define UFS_DIR_READ       2U

#define UFS_MAX_LUNS       6U
#define UFS_BOUNCE_SIZE    (256U * 1024U)
#define UFS_PRDT_MAX_CHUNK (256U * 1024U)
#define UFS_DIRECT_MAX_IO  (4U * 1024U * 1024U)
#define UFS_DMA_PAGES      EFI_SIZE_TO_PAGES (0x2000U + UFS_BOUNCE_SIZE)

#define UFS_OFF_UTRD       0x0000U
#define UFS_OFF_UTMRL      0x0400U
#define UFS_OFF_UCD        0x1000U
#define UFS_OFF_RESP       0x1200U
#define UFS_OFF_PRDT       0x1300U
#define UFS_OFF_BOUNCE     0x2000U

#define UFS_CMD_TIMEOUT_US 2000000U

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH       Vendor;
  EFI_DEVICE_PATH_PROTOCOL End;
} UFS_LUN_DEVICE_PATH;
#pragma pack()

typedef struct {
  UINT32                Signature;
  UINT8                 Lun;
  EFI_BLOCK_IO_MEDIA    Media;
  EFI_BLOCK_IO_PROTOCOL BlockIo;
  UFS_LUN_DEVICE_PATH   DevicePath;
  EFI_HANDLE            Handle;
} UFS_LUN_DEV;

#define UFS_LUN_DEV_SIG SIGNATURE_32 ('U', 'F', 'S', 'L')

STATIC CONST EFI_GUID mUfsLuGuids[UFS_MAX_LUNS] = {
  { 0x860845c1, 0xbe09, 0x4355, { 0x8b, 0xc1, 0x30, 0xd6, 0x4f, 0xf8, 0xe6, 0x3a } },
  { 0x8d90d477, 0x39a3, 0x4a38, { 0xab, 0x9e, 0x58, 0x6f, 0xf6, 0x9e, 0xd0, 0x51 } },
  { 0xedf85868, 0x87ec, 0x4f77, { 0x9c, 0xda, 0x5f, 0x10, 0xdf, 0x2f, 0xe6, 0x01 } },
  { 0x1ae69024, 0x8aeb, 0x4df8, { 0xbc, 0x98, 0x00, 0x32, 0xdb, 0xdf, 0x50, 0x24 } },
  { 0xd33f1985, 0xf107, 0x4a85, { 0xbe, 0x38, 0x68, 0xdc, 0x7a, 0xd3, 0x2c, 0xea } },
  { 0x4ba1d05f, 0x088e, 0x483f, { 0xa9, 0x7e, 0xb1, 0x9b, 0x9c, 0xcf, 0x59, 0xb0 } },
};

STATIC EFI_GUID mMemCardInfoProtocolGuid = {
  0x85C1F7D2, 0xBCE6, 0x4F31, { 0x8F, 0x4D, 0xD3, 0x7E, 0x03, 0xD0, 0x5E, 0xAA }
};

STATIC EFI_GUID mQcomTokenSpaceGuid = {
  0x882f8c2b, 0x9646, 0x435f, { 0x8d, 0xe5, 0xf2, 0x08, 0xff, 0x80, 0xc1, 0xbd }
};

typedef struct {
  UINT16 mfr_id;
  UINT16 oem_id;
  UINT8  mfr_date[8];
  UINT8  product_serial_num[252];
  UINT32 serial_num_len;
  UINT8  inquiry_str[29];
  UINT32 rpmb_size_in_byte;
  UINT32 reliable_write_count;
  UINT8  card_type[4];
} UFS_LITE_CARD_INFO;

typedef struct {
  UINT32  MediaId;
  BOOLEAN RemovableMedia;
} UFS_LITE_CARD_MEDIA;

typedef struct _UFS_LITE_CARD_INFO_PROTO UFS_LITE_CARD_INFO_PROTO;

struct _UFS_LITE_CARD_INFO_PROTO {
  UINT64 Revision;
  EFI_STATUS (EFIAPI *GetCardInfo)(IN UFS_LITE_CARD_INFO_PROTO *This, OUT UFS_LITE_CARD_INFO *Info);
  EFI_STATUS (EFIAPI *GetBootLU)(IN UFS_LITE_CARD_INFO_PROTO *This, OUT UINT32 *BootLU);
  EFI_STATUS (EFIAPI *SetBootLU)(IN UFS_LITE_CARD_INFO_PROTO *This, IN UINT32 BootLU);
  EFI_STATUS (EFIAPI *GetAvailBufferSize)(IN UFS_LITE_CARD_INFO_PROTO *This, OUT UINT32 *Sz);
  EFI_STATUS (EFIAPI *GetCurBufferSize)(IN UFS_LITE_CARD_INFO_PROTO *This, OUT UINT32 *Sz);
  UFS_LITE_CARD_MEDIA *Media;
};

STATIC UFS_LITE_CARD_MEDIA mCardMedia = { SIGNATURE_32 ('u', 'f', 's', ' '), FALSE };

STATIC UINT8 *mDmaBase = NULL;

STATIC EFI_STATUS
UfsReadDescriptor (
  IN  UINT8   Idn,
  IN  UINT8   Index,
  OUT UINT8  *OutBuf,
  IN  UINT16  MaxLen
  );

STATIC EFI_STATUS EFIAPI
UfsLiteGetCardInfo (
  IN  UFS_LITE_CARD_INFO_PROTO *This,
  OUT UFS_LITE_CARD_INFO       *Info
  )
{
  UINT8 Desc[128];
  (VOID)This;
  if (Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (Info, sizeof (*Info));
  Info->card_type[0] = 'U';
  Info->card_type[1] = 'F';
  Info->card_type[2] = 'S';
  Info->card_type[3] = '\0';

  if (mDmaBase != NULL && !EFI_ERROR (UfsReadDescriptor (0x00U, 0x00U, Desc, 0x40U))) {
    UINT8 SerialIdx = Desc[0x16];
    if (SerialIdx != 0U && !EFI_ERROR (UfsReadDescriptor (0x05U, SerialIdx, Desc, sizeof (Desc)))) {
      UINT32 DescLen = Desc[0];
      if (DescLen > 2U && DescLen <= sizeof (Desc)) {
        UINT32 SerialLen = DescLen - 2U;
        if (SerialLen > sizeof (Info->product_serial_num)) {
          SerialLen = sizeof (Info->product_serial_num);
        }
        CopyMem (Info->product_serial_num, Desc + 2, SerialLen);
        Info->serial_num_len = SerialLen;
      }
    }
  }
  if (Info->serial_num_len == 0U) {
    CopyMem (Info->product_serial_num, "houji000", 8U);
    Info->serial_num_len = 8U;
  }
  return EFI_SUCCESS;
}

STATIC UINT32
UfsRead32 (
  IN UINT32 Offset
  );

STATIC VOID
UfsWrite32 (
  IN UINT32 Offset,
  IN UINT32 Value
  );

STATIC UINT32
ReadBe32 (
  IN CONST UINT8 *P
  );

STATIC UINT8        mTaskTag = 1U;
STATIC UFS_LUN_DEV  mLuns[UFS_MAX_LUNS];

STATIC EFI_STATUS
UfsReadDescriptor (
  IN  UINT8   Idn,
  IN  UINT8   Index,
  OUT UINT8  *OutBuf,
  IN  UINT16  MaxLen
  )
{
  UINT32 *Utrd = (UINT32 *)(mDmaBase + UFS_OFF_UTRD);
  UINT8  *Cmd  = mDmaBase + UFS_OFF_UCD;
  UINT8  *Resp = mDmaBase + UFS_OFF_RESP;
  UINT32  Dbr;
  UINT32  Timeout = 100000U;
  UINT32  CopyLen;

  if (mDmaBase == NULL || OutBuf == NULL || MaxLen == 0U) {
    return EFI_INVALID_PARAMETER;
  }
  if (MaxLen > 0xE0U) {
    MaxLen = 0xE0U;
  }

  while ((UfsRead32 (UFS_REG_UTRLDBR) & 1U) != 0U) {
    if (--Timeout == 0U) {
      return EFI_TIMEOUT;
    }
    gBS->Stall (10);
  }

  ZeroMem (Utrd, 32U);
  ZeroMem (Cmd, 0x400U);
  Utrd[0] = (1U << 28);
  Utrd[2] = 0x0FU;
  Utrd[4] = (UINT32)(UINTN)Cmd;
  Utrd[6] = ((0x200U / 4U) << 16) | (0x100U / 4U);
  Utrd[7] = ((0x300U / 4U) << 16);

  Cmd[0]  = 0x16U; /* QUERY REQUEST UPIU */
  Cmd[3]  = mTaskTag++;
  Cmd[5]  = 0x01U; /* QUERY FUNC: STANDARD READ */
  Cmd[12] = 0x01U; /* OPCODE: READ DESCRIPTOR */
  Cmd[13] = Idn;
  Cmd[14] = Index;
  Cmd[18] = (UINT8)((MaxLen >> 8) & 0xFFU);
  Cmd[19] = (UINT8)(MaxLen & 0xFFU);

  WriteBackDataCacheRange (Utrd, 32U);
  WriteBackDataCacheRange (Cmd, 0x400U);
  ArmDataSynchronizationBarrier ();

  UfsWrite32 (UFS_REG_UTRLDBR, 1U);
  ArmDataSynchronizationBarrier ();

  Timeout = UFS_CMD_TIMEOUT_US / 5U;
  do {
    Dbr = UfsRead32 (UFS_REG_UTRLDBR);
    if ((Dbr & 1U) == 0U) {
      break;
    }
    gBS->Stall (5);
  } while (--Timeout > 0U);
  if ((Dbr & 1U) != 0U) {
    return EFI_TIMEOUT;
  }

  InvalidateDataCacheRange (Utrd, 32U);
  InvalidateDataCacheRange (Resp, 0x100U);
  if ((Utrd[2] & 0xFFU) != 0U || Resp[6] != 0U) {
    return EFI_DEVICE_ERROR;
  }
  CopyLen = ((UINT32)Resp[10] << 8) | (UINT32)Resp[11];
  if (CopyLen == 0U || CopyLen > MaxLen) {
    CopyLen = MaxLen;
  }
  CopyMem (OutBuf, Resp + 32, CopyLen);
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
UfsReadAttr (
  IN  UINT8   Idn,
  OUT UINT32 *OutVal
  )
{
  UINT32 *Utrd = (UINT32 *)(mDmaBase + UFS_OFF_UTRD);
  UINT8  *Cmd  = mDmaBase + UFS_OFF_UCD;
  UINT8  *Resp = mDmaBase + UFS_OFF_RESP;
  UINT32  Dbr;
  UINT32  Timeout = 100000U;

  while ((UfsRead32 (UFS_REG_UTRLDBR) & 1U) != 0U) {
    if (--Timeout == 0U) {
      return EFI_TIMEOUT;
    }
    gBS->Stall (10);
  }

  ZeroMem (Utrd, 32U);
  ZeroMem (Cmd, 0x400U);
  Utrd[0] = (1U << 28);
  Utrd[2] = 0x0FU;
  Utrd[4] = (UINT32)(UINTN)Cmd;
  Utrd[6] = ((0x200U / 4U) << 16) | (0x100U / 4U);
  Utrd[7] = ((0x300U / 4U) << 16);

  Cmd[0]  = 0x16U; /* QUERY REQUEST UPIU */
  Cmd[3]  = mTaskTag++;
  Cmd[5]  = 0x01U; /* QUERY FUNC: STANDARD READ */
  Cmd[12] = 0x03U; /* OPCODE: READ ATTRIBUTE */
  Cmd[13] = Idn;   /* IDN: 0x00 = bBootLunEn */

  WriteBackDataCacheRange (Utrd, 32U);
  WriteBackDataCacheRange (Cmd, 0x400U);
  ArmDataSynchronizationBarrier ();

  UfsWrite32 (UFS_REG_UTRLDBR, 1U);
  ArmDataSynchronizationBarrier ();

  Timeout = UFS_CMD_TIMEOUT_US / 5U;
  do {
    Dbr = UfsRead32 (UFS_REG_UTRLDBR);
    if ((Dbr & 1U) == 0U) {
      break;
    }
    gBS->Stall (5);
  } while (--Timeout > 0U);
  if ((Dbr & 1U) != 0U) {
    return EFI_TIMEOUT;
  }

  InvalidateDataCacheRange (Utrd, 32U);
  InvalidateDataCacheRange (Resp, 0x100U);
  if ((Utrd[2] & 0xFFU) != 0U || Resp[6] != 0U) {
    return EFI_DEVICE_ERROR;
  }
  *OutVal = ReadBe32 (Resp + 20);
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
UfsLiteGetBootLU (
  IN  UFS_LITE_CARD_INFO_PROTO *This,
  OUT UINT32                   *BootLU
  )
{
  UINT32 Val = 0;
  (VOID)This;
  if (BootLU == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (!EFI_ERROR (UfsReadAttr (0x00U, &Val)) && (Val == 1U || Val == 2U)) {
    *BootLU = Val;
    return EFI_SUCCESS;
  }
  *BootLU = 1U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
UfsLiteSetBootLU (
  IN UFS_LITE_CARD_INFO_PROTO *This,
  IN UINT32                    BootLU
  )
{
  (VOID)This;
  (VOID)BootLU;
  return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI
UfsLiteGetBufSize (
  IN  UFS_LITE_CARD_INFO_PROTO *This,
  OUT UINT32                   *Sz
  )
{
  (VOID)This;
  if (Sz != NULL) {
    *Sz = 0U;
  }
  return EFI_SUCCESS;
}

STATIC UFS_LITE_CARD_INFO_PROTO mCardInfoProto = {
  0x0000000000010004ULL,
  UfsLiteGetCardInfo,
  UfsLiteGetBootLU,
  UfsLiteSetBootLU,
  UfsLiteGetBufSize,
  UfsLiteGetBufSize,
  &mCardMedia
};

STATIC UINT32
UfsRead32 (
  IN UINT32 Offset
  )
{
  return *(volatile UINT32 *)(UINTN)(UFS_HCI_BASE + Offset);
}

STATIC VOID
UfsWrite32 (
  IN UINT32 Offset,
  IN UINT32 Value
  )
{
  *(volatile UINT32 *)(UINTN)(UFS_HCI_BASE + Offset) = Value;
}

STATIC UINT32
ReadBe32 (
  IN CONST UINT8 *P
  )
{
  return ((UINT32)P[0] << 24) | ((UINT32)P[1] << 16) | ((UINT32)P[2] << 8) | (UINT32)P[3];
}

STATIC UINT64
ReadBe64 (
  IN CONST UINT8 *P
  )
{
  return ((UINT64)ReadBe32 (P) << 32) | (UINT64)ReadBe32 (P + 4);
}

STATIC VOID
WriteBe32 (
  OUT UINT8 *P,
  IN  UINT32 V
  )
{
  P[0] = (UINT8)((V >> 24) & 0xFFU);
  P[1] = (UINT8)((V >> 16) & 0xFFU);
  P[2] = (UINT8)((V >> 8) & 0xFFU);
  P[3] = (UINT8)(V & 0xFFU);
}

STATIC EFI_STATUS
UfsExecScsi (
  IN  UINT8        Lun,
  IN  CONST UINT8 *Cdb,
  IN  UINTN        CdbLen,
  IN  UINT32       Dir,
  IN  VOID        *DataBuf,
  IN  UINT32       DataLen,
  OUT UINT8       *OutScsiStatus OPTIONAL
  )
{
  UINT32 *Utrd = (UINT32 *)(mDmaBase + UFS_OFF_UTRD);
  UINT8  *Cmd  = mDmaBase + UFS_OFF_UCD;
  UINT8  *Resp = mDmaBase + UFS_OFF_RESP;
  UINT32 *Prdt = (UINT32 *)(mDmaBase + UFS_OFF_PRDT);
  UINT32  Dbr;
  UINT32  Timeout;
  UINT32  UcdAddr = (UINT32)(UINTN)Cmd;
  UINT32  PrdtCount = 0U;
  UINT32  Flags;
  UINT32  Ocs;
  UINT8   ScsiStatus;

  if (mDmaBase == NULL || Cdb == NULL || CdbLen > 16U) {
    return EFI_INVALID_PARAMETER;
  }

  /* Ensure slot 0 is idle. */
  Timeout = 100000U;
  while ((UfsRead32 (UFS_REG_UTRLDBR) & 1U) != 0U) {
    if (--Timeout == 0U) {
      return EFI_TIMEOUT;
    }
    gBS->Stall (10);
  }

  if (Dir != UFS_DIR_NONE && DataLen > 0U) {
    UINT64 Addr = (UINT64)(UINTN)DataBuf;
    UINT32 Rem = DataLen;
    if (DataBuf == NULL || DataLen > UFS_DIRECT_MAX_IO) {
      return EFI_INVALID_PARAMETER;
    }
    while (Rem > 0U) {
      UINT32 Chunk = (Rem > UFS_PRDT_MAX_CHUNK) ? UFS_PRDT_MAX_CHUNK : Rem;
      UINT32 *Ent = Prdt + (PrdtCount * 4U);
      Ent[0] = (UINT32)(Addr & 0xFFFFFFFFULL);
      Ent[1] = (UINT32)(Addr >> 32);
      Ent[2] = 0U;
      Ent[3] = Chunk - 1U;
      Addr += Chunk;
      Rem -= Chunk;
      PrdtCount++;
    }
    if (Dir == UFS_DIR_WRITE) {
      WriteBackDataCacheRange (DataBuf, DataLen);
    } else {
      WriteBackInvalidateDataCacheRange (DataBuf, DataLen);
    }
  }

  ZeroMem (Utrd, 32U);
  ZeroMem (Cmd, 0x300U);

  /* UTRD DW0: Command Type = 1 (UFS Storage), Data Dir = Dir (1=W, 2=R, 0=None). */
  Utrd[0] = (1U << 28) | ((Dir & 3U) << 25);
  Utrd[2] = 0x0FU; /* Initial OCS = invalid */
  Utrd[4] = UcdAddr;
  Utrd[5] = 0U;
  /* Resp offset = 0x200 (0x80 DWORDs), len = 0x100 (0x40 DWORDs). */
  Utrd[6] = ((0x200U / 4U) << 16) | (0x100U / 4U);
  /* PRDT offset = 0x300 (0xC0 DWORDs), entry count = PrdtCount. */
  Utrd[7] = ((0x300U / 4U) << 16) | PrdtCount;

  /* Command UPIU */
  Flags = (Dir == UFS_DIR_READ) ? 0x40U : ((Dir == UFS_DIR_WRITE) ? 0x20U : 0x00U);
  Cmd[0] = 0x01U; /* Transaction type: COMMAND */
  Cmd[1] = (UINT8)Flags;
  Cmd[2] = Lun;
  Cmd[3] = mTaskTag++;
  WriteBe32 (Cmd + 12, DataLen);
  CopyMem (Cmd + 16, Cdb, CdbLen);

  WriteBackDataCacheRange (Utrd, 32U);
  WriteBackDataCacheRange (Cmd, 0x300U + PrdtCount * 16U);
  ArmDataSynchronizationBarrier ();

  /* Ring doorbell slot 0 */
  UfsWrite32 (UFS_REG_UTRLDBR, 1U);
  ArmDataSynchronizationBarrier ();

  /* Fast tight spin first to avoid unnecessary Stall(5) latency on UFS 4.0. */
  Dbr = 1U;
  for (UINT32 Spin = 0; Spin < 20000U; Spin++) {
    Dbr = UfsRead32 (UFS_REG_UTRLDBR);
    if ((Dbr & 1U) == 0U) {
      break;
    }
  }
  if ((Dbr & 1U) != 0U) {
    Timeout = UFS_CMD_TIMEOUT_US / 5U;
    do {
      Dbr = UfsRead32 (UFS_REG_UTRLDBR);
      if ((Dbr & 1U) == 0U) {
        break;
      }
      gBS->Stall (5);
    } while (--Timeout > 0U);
  }

  if ((Dbr & 1U) != 0U) {
    return EFI_TIMEOUT;
  }

  InvalidateDataCacheRange (Utrd, 32U);
  InvalidateDataCacheRange (Resp, 0x100U);
  if (Dir == UFS_DIR_READ && DataLen > 0U) {
    InvalidateDataCacheRange (DataBuf, DataLen);
  }

  Ocs = Utrd[2] & 0xFFU;
  ScsiStatus = Resp[7];
  if (OutScsiStatus != NULL) {
    *OutScsiStatus = ScsiStatus;
  }
  if (Ocs != 0U || ScsiStatus != 0U) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
UfsReadCapacity (
  IN  UINT8   Lun,
  OUT UINT64 *OutLastBlock,
  OUT UINT32 *OutBlockSize
  )
{
  EFI_STATUS Status;
  UINT8      Cdb[16];
  UINT8     *Buf = mDmaBase + UFS_OFF_BOUNCE;
  UINT8      ScsiStatus = 0;

  for (UINTN Retry = 0; Retry < 5U; Retry++) {
    /* Try READ CAPACITY (10) first. */
    ZeroMem (Cdb, sizeof (Cdb));
    ZeroMem (Buf, 64U);
    Cdb[0] = 0x25U;
    Status = UfsExecScsi (Lun, Cdb, 10U, UFS_DIR_READ, Buf, 8U, &ScsiStatus);
    if (!EFI_ERROR (Status)) {
      UINT32 LastLba32 = ReadBe32 (Buf);
      UINT32 BlkSz = ReadBe32 (Buf + 4);
      if (LastLba32 != 0xFFFFFFFFU && BlkSz != 0U) {
        *OutLastBlock = (UINT64)LastLba32;
        *OutBlockSize = BlkSz;
        return EFI_SUCCESS;
      }
    }
    /* Try READ CAPACITY (16) directly as well (handles >2TB and strict UFS 4.0 LUNs). */
    ZeroMem (Cdb, sizeof (Cdb));
    ZeroMem (Buf, 64U);
    Cdb[0] = 0x9EU;
    Cdb[1] = 0x10U;
    WriteBe32 (Cdb + 10, 32U);
    Status = UfsExecScsi (Lun, Cdb, 16U, UFS_DIR_READ, Buf, 32U, &ScsiStatus);
    if (!EFI_ERROR (Status)) {
      UINT64 LastLba64 = ReadBe64 (Buf);
      UINT32 BlkSz = ReadBe32 (Buf + 8);
      if (BlkSz != 0U && LastLba64 != 0U) {
        *OutLastBlock = LastLba64;
        *OutBlockSize = BlkSz;
        return EFI_SUCCESS;
      }
    }
    gBS->Stall (1000);
  }
  return Status;
}

STATIC EFI_STATUS
UfsTransfer (
  IN UFS_LUN_DEV *Dev,
  IN EFI_LBA      Lba,
  IN UINTN        BufferSize,
  IN OUT VOID    *Buffer,
  IN BOOLEAN      IsWrite
  )
{
  UINT32 BlkSz = Dev->Media.BlockSize;
  UINT32 MaxBounceBlocks = UFS_BOUNCE_SIZE / BlkSz;
  UINT32 MaxDirectBlocks = UFS_DIRECT_MAX_IO / BlkSz;
  UINT8 *Ptr = (UINT8 *)Buffer;
  UINT8 *Bounce = mDmaBase + UFS_OFF_BOUNCE;
  UINTN  TotalBlocks;
  UINTN  Done = 0;

  if (Buffer == NULL || BlkSz == 0U || MaxBounceBlocks == 0U) {
    return EFI_INVALID_PARAMETER;
  }
  if (BufferSize == 0U) {
    return EFI_SUCCESS;
  }
  if ((BufferSize % BlkSz) != 0U) {
    return EFI_BAD_BUFFER_SIZE;
  }
  TotalBlocks = BufferSize / BlkSz;
  if (Lba > Dev->Media.LastBlock || (TotalBlocks - 1U) > (Dev->Media.LastBlock - Lba)) {
    return EFI_INVALID_PARAMETER;
  }

  while (Done < TotalBlocks) {
    UINT8     *CurBuf = Ptr + Done * BlkSz;
    UINTN      Count = TotalBlocks - Done;
    UINT32     Bytes;
    UINT8      Cdb[10];
    BOOLEAN    UseDirect;
    VOID      *XferBuf;
    EFI_STATUS Status;

    /* Use zero-copy direct PRDT DMA when buffer is 64B cache-line aligned and < 4 GiB. */
    UseDirect = ((((UINTN)CurBuf & 63U) == 0U) &&
                 ((BlkSz & 63U) == 0U) &&
                 ((UINT64)(UINTN)CurBuf < 0x100000000ULL));
    if (UseDirect) {
      if (Count > MaxDirectBlocks) {
        Count = MaxDirectBlocks;
      }
      if ((UINT64)(UINTN)CurBuf + (UINT64)Count * BlkSz > 0x100000000ULL) {
        UseDirect = FALSE;
      }
    }
    if (!UseDirect && Count > MaxBounceBlocks) {
      Count = MaxBounceBlocks;
    }
    Bytes = (UINT32)(Count * BlkSz);

    if (UseDirect) {
      XferBuf = CurBuf;
    } else {
      XferBuf = Bounce;
      if (IsWrite) {
        CopyMem (Bounce, CurBuf, Bytes);
      }
    }

    ZeroMem (Cdb, sizeof (Cdb));
    Cdb[0] = IsWrite ? 0x2AU : 0x28U; /* WRITE(10) / READ(10) */
    WriteBe32 (Cdb + 2, (UINT32)(Lba + Done));
    Cdb[7] = (UINT8)((Count >> 8) & 0xFFU);
    Cdb[8] = (UINT8)(Count & 0xFFU);

    Status = UfsExecScsi (
               Dev->Lun,
               Cdb,
               sizeof (Cdb),
               IsWrite ? UFS_DIR_WRITE : UFS_DIR_READ,
               XferBuf,
               Bytes,
               NULL);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR,
              "NoAvbUfsLite: LUN%u %a lba=%lu cnt=%lu failed: %r\n",
              Dev->Lun, IsWrite ? "write" : "read", (UINT64)(Lba + Done), (UINT64)Count, Status));
      return Status;
    }

    if (!IsWrite && !UseDirect) {
      CopyMem (CurBuf, Bounce, Bytes);
    }
    Done += Count;
  }

  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
UfsLiteReset (
  IN EFI_BLOCK_IO_PROTOCOL *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  (VOID)This;
  (VOID)ExtendedVerification;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
UfsLiteReadBlocks (
  IN  EFI_BLOCK_IO_PROTOCOL *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                  *Buffer
  )
{
  UFS_LUN_DEV *Dev = BASE_CR (This, UFS_LUN_DEV, BlockIo);
  if (MediaId != Dev->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  return UfsTransfer (Dev, Lba, BufferSize, Buffer, FALSE);
}

STATIC EFI_STATUS EFIAPI
UfsLiteWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                  *Buffer
  )
{
  UFS_LUN_DEV *Dev = BASE_CR (This, UFS_LUN_DEV, BlockIo);
  if (MediaId != Dev->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  return UfsTransfer (Dev, Lba, BufferSize, Buffer, TRUE);
}

STATIC EFI_STATUS EFIAPI
UfsLiteFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL *This
  )
{
  (VOID)This;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
NoAvbUfsLiteInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  EFI_PHYSICAL_ADDRESS DmaPhys = 0xFFFFFFFFULL;
  EFI_STATUS           Status;
  UINT32               Ver;
  UINT32               Hcs;
  UINT32               Hce;
  UINT32               Timeout;
  UINT32               LunMask = 0;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  Ver = UfsRead32 (UFS_REG_VER);
  Hcs = UfsRead32 (UFS_REG_HCS);
  Hce = UfsRead32 (UFS_REG_HCE);
  if ((Hce & 1U) == 0U || (Hcs & (UFS_HCS_DP | UFS_HCS_UTRLRDY)) != (UFS_HCS_DP | UFS_HCS_UTRLRDY)) {
    DEBUG ((DEBUG_ERROR, "NoAvbUfsLite: controller not ready VER=0x%x HCS=0x%x HCE=0x%x\n", Ver, Hcs, Hce));
    return EFI_DEVICE_ERROR;
  }

  Status = gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, UFS_DMA_PAGES, &DmaPhys);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "NoAvbUfsLite: AllocatePages failed: %r\n", Status));
    return Status;
  }
  mDmaBase = (UINT8 *)(UINTN)DmaPhys;
  ZeroMem (mDmaBase, UFS_DMA_PAGES * EFI_PAGE_SIZE);
  WriteBackDataCacheRange (mDmaBase, UFS_DMA_PAGES * EFI_PAGE_SIZE);

  /* Wait for any residual doorbell, mask interrupts, stop UTRLRSR, point to our clean ring. */
  Timeout = 100000U;
  while (UfsRead32 (UFS_REG_UTRLDBR) != 0U && --Timeout > 0U) {
    gBS->Stall (10);
  }
  UfsWrite32 (UFS_REG_IE, 0U);
  UfsWrite32 (UFS_REG_IS, 0xFFFFFFFFU);
  if (UfsRead32 (UFS_REG_UTRLRSR) != 0U) {
    UfsWrite32 (UFS_REG_UTRLRSR, 0U);
    Timeout = 10000U;
    while (UfsRead32 (UFS_REG_UTRLRSR) != 0U && --Timeout > 0U) {
      gBS->Stall (10);
    }
  }
  UfsWrite32 (UFS_REG_UTRLBA, (UINT32)(DmaPhys + UFS_OFF_UTRD));
  UfsWrite32 (UFS_REG_UTRLBAU, 0U);
  UfsWrite32 (UFS_REG_UTMRLBA, (UINT32)(DmaPhys + UFS_OFF_UTMRL));
  UfsWrite32 (UFS_REG_UTMRLBAU, 0U);
  ArmDataSynchronizationBarrier ();
  UfsWrite32 (UFS_REG_UTRLRSR, 1U);
  ArmDataSynchronizationBarrier ();

  /* Wake UFS device from SLEEP/POWERDOWN (ASC/ASCQ 04/02: INITIALIZING COMMAND REQUIRED).
   * JESD220F: START STOP UNIT (0x1B) with Power Condition = 1 (ACTIVE, byte 4 = 0x10)
   * addressed to Well-Known Device LUN 0xD0. */
  {
    UINT8 Ssu[6] = { 0x1BU, 0x00U, 0x00U, 0x00U, 0x10U, 0x00U };
    (VOID)UfsExecScsi (0xD0U, Ssu, sizeof (Ssu), UFS_DIR_NONE, NULL, 0U, NULL);
    gBS->Stall (10000);
  }

  for (UINT8 Lun = 0; Lun < UFS_MAX_LUNS; Lun++) {
    UINT64 LastBlock = 0;
    UINT32 BlockSize = 0;
    UFS_LUN_DEV *Dev = &mLuns[Lun];

    Status = UfsReadCapacity (Lun, &LastBlock, &BlockSize);
    if (EFI_ERROR (Status)) {
      UINT8 SsuLun[6] = { 0x1BU, 0x00U, 0x00U, 0x00U, 0x01U, 0x00U };
      (VOID)UfsExecScsi (Lun, SsuLun, sizeof (SsuLun), UFS_DIR_NONE, NULL, 0U, NULL);
      gBS->Stall (5000);
      Status = UfsReadCapacity (Lun, &LastBlock, &BlockSize);
    }
    if (EFI_ERROR (Status) || BlockSize == 0U || LastBlock == 0U) {
      DEBUG ((DEBUG_WARN, "NoAvbUfsLite: LUN%u skip (%r)\n", Lun, Status));
      continue;
    }

    ZeroMem (Dev, sizeof (*Dev));
    Dev->Signature = UFS_LUN_DEV_SIG;
    Dev->Lun = Lun;

    Dev->Media.MediaId = SIGNATURE_32 ('u', 'f', 's', ' ');
    Dev->Media.RemovableMedia = FALSE;
    Dev->Media.MediaPresent = TRUE;
    Dev->Media.LogicalPartition = FALSE;
    Dev->Media.ReadOnly = FALSE;
    Dev->Media.WriteCaching = FALSE;
    Dev->Media.BlockSize = BlockSize;
    Dev->Media.IoAlign = 4096U;
    Dev->Media.LastBlock = LastBlock;

    Dev->BlockIo.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION;
    Dev->BlockIo.Media = &Dev->Media;
    Dev->BlockIo.Reset = UfsLiteReset;
    Dev->BlockIo.ReadBlocks = UfsLiteReadBlocks;
    Dev->BlockIo.WriteBlocks = UfsLiteWriteBlocks;
    Dev->BlockIo.FlushBlocks = UfsLiteFlushBlocks;

    Dev->DevicePath.Vendor.Header.Type = HARDWARE_DEVICE_PATH;
    Dev->DevicePath.Vendor.Header.SubType = HW_VENDOR_DP;
    SetDevicePathNodeLength (&Dev->DevicePath.Vendor.Header, sizeof (VENDOR_DEVICE_PATH));
    CopyGuid (&Dev->DevicePath.Vendor.Guid, &mUfsLuGuids[Lun]);

    Dev->DevicePath.End.Type = END_DEVICE_PATH_TYPE;
    Dev->DevicePath.End.SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
    SetDevicePathNodeLength (&Dev->DevicePath.End, sizeof (EFI_DEVICE_PATH_PROTOCOL));

    if (Lun == 0U) {
      Status = gBS->InstallMultipleProtocolInterfaces (
                      &Dev->Handle,
                      &gEfiDevicePathProtocolGuid,
                      &Dev->DevicePath,
                      &gEfiBlockIoProtocolGuid,
                      &Dev->BlockIo,
                      &mMemCardInfoProtocolGuid,
                      &mCardInfoProto,
                      NULL);
    } else {
      Status = gBS->InstallMultipleProtocolInterfaces (
                      &Dev->Handle,
                      &gEfiDevicePathProtocolGuid,
                      &Dev->DevicePath,
                      &gEfiBlockIoProtocolGuid,
                      &Dev->BlockIo,
                      NULL);
    }
    if (!EFI_ERROR (Status)) {
      LunMask |= (1U << Lun);
      DEBUG ((DEBUG_INFO, "NoAvbUfsLite: LUN%u ready (blk=%u last=%lu)\n", Lun, BlockSize, LastBlock));
    }
  }

  if (LunMask != 0U && gRT != NULL) {
    UINT64 BootDevBase = UFS_HCI_BASE;
    UINT32 BootCfgVal = 4U; /* UFS boot device */
    (VOID)gRT->SetVariable (
                 L"BootDeviceBaseAddr",
                 &mQcomTokenSpaceGuid,
                 EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                 sizeof (BootDevBase),
                 &BootDevBase);
    (VOID)gRT->SetVariable (
                 L"SharedImemBootCfgVal",
                 &mQcomTokenSpaceGuid,
                 EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                 sizeof (BootCfgVal),
                 &BootCfgVal);
  }
  DEBUG ((DEBUG_INFO, "NoAvbUfsLite: VER=0x%x HCS=0x%x LunMask=0x%x\n", Ver, Hcs, LunMask));
  return (LunMask != 0U) ? EFI_SUCCESS : EFI_NOT_FOUND;
}
