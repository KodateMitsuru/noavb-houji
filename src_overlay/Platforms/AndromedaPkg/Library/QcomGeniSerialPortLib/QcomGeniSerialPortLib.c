#include <Base.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/SerialPortLib.h>

/*
 * Zero-MMIO RAM ring-buffer SerialPortLib replacement for QcomGeniSerialPortLib.
 *
 * Retail Xiaomi 14 (houji) keeps QUPv3 GENI UART (0x0089C000) clock-gated when
 * UartEnable=0, so any MMIO read/write there triggers a bus fault or hangs in
 * SerialPortWrite(). All debug output is recorded into the shared MU_RING_LOG
 * regions ("UEFI RESV" and live "Kernel Log" + 0x100000) for LogFs flushing via
 * FlushMuRingLogToLogFs() -> logfs:\S2.TXT and \FASTBOOT\FBLOG*.TXT.
 */

#define MU_RING_LOG_MAGIC        0x474C554DU /* 'MULG' */
#define MU_RING_LOG_SEALED_MAGIC 0x444C534DU /* 'MSLD' */
#define MU_RING_LOG_CAPACITY     0xFFF0U
#define MU_LIVE_RING_OFFSET      0x00100000U
#define MU_KERNEL_LOG_MIN_SIZE   0x00120000U

typedef struct {
  UINT32 Magic;
  UINT32 WriteIdx;
  UINT32 TotalWritten;
  UINT32 Capacity;
  UINT8  Data[MU_RING_LOG_CAPACITY];
} MU_RING_LOG;

STATIC volatile MU_RING_LOG *mRingLog     = NULL;
STATIC volatile MU_RING_LOG *mLiveRingLog = NULL;
STATIC BOOLEAN               mProbed      = FALSE;

STATIC
VOID
ProbeRingLogs (
  VOID
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR_EX ResvRegion;
  ARM_MEMORY_REGION_DESCRIPTOR_EX KernelLogRegion;

  if (mProbed) {
    return;
  }
  mProbed = TRUE;

  if (!EFI_ERROR (LocateMemoryMapAreaByName ("UEFI RESV", &ResvRegion)) &&
      ResvRegion.Address != 0 &&
      ResvRegion.Length >= sizeof (MU_RING_LOG)) {
    mRingLog = (volatile MU_RING_LOG *)(UINTN)ResvRegion.Address;
  }

  if (!EFI_ERROR (LocateMemoryMapAreaByName ("Kernel Log", &KernelLogRegion)) &&
      KernelLogRegion.Address != 0 &&
      KernelLogRegion.Length >= MU_KERNEL_LOG_MIN_SIZE) {
    mLiveRingLog = (volatile MU_RING_LOG *)(UINTN)(KernelLogRegion.Address + MU_LIVE_RING_OFFSET);
  }
}

STATIC
VOID
FlushRingRange (
  IN volatile MU_RING_LOG *Ring,
  IN UINT32                StartIdx,
  IN UINTN                 Count
  )
{
  WriteBackDataCacheRange ((VOID *)(UINTN)Ring, 16U);

  if (Count == 0U) {
    return;
  }

  if (Count >= MU_RING_LOG_CAPACITY) {
    WriteBackDataCacheRange ((VOID *)(UINTN)Ring->Data, MU_RING_LOG_CAPACITY);
    return;
  }

  UINTN TailLen = (UINTN)MU_RING_LOG_CAPACITY - (UINTN)StartIdx;
  if (Count <= TailLen) {
    WriteBackDataCacheRange ((VOID *)(UINTN)&Ring->Data[StartIdx], Count);
  } else {
    WriteBackDataCacheRange ((VOID *)(UINTN)&Ring->Data[StartIdx], TailLen);
    WriteBackDataCacheRange ((VOID *)(UINTN)Ring->Data, Count - TailLen);
  }
}

STATIC
VOID
AppendToRing (
  IN volatile MU_RING_LOG *Ring,
  IN CONST UINT8          *Buffer,
  IN UINTN                 Bytes,
  IN BOOLEAN               AllowSealedSkip
  )
{
  UINT32 StartIdx;
  UINTN  Idx;

  if (Ring == NULL) {
    return;
  }

  if (AllowSealedSkip && Ring->Magic == MU_RING_LOG_SEALED_MAGIC) {
    return;
  }

  if (Ring->Magic != MU_RING_LOG_MAGIC ||
      Ring->Capacity != MU_RING_LOG_CAPACITY ||
      Ring->WriteIdx >= MU_RING_LOG_CAPACITY) {
    Ring->Magic        = MU_RING_LOG_MAGIC;
    Ring->WriteIdx     = 0U;
    Ring->TotalWritten = 0U;
    Ring->Capacity     = MU_RING_LOG_CAPACITY;
  }

  StartIdx = Ring->WriteIdx;
  for (Idx = 0; Idx < Bytes; Idx++) {
    UINT32 Pos = Ring->WriteIdx;
    Ring->Data[Pos] = Buffer[Idx];
    Pos++;
    if (Pos >= MU_RING_LOG_CAPACITY) {
      Pos = 0U;
    }
    Ring->WriteIdx = Pos;
    Ring->TotalWritten++;
  }

  FlushRingRange (Ring, StartIdx, Bytes);
}

RETURN_STATUS
EFIAPI
SerialPortInitialize (
  VOID
  )
{
  return RETURN_SUCCESS;
}

UINTN
EFIAPI
SerialPortWrite (
  IN UINT8 *Buffer,
  IN UINTN  Bytes
  )
{
  BOOLEAN IntState;

  if (Buffer == NULL || Bytes == 0U) {
    return 0U;
  }

  IntState = ArmGetInterruptState ();
  if (IntState) {
    ArmDisableInterrupts ();
  }

  ProbeRingLogs ();

  AppendToRing (mRingLog, Buffer, Bytes, FALSE);
  AppendToRing (mLiveRingLog, Buffer, Bytes, TRUE);

  if (IntState) {
    ArmEnableInterrupts ();
  }

  return Bytes;
}

UINTN
EFIAPI
SerialPortRead (
  OUT UINT8 *Buffer,
  IN  UINTN  Bytes
  )
{
  (VOID)Buffer;
  (VOID)Bytes;
  return 0U;
}

BOOLEAN
EFIAPI
SerialPortPoll (
  VOID
  )
{
  return FALSE;
}

UINTN
EFIAPI
SerialPortControl (
  IN UINTN Arg,
  IN UINTN Param
  )
{
  (VOID)Arg;
  (VOID)Param;
  return 0U;
}

EFI_STATUS
EFIAPI
SerialPortSetAttributes (
  IN OUT UINT64             *BaudRate,
  IN OUT UINT32             *ReceiveFifoDepth,
  IN OUT UINT32             *Timeout,
  IN OUT EFI_PARITY_TYPE    *Parity,
  IN OUT UINT8              *DataBits,
  IN OUT EFI_STOP_BITS_TYPE *StopBits
  )
{
  (VOID)BaudRate;
  (VOID)ReceiveFifoDepth;
  (VOID)Timeout;
  (VOID)Parity;
  (VOID)DataBits;
  (VOID)StopBits;
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
SerialPortGetControl (
  OUT UINT32 *Control
  )
{
  (VOID)Control;
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
SerialPortSetControl (
  IN UINT32 Control
  )
{
  (VOID)Control;
  return EFI_UNSUPPORTED;
}
