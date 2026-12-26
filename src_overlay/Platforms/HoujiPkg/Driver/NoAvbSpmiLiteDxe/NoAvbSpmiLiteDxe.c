/** @file
  Minimal zero-reinit SPMI PMIC-Arbiter v7 DXE driver for Xiaomi 14 (houji) Stage 2.

  Stage 1 (XBL + abl_307) has already initialized the SM8650 SPMI PMIC Arbiter
  at 0x0C400000 and populated TBLA/TBLB channel ownership tables.
  This driver NEVER re-initializes the controller, NEVER writes config/table
  registers, and NEVER touches channels owned by other EEs (avoiding XPU faults
  such as 0x0C777008).  Reads use the read-only EE0 observer aperture
  (0x0C440000 + slot*0x20); writes check owner == 0 before using the EE0 channel
  aperture (0x0C500000 + slot*0x1000).
**/
#include <Uefi.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>

#define SPMI_BASE           0x0C400000ULL
#define SPMI_OFF_VERSION    0x00000000U
#define SPMI_OFF_BUS0_APIDS 0x00000004U
#define SPMI_OFF_BUS1_APIDS 0x00000008U
#define SPMI_OFF_TBLA       0x00002000U
#define SPMI_OFF_TBLB       0x0002D000U
#define SPMI_OFF_OBSRVR     0x00040000U
#define SPMI_OFF_CHNLS      0x00100000U

#define SPMI_INST_STRIDE    0x00005000U
#define SPMI_OBSRVR_STRIDE  0x00000020U
#define SPMI_CHNL_STRIDE    0x00001000U

#define SPMI_MAX_SLOTS      0x400U
#define SPMI_DEF_BUS0_SLOTS 0x380U

#define SPMI_REG_CMD        0x00U
#define SPMI_REG_STATUS     0x08U
#define SPMI_REG_WDATA0     0x10U
#define SPMI_REG_WDATA1     0x14U
#define SPMI_REG_RDATA0     0x18U
#define SPMI_REG_RDATA1     0x1CU

#define SPMI_ST_DONE        (1U << 0)
#define SPMI_ST_FAILURE     (1U << 1)
#define SPMI_ST_DENIED      (1U << 2)
#define SPMI_ST_DROPPED     (1U << 3)

#define SPMI_SUCCESS                  0U
#define SPMI_FAILURE_BUS_BUSY         1U
#define SPMI_FAILURE_INVALID_PARAM    3U
#define SPMI_FAILURE_TRANSACTION_FAIL 5U
#define SPMI_FAILURE_TRANSACTION_DENY 6U
#define SPMI_FAILURE_TRANSACTION_DROP 7U
#define SPMI_FAILURE_TRANSACTION_TOUT 8U
#define SPMI_FAILURE_CHANNEL_NOT_FND  25U

typedef struct _EFI_QCOM_SPMI_PROTOCOL EFI_QCOM_SPMI_PROTOCOL;

typedef UINT32 (EFIAPI *EFI_SPMI_READ_LONG) (
  IN  EFI_QCOM_SPMI_PROTOCOL *This,
  IN  UINT32                  BusId,
  IN  UINT32                  SlaveId,
  IN  UINT32                  Priority,
  IN  UINT32                  RegAddr,
  OUT UINT8                  *Data,
  IN  UINT32                  DataLen,
  OUT UINT32                 *TotalBytesRead OPTIONAL
  );

typedef UINT32 (EFIAPI *EFI_SPMI_WRITE_LONG) (
  IN  EFI_QCOM_SPMI_PROTOCOL *This,
  IN  UINT32                  BusId,
  IN  UINT32                  SlaveId,
  IN  UINT32                  Priority,
  IN  UINT32                  RegAddr,
  IN  UINT8                  *Data,
  IN  UINT32                  DataLen
  );

struct _EFI_QCOM_SPMI_PROTOCOL {
  UINT64              Revision;
  EFI_SPMI_READ_LONG  ReadLong;
  EFI_SPMI_WRITE_LONG WriteLong;
};

STATIC EFI_GUID mQcomSpmiProtocolGuid = {
  0xfa5f306b, 0xf47d, 0x4ac4,
  { 0xa4, 0x7d, 0x88, 0x2f, 0x82, 0x04, 0xec, 0x30 }
};

STATIC UINT32 mBus0Slots = SPMI_DEF_BUS0_SLOTS;
STATIC UINT32 mBus1Slots = SPMI_MAX_SLOTS - SPMI_DEF_BUS0_SLOTS;

STATIC UINT32
SpmiMmioRead32 (
  IN UINT64 Offset
  )
{
  return *(volatile UINT32 *)(UINTN)(SPMI_BASE + Offset);
}

STATIC VOID
SpmiMmioWrite32 (
  IN UINT64 Offset,
  IN UINT32 Value
  )
{
  *(volatile UINT32 *)(UINTN)(SPMI_BASE + Offset) = Value;
}

STATIC UINT32
SpmiGetSlotOwner (
  IN UINT32 BusId,
  IN UINT32 LocalSlot
  )
{
  UINT64 Off = (UINT64)SPMI_OFF_TBLB +
               (UINT64)BusId * SPMI_INST_STRIDE +
               (UINT64)LocalSlot * 4ULL;
  return SpmiMmioRead32 (Off) & 0x0FU;
}

STATIC BOOLEAN
SpmiFindSlot (
  IN  UINT32   BusId,
  IN  UINT32   SlaveId,
  IN  UINT32   PeriphId,
  IN  BOOLEAN  RequireEe0Owner,
  OUT UINT32  *OutGlobalSlot,
  OUT UINT32  *OutOwner OPTIONAL
  )
{
  UINT32 BaseSlot;
  UINT32 Count;
  UINT32 Target;
  BOOLEAN FoundAny = FALSE;
  UINT32 BestSlot = 0;
  UINT32 BestOwner = 0xFFU;

  if (BusId == 0U) {
    BaseSlot = 0U;
    Count = mBus0Slots;
  } else if (BusId == 1U) {
    BaseSlot = mBus0Slots;
    Count = mBus1Slots;
  } else {
    return FALSE;
  }

  if (BaseSlot >= SPMI_MAX_SLOTS || Count == 0U) {
    return FALSE;
  }
  if (BaseSlot + Count > SPMI_MAX_SLOTS) {
    Count = SPMI_MAX_SLOTS - BaseSlot;
  }

  Target = ((SlaveId & 0x0FU) << 16) | ((PeriphId & 0xFFU) << 8);

  for (UINT32 Local = 0; Local < Count; Local++) {
    UINT32 Global = BaseSlot + Local;
    UINT32 Entry = SpmiMmioRead32 ((UINT64)SPMI_OFF_TBLA + (UINT64)Global * 4ULL);
    if ((Entry & 0x000FFF00U) != Target) {
      continue;
    }
    UINT32 Owner = SpmiGetSlotOwner (BusId, Local);
    if (Owner == 0U) {
      *OutGlobalSlot = Global;
      if (OutOwner != NULL) {
        *OutOwner = Owner;
      }
      return TRUE;
    }
    if (!RequireEe0Owner && !FoundAny) {
      FoundAny = TRUE;
      BestSlot = Global;
      BestOwner = Owner;
    }
  }

  if (FoundAny) {
    *OutGlobalSlot = BestSlot;
    if (OutOwner != NULL) {
      *OutOwner = BestOwner;
    }
    return TRUE;
  }
  return FALSE;
}

STATIC UINT32
SpmiWaitComplete (
  IN UINT64 StatusOff
  )
{
  for (UINT32 Try = 0; Try < 2000U; Try++) {
    UINT32 St = SpmiMmioRead32 (StatusOff);
    if (St != 0U) {
      if ((St & SPMI_ST_DROPPED) != 0U) {
        return SPMI_FAILURE_TRANSACTION_DROP;
      }
      if ((St & SPMI_ST_DONE) == 0U) {
        return SPMI_FAILURE_TRANSACTION_TOUT;
      }
      if ((St & SPMI_ST_FAILURE) != 0U) {
        return SPMI_FAILURE_TRANSACTION_FAIL;
      }
      if ((St & SPMI_ST_DENIED) != 0U) {
        return SPMI_FAILURE_TRANSACTION_DENY;
      }
      return SPMI_SUCCESS;
    }
    gBS->Stall (1);
  }
  return SPMI_FAILURE_TRANSACTION_TOUT;
}

STATIC UINT32 EFIAPI
SpmiLiteReadLong (
  IN  EFI_QCOM_SPMI_PROTOCOL *This,
  IN  UINT32                  BusId,
  IN  UINT32                  SlaveId,
  IN  UINT32                  Priority,
  IN  UINT32                  RegAddr,
  OUT UINT8                  *Data,
  IN  UINT32                  DataLen,
  OUT UINT32                 *TotalBytesRead OPTIONAL
  )
{
  UINT32 Slot = 0;
  UINT32 Owner = 0xFFU;
  UINT32 PeriphId = (RegAddr >> 8) & 0xFFU;
  UINT32 Done = 0;
  UINT64 ObsBase;

  (VOID)This;
  (VOID)Priority;

  if (TotalBytesRead != NULL) {
    *TotalBytesRead = 0;
  }
  if (Data == NULL || DataLen == 0U || SlaveId > 0x0FU) {
    return SPMI_FAILURE_INVALID_PARAM;
  }

  if (!SpmiFindSlot (BusId, SlaveId, PeriphId, FALSE, &Slot, &Owner)) {
    DEBUG ((DEBUG_WARN,
            "NoAvbSpmiLite: ReadLong bus=%u sid=%u ppid=0x%02x slot not found\n",
            BusId, SlaveId, PeriphId));
    return SPMI_FAILURE_CHANNEL_NOT_FND;
  }

  /* Use read-only EE0 observer channel (port=0). */
  ObsBase = (UINT64)SPMI_OFF_OBSRVR + (UINT64)Slot * SPMI_OBSRVR_STRIDE;

  while (Done < DataLen) {
    UINT32 Chunk = DataLen - Done;
    UINT32 RegOff = (RegAddr + Done) & 0xFFU;
    UINT32 Cmd;
    UINT32 Res;
    UINT32 R0;
    UINT32 R1 = 0;
    UINT32 ReadyWait;

    if (Chunk > 8U) {
      Chunk = 8U;
    }

    for (ReadyWait = 0; ReadyWait < 1000U; ReadyWait++) {
      if ((SpmiMmioRead32 (ObsBase + SPMI_REG_STATUS) & SPMI_ST_DONE) != 0U) {
        break;
      }
      gBS->Stall (1);
    }
    if (ReadyWait >= 1000U) {
      return SPMI_FAILURE_BUS_BUSY;
    }

    Cmd = (1U << 27) | (RegOff << 4) | (Chunk - 1U);
    ArmDataSynchronizationBarrier ();
    SpmiMmioWrite32 (ObsBase + SPMI_REG_CMD, Cmd);
    ArmDataSynchronizationBarrier ();

    Res = SpmiWaitComplete (ObsBase + SPMI_REG_STATUS);
    if (Res != SPMI_SUCCESS) {
      DEBUG ((DEBUG_WARN,
              "NoAvbSpmiLite: ReadLong bus=%u sid=%u reg=0x%04x slot=%u owner=%u err=%u\n",
              BusId, SlaveId, RegAddr + Done, Slot, Owner, Res));
      return Res;
    }

    R0 = SpmiMmioRead32 (ObsBase + SPMI_REG_RDATA0);
    if (Chunk > 4U) {
      R1 = SpmiMmioRead32 (ObsBase + SPMI_REG_RDATA1);
    }

    for (UINT32 i = 0; i < Chunk; i++) {
      UINT32 Word = (i < 4U) ? R0 : R1;
      Data[Done + i] = (UINT8)((Word >> ((i & 3U) * 8U)) & 0xFFU);
    }
    Done += Chunk;
    if (TotalBytesRead != NULL) {
      *TotalBytesRead = Done;
    }
  }

  DEBUG ((DEBUG_WARN,
          "NoAvbSpmiLite: ReadLong bus=%u sid=%u reg=0x%04x slot=%u owner=%u len=%u b0=0x%02x\n",
          BusId, SlaveId, RegAddr, Slot, Owner, Done, Data[0]));
  return SPMI_SUCCESS;
}

STATIC UINT32 EFIAPI
SpmiLiteWriteLong (
  IN  EFI_QCOM_SPMI_PROTOCOL *This,
  IN  UINT32                  BusId,
  IN  UINT32                  SlaveId,
  IN  UINT32                  Priority,
  IN  UINT32                  RegAddr,
  IN  UINT8                  *Data,
  IN  UINT32                  DataLen
  )
{
  UINT32 Slot = 0;
  UINT32 Owner = 0xFFU;
  UINT32 PeriphId = (RegAddr >> 8) & 0xFFU;
  UINT32 Done = 0;
  UINT64 ChBase;

  (VOID)This;

  if (Data == NULL || DataLen == 0U || SlaveId > 0x0FU) {
    return SPMI_FAILURE_INVALID_PARAM;
  }

  /* Safety: ONLY write to slots owned by EE0 (APSS) so we never XPU-fault. */
  if (!SpmiFindSlot (BusId, SlaveId, PeriphId, TRUE, &Slot, &Owner)) {
    DEBUG ((DEBUG_WARN,
            "NoAvbSpmiLite: WriteLong bus=%u sid=%u ppid=0x%02x no EE0-owned slot\n",
            BusId, SlaveId, PeriphId));
    return SPMI_FAILURE_CHANNEL_NOT_FND;
  }

  ChBase = (UINT64)SPMI_OFF_CHNLS + (UINT64)Slot * SPMI_CHNL_STRIDE;

  while (Done < DataLen) {
    UINT32 Chunk = DataLen - Done;
    UINT32 RegOff = (RegAddr + Done) & 0xFFU;
    UINT32 W0 = 0;
    UINT32 W1 = 0;
    UINT32 Cmd;
    UINT32 Res;
    UINT32 ReadyWait;

    if (Chunk > 8U) {
      Chunk = 8U;
    }

    for (ReadyWait = 0; ReadyWait < 1000U; ReadyWait++) {
      if ((SpmiMmioRead32 (ChBase + SPMI_REG_STATUS) & SPMI_ST_DONE) != 0U) {
        break;
      }
      gBS->Stall (1);
    }
    if (ReadyWait >= 1000U) {
      return SPMI_FAILURE_BUS_BUSY;
    }

    for (UINT32 i = 0; i < Chunk; i++) {
      if (i < 4U) {
        W0 |= ((UINT32)Data[Done + i]) << (i * 8U);
      } else {
        W1 |= ((UINT32)Data[Done + i]) << ((i - 4U) * 8U);
      }
    }

    SpmiMmioWrite32 (ChBase + SPMI_REG_WDATA0, W0);
    if (Chunk > 4U) {
      SpmiMmioWrite32 (ChBase + SPMI_REG_WDATA1, W1);
    }

    Cmd = ((Priority & 1U) << 26) | (RegOff << 4) | (Chunk - 1U);
    ArmDataSynchronizationBarrier ();
    SpmiMmioWrite32 (ChBase + SPMI_REG_CMD, Cmd);
    ArmDataSynchronizationBarrier ();

    Res = SpmiWaitComplete (ChBase + SPMI_REG_STATUS);
    if (Res != SPMI_SUCCESS) {
      DEBUG ((DEBUG_WARN,
              "NoAvbSpmiLite: WriteLong bus=%u sid=%u reg=0x%04x slot=%u err=%u\n",
              BusId, SlaveId, RegAddr + Done, Slot, Res));
      return Res;
    }
    Done += Chunk;
  }

  return SPMI_SUCCESS;
}

STATIC EFI_QCOM_SPMI_PROTOCOL mSpmiLiteProtocol = {
  0x0000000000010001ULL,
  SpmiLiteReadLong,
  SpmiLiteWriteLong
};

EFI_STATUS
EFIAPI
NoAvbSpmiLiteInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  EFI_STATUS Status;
  UINT32     Ver;
  UINT32     B0;
  UINT32     B1;

  (VOID)SystemTable;

  Ver = SpmiMmioRead32 (SPMI_OFF_VERSION);
  B0  = SpmiMmioRead32 (SPMI_OFF_BUS0_APIDS) & 0x7FFU;
  B1  = SpmiMmioRead32 (SPMI_OFF_BUS1_APIDS) & 0x7FFU;

  if (B0 > 0U && B0 <= SPMI_MAX_SLOTS) {
    mBus0Slots = B0;
  } else {
    mBus0Slots = SPMI_DEF_BUS0_SLOTS;
  }
  if (B1 > 0U && (mBus0Slots + B1) <= SPMI_MAX_SLOTS) {
    mBus1Slots = B1;
  } else if (mBus0Slots < SPMI_MAX_SLOTS) {
    mBus1Slots = SPMI_MAX_SLOTS - mBus0Slots;
  } else {
    mBus1Slots = 0U;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &mQcomSpmiProtocolGuid,
                  &mSpmiLiteProtocol,
                  NULL);
  DEBUG ((DEBUG_WARN,
          "NoAvbSpmiLite: VER=0x%08x bus0=%u(raw=%u) bus1=%u(raw=%u) -> %r\n",
          Ver, mBus0Slots, B0, mBus1Slots, B1, Status));
  return Status;
}
