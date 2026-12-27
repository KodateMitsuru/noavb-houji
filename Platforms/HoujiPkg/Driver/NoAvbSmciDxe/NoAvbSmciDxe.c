/** @file
  Clean-room GPL-3.0 ARM64 QTEE SMCInvoke + SHMBridge + QSEECOM-compat DXE
  driver for Xiaomi 14 (houji / SM8650).

  Based on the public Linux kernel qcom_scm / qcom_tzmem / smcinvoke / qcomtee
  SMC wire protocol:
    - QCOM_SCM_MP_SHM_BRIDGE_CREATE (0x02000C1E) / DELETE (0x02000C1D)
    - SMCINVOKE_INVOKE_CMD (0x32000600, ParamId 0x224)
    - SMCINVOKE_CB_RSP_CMD (0x32000601, ParamId 0x22)
    - IRootEnv (handle 1) -> QCOMTEE_ROOT_OP_REG_WITH_CREDENTIALS (op 5)
    - IClientEnv -> CAppClient (0x97) -> "keymaster64" -> CKMHal (150)

  Copyright (c) 2026 KodateMitsuru
  SPDX-License-Identifier: GPL-3.0-or-later
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/EFIScm.h>
#include <Protocol/EFIQseecom.h>

/* ARM SMCCC / Qualcomm QTEE SMC constants (from Linux qcom_scm / qcom_tzmem) */
#define ARM_SMCCC_SMC64                    0x40000000U
#define ARM_SMCCC_FAST_CALL                0x80000000U

#define QCOM_SCM_MP_SHM_BRIDGE_DELETE      0x02000C1DU
#define QCOM_SCM_MP_SHM_BRIDGE_CREATE      0x02000C1EU
#define QCOM_SCM_PERM_RW                   0x6ULL
#define QCOM_SCM_VMID_HLOS                 0x3ULL
#define QCOM_SHM_BRIDGE_NUM_VM_SHIFT       9U

#define SMCINVOKE_INVOKE_CMD               0x32000600U
#define SMCINVOKE_CB_RSP_CMD               0x32000601U
#define SMCINVOKE_INVOKE_PARAM_ID          0x00000224U /* 4 args: RW_BUF, VAL, RW_BUF, VAL */
#define SMCINVOKE_CB_RSP_PARAM_ID          0x00000022U /* 2 args: RW_BUF, VAL */

#define SMCINVOKE_RESULT_INVOKE_DONE       0ULL
#define SMCINVOKE_RESULT_INBOUND_REQ       3ULL

#define SMCINVOKE_ROOT_HANDLE              1U
#define SMCINVOKE_LOCAL_CRED_HANDLE        0x80000001U
#define QCOMTEE_ROOT_OP_REG_AS_CLIENT      1U
#define QCOMTEE_ROOT_OP_REG_WITH_CREDS     5U

#define CAPPCLIENT_UID                     0x97U
#define CKMHAL_UID                         150U

#define SHM_TOTAL_PAGES                    16U /* 64 KiB */
#define SHM_TOTAL_BYTES                    (SHM_TOTAL_PAGES * EFI_PAGE_SIZE)
#define SHM_INBOUND_OFFSET                 0x0000U
#define SHM_INBOUND_MAX                    0x8000U /* 32 KiB */
#define SHM_OUTBOUND_OFFSET                0x8000U
#define SHM_OUTBOUND_SIZE                  0x2000U /*  8 KiB */
#define SHM_EXTARGS_OFFSET                 0xA000U

#define ObjectCounts_numBI(k)              (((k) >> 0) & 0xFU)
#define ObjectCounts_numBO(k)              (((k) >> 4) & 0xFU)
#define ObjectCounts_numOI(k)              (((k) >> 8) & 0xFU)
#define ObjectCounts_numOO(k)              (((k) >> 12) & 0xFU)
#define ObjectCounts_pack(bi,bo,oi,oo)     ((UINT32)((bi) | ((bo) << 4) | ((oi) << 8) | ((oo) << 12)))

#define Object_OP_Retain                   0x0000FFFEU
#define Object_OP_Release                  0x0000FFFFU

typedef struct {
  UINT32 TzHandle;
  UINT32 Op;
  UINT32 Counts;
} __attribute__((packed)) SMCINVOKE_MSG_HDR;

typedef struct {
  INT32  Result;
  UINT32 TzHandle;
  UINT32 Op;
  UINT32 Counts;
} __attribute__((packed)) SMCINVOKE_CB_HDR;

typedef union {
  struct {
    UINT32 Offset;
    UINT32 Size;
  } B;
  UINT32 Handle;
  UINT64 Raw;
} __attribute__((packed)) SMCINVOKE_TZ_ARG;

typedef struct {
  VOID  *Ptr;
  UINTN  Size;
} SMCI_BUF;

typedef union {
  SMCI_BUF Buf;
  struct {
    INT32 (*Invoke)(VOID *Ctx, UINT32 Op, VOID *Args, UINT32 Counts);
    VOID  *Context;
  } Obj;
} SMCI_ARG;

STATIC UINT8    *mShmBuf          = NULL;
STATIC UINT64    mShmBridgeHandle = 0;
STATIC BOOLEAN   mShmBridgeActive = FALSE;
STATIC UINT32    mClientEnvHandle = 0;
STATIC EFI_EVENT mEbsEvent        = NULL;

STATIC
INT64
ArmSmc64Call (
  IN  UINT32  SmcId,
  IN  UINT32  ParamId,
  IN  UINT64  Arg0,
  IN  UINT64  Arg1,
  IN  UINT64  Arg2,
  IN  UINT64  Arg3,
  OUT UINT64  Results[SCM_MAX_NUM_RESULTS] OPTIONAL
  )
{
  register UINT64 x0 __asm__("x0") = (UINT64)(SmcId | ARM_SMCCC_SMC64);
  register UINT64 x1 __asm__("x1") = (UINT64)ParamId;
  register UINT64 x2 __asm__("x2") = Arg0;
  register UINT64 x3 __asm__("x3") = Arg1;
  register UINT64 x4 __asm__("x4") = Arg2;
  register UINT64 x5 __asm__("x5") = Arg3;
  register UINT64 x6 __asm__("x6") = 0;

  do {
    __asm__ volatile (
      "dsb sy\n"
      "isb\n"
      "smc #0\n"
      : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6)
      :
      : "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
    );
  } while ((INT32)x0 > 0); /* QCOM_SCM_INTERRUPTED */

  if (Results != NULL) {
    Results[0] = x1;
    Results[1] = x2;
    Results[2] = x3;
    Results[3] = x6;
  }

  return (INT64)(INT32)x0;
}

STATIC
EFI_STATUS
EFIAPI
NoAvbScmSipSysCall (
  IN  QCOM_SCM_PROTOCOL  *This,
  IN  UINT32              SmcId,
  IN  UINT32              ParamId,
  IN  UINT64              Parameters[SCM_MAX_NUM_PARAMETERS],
  OUT UINT64              Results[SCM_MAX_NUM_RESULTS]
  )
{
  UINT32 NumArgs = ParamId & 0xFU;
  UINT64 A0 = 0, A1 = 0, A2 = 0, A3 = 0;
  INT64  Ret;

  (VOID)This;

  if (NumArgs > SCM_MAX_NUM_PARAMETERS) {
    return EFI_INVALID_PARAMETER;
  }

  if (Parameters != NULL) {
    if (NumArgs > 0) A0 = Parameters[0];
    if (NumArgs > 1) A1 = Parameters[1];
    if (NumArgs > 2) A2 = Parameters[2];
    if (NumArgs == 4) {
      A3 = Parameters[3];
    } else if (NumArgs > 4) {
      if (mShmBuf == NULL) {
        return EFI_NOT_READY;
      }
      UINT64 *Ext = (UINT64 *)(mShmBuf + SHM_EXTARGS_OFFSET);
      ZeroMem (Ext, 7 * sizeof (UINT64));
      for (UINT32 i = 3; i < NumArgs; i++) {
        Ext[i - 3] = Parameters[i];
      }
      WriteBackDataCacheRange (Ext, 7 * sizeof (UINT64));
      A3 = (UINT64)(UINTN)Ext;
    }
  }

  Ret = ArmSmc64Call (SmcId, ParamId, A0, A1, A2, A3, Results);
  return (Ret == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

STATIC
VOID
HandleLocalCallback (
  IN OUT UINT8  *OutBuf
  )
{
  SMCINVOKE_CB_HDR *CbHdr = (SMCINVOKE_CB_HDR *)OutBuf;
  UINT32 Op = CbHdr->Op & 0xFFFFU;

  if (Op == Object_OP_Retain || Op == Object_OP_Release) {
    CbHdr->Result = 0;
    return;
  }

  /* Empty/default response for ICredentials queries during UEFI ClientEnv registration */
  UINT32 nBI = ObjectCounts_numBI (CbHdr->Counts);
  UINT32 nBO = ObjectCounts_numBO (CbHdr->Counts);
  SMCINVOKE_TZ_ARG *Args = (SMCINVOKE_TZ_ARG *)(OutBuf + sizeof (SMCINVOKE_CB_HDR));
  for (UINT32 i = 0; i < nBO; i++) {
    Args[nBI + i].B.Size = 0;
  }
  CbHdr->Result = 0;
}

STATIC
INT32
SmciInvokeRaw (
  IN     UINT32    TzHandle,
  IN     UINT32    Op,
  IN OUT SMCI_ARG *Args,
  IN     UINT32    Counts
  )
{
  UINT32 nBI = ObjectCounts_numBI (Counts);
  UINT32 nBO = ObjectCounts_numBO (Counts);
  UINT32 nOI = ObjectCounts_numOI (Counts);
  UINT32 nOO = ObjectCounts_numOO (Counts);
  UINT32 TotalArgs = nBI + nBO + nOI + nOO;
  UINT32 HeaderBytes = (UINT32)sizeof (SMCINVOKE_MSG_HDR) + TotalArgs * (UINT32)sizeof (SMCINVOKE_TZ_ARG);
  UINT32 Offset = (HeaderBytes + 7U) & ~7U;
  UINT8 *InBuf = mShmBuf + SHM_INBOUND_OFFSET;
  UINT8 *OutBuf = mShmBuf + SHM_OUTBOUND_OFFSET;
  SMCINVOKE_MSG_HDR *Hdr = (SMCINVOKE_MSG_HDR *)InBuf;
  SMCINVOKE_TZ_ARG  *TzArgs = (SMCINVOKE_TZ_ARG *)(InBuf + sizeof (SMCINVOKE_MSG_HDR));
  UINT64 Results[SCM_MAX_NUM_RESULTS] = {0};
  INT64  SmcRet;

  if (mShmBuf == NULL || !mShmBridgeActive) {
    return -1;
  }

  ZeroMem (InBuf, SHM_INBOUND_MAX);
  ZeroMem (OutBuf, SHM_OUTBOUND_SIZE);

  Hdr->TzHandle = TzHandle;
  Hdr->Op       = Op;
  Hdr->Counts   = Counts;

  /* Marshal BI */
  for (UINT32 i = 0; i < nBI; i++) {
    UINT32 Sz = (UINT32)Args[i].Buf.Size;
    if (Offset + Sz > SHM_INBOUND_MAX) {
      return -2;
    }
    if (Sz > 0 && Args[i].Buf.Ptr != NULL) {
      CopyMem (InBuf + Offset, Args[i].Buf.Ptr, Sz);
    }
    TzArgs[i].B.Offset = Offset;
    TzArgs[i].B.Size   = Sz;
    Offset = (Offset + Sz + 7U) & ~7U;
  }

  /* Marshal BO */
  for (UINT32 i = 0; i < nBO; i++) {
    UINT32 Idx = nBI + i;
    UINT32 Sz  = (UINT32)Args[Idx].Buf.Size;
    if (Offset + Sz > SHM_INBOUND_MAX) {
      return -2;
    }
    TzArgs[Idx].B.Offset = Offset;
    TzArgs[Idx].B.Size   = Sz;
    Offset = (Offset + Sz + 7U) & ~7U;
  }

  /* Marshal OI */
  for (UINT32 i = 0; i < nOI; i++) {
    UINT32 Idx = nBI + nBO + i;
    TzArgs[Idx].Handle = (UINT32)(UINTN)Args[Idx].Obj.Context;
  }

  UINT32 InLen = (Offset + 4095U) & ~4095U;
  if (InLen < 4096U) {
    InLen = 4096U;
  }

  WriteBackDataCacheRange (InBuf, InLen);
  WriteBackDataCacheRange (OutBuf, SHM_OUTBOUND_SIZE);

  SmcRet = ArmSmc64Call (
             SMCINVOKE_INVOKE_CMD,
             SMCINVOKE_INVOKE_PARAM_ID,
             (UINT64)(UINTN)InBuf,
             (UINT64)InLen,
             (UINT64)(UINTN)OutBuf,
             (UINT64)SHM_OUTBOUND_SIZE,
             Results
             );

  /* Service any QTEE inbound callback requests (SMCINVOKE_RESULT_INBOUND_REQ == 3) */
  for (UINT32 Loop = 0; SmcRet == 0 && Results[1] == SMCINVOKE_RESULT_INBOUND_REQ && Loop < 16U; Loop++) {
    InvalidateDataCacheRange (OutBuf, SHM_OUTBOUND_SIZE);
    HandleLocalCallback (OutBuf);
    WriteBackDataCacheRange (OutBuf, SHM_OUTBOUND_SIZE);

    SmcRet = ArmSmc64Call (
               SMCINVOKE_CB_RSP_CMD,
               SMCINVOKE_CB_RSP_PARAM_ID,
               (UINT64)(UINTN)OutBuf,
               (UINT64)SHM_OUTBOUND_SIZE,
               0,
               0,
               Results
               );
  }

  InvalidateDataCacheRange (InBuf, InLen);
  InvalidateDataCacheRange (OutBuf, SHM_OUTBOUND_SIZE);

  if (SmcRet != 0) {
    DEBUG ((DEBUG_ERROR, "NoAvbSmci: SMC failed ret=%ld h=0x%x op=%u r0=0x%lx r1=0x%lx\n",
            SmcRet, TzHandle, Op, Results[0], Results[1]));
    return -3;
  }

  if (Results[1] != SMCINVOKE_RESULT_INVOKE_DONE || (INT32)Results[0] != 0) {
    DEBUG ((DEBUG_ERROR, "NoAvbSmci: invoke err=%d rsp_type=%lu (h=0x%x op=%u)\n",
            (INT32)Results[0], Results[1], TzHandle, Op));
    return ((INT32)Results[0] != 0) ? (INT32)Results[0] : -4;
  }

  /* Unmarshal BO */
  for (UINT32 i = 0; i < nBO; i++) {
    UINT32 Idx = nBI + i;
    UINT32 OutOff = TzArgs[Idx].B.Offset;
    UINT32 OutSz  = TzArgs[Idx].B.Size;
    if (OutOff + OutSz <= InLen && Args[Idx].Buf.Ptr != NULL) {
      UINT32 CopySz = (OutSz <= Args[Idx].Buf.Size) ? OutSz : (UINT32)Args[Idx].Buf.Size;
      if (CopySz > 0) {
        CopyMem (Args[Idx].Buf.Ptr, InBuf + OutOff, CopySz);
      }
      Args[Idx].Buf.Size = CopySz;
    }
  }

  /* Unmarshal OO */
  for (UINT32 i = 0; i < nOO; i++) {
    UINT32 Idx = nBI + nBO + nOI + i;
    Args[Idx].Obj.Invoke  = NULL;
    Args[Idx].Obj.Context = (VOID *)(UINTN)TzArgs[Idx].Handle;
  }

  return 0;
}

STATIC
INT32
SmciObjectInvokeAdapter (
  IN     VOID   *Ctx,
  IN     UINT32  Op,
  IN OUT VOID   *Args,
  IN     UINT32  Counts
  )
{
  return SmciInvokeRaw ((UINT32)(UINTN)Ctx, Op, (SMCI_ARG *)Args, Counts);
}

STATIC
EFI_STATUS
EnsureShmBridge (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS Phys = 0;
  UINT64               Results[SCM_MAX_NUM_RESULTS] = {0};
  INT64                Ret;
  EFI_STATUS           Status;

  if (mShmBridgeActive && mShmBuf != NULL) {
    return EFI_SUCCESS;
  }

  if (mShmBuf == NULL) {
    Status = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, SHM_TOTAL_PAGES, &Phys);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "NoAvbSmci: AllocatePages failed: %r\n", Status));
      return Status;
    }
    mShmBuf = (UINT8 *)(UINTN)Phys;
    ZeroMem (mShmBuf, SHM_TOTAL_BYTES);
    WriteBackDataCacheRange (mShmBuf, SHM_TOTAL_BYTES);
  } else {
    Phys = (EFI_PHYSICAL_ADDRESS)(UINTN)mShmBuf;
  }

  DEBUG ((DEBUG_WARN, "NoAvbSmci: calling SHM_BRIDGE_CREATE phys=0x%lx size=0x%x\n",
          (UINT64)Phys, SHM_TOTAL_BYTES));

  Ret = ArmSmc64Call (
          QCOM_SCM_MP_SHM_BRIDGE_CREATE,
          0x00000004U,
          (Phys & ~0xFFFULL) | QCOM_SCM_PERM_RW,
          (Phys & ~0xFFFULL) | QCOM_SCM_PERM_RW,
          ((UINT64)SHM_TOTAL_BYTES & ~0xFFFULL) | (1ULL << QCOM_SHM_BRIDGE_NUM_VM_SHIFT),
          QCOM_SCM_VMID_HLOS,
          Results
          );
  if (Ret == 0 && Results[0] == 0) {
    mShmBridgeHandle = Results[1];
    mShmBridgeActive = TRUE;
    DEBUG ((DEBUG_WARN, "NoAvbSmci: SHMBridge created phys=0x%lx handle=0x%lx\n",
            (UINT64)Phys, mShmBridgeHandle));
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_ERROR, "NoAvbSmci: SHMBridge create failed ret=%ld r0=0x%lx r1=0x%lx\n",
          Ret, Results[0], Results[1]));
  return EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
EnsureClientEnv (
  OUT UINT32 *OutClientEnv
  )
{
  SMCI_ARG   Args[2];
  INT32      Err;
  EFI_STATUS Status;

  Status = EnsureShmBridge ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (mClientEnvHandle != 0) {
    *OutClientEnv = mClientEnvHandle;
    return EFI_SUCCESS;
  }

  /* 1. Try QCOMTEE_ROOT_OP_REG_WITH_CREDS (op=5, 1 OI=Object_NULL(0) + 1 OO) on root handle 1 */
  ZeroMem (Args, sizeof (Args));
  Args[0].Obj.Context = (VOID *)(UINTN)0U;
  Err = SmciInvokeRaw (
          SMCINVOKE_ROOT_HANDLE,
          QCOMTEE_ROOT_OP_REG_WITH_CREDS,
          Args,
          ObjectCounts_pack (0, 0, 1, 1)
          );
  if (Err != 0) {
    /* 2. Fallback: QCOMTEE_ROOT_OP_REG_AS_CLIENT (op=1, 1 BI + 1 OO) */
    UINT8 EmptyCred[16];
    ZeroMem (EmptyCred, sizeof (EmptyCred));
    ZeroMem (Args, sizeof (Args));
    Args[0].Buf.Ptr  = EmptyCred;
    Args[0].Buf.Size = sizeof (EmptyCred);
    Err = SmciInvokeRaw (
            SMCINVOKE_ROOT_HANDLE,
            QCOMTEE_ROOT_OP_REG_AS_CLIENT,
            Args,
            ObjectCounts_pack (1, 0, 0, 1)
            );
  }

  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "NoAvbSmci: EnsureClientEnv failed: %d\n", Err));
    return EFI_LOAD_ERROR;
  }

  mClientEnvHandle = (UINT32)(UINTN)Args[1].Obj.Context;
  *OutClientEnv = mClientEnvHandle;
  DEBUG ((DEBUG_WARN, "NoAvbSmci: ClientEnv handle=0x%x\n", mClientEnvHandle));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
NoAvbQseecomStartApp (
  IN  QCOM_QSEECOM_PROTOCOL  *This,
  IN  CHAR8                  *AppName,
  OUT UINT32                 *Handle
  )
{
  SMCI_ARG    Args[2];
  UINT32      ClientEnvHandle = 0;
  UINT32      Uid;
  UINT32      AppClientHandle = 0;
  UINT32      AppOpenerHandle = 0;
  UINT32      KmHalHandle     = 0;
  CONST CHAR8 *DistName       = "keymaster64";
  INT32       Err;
  EFI_STATUS  Status;

  (VOID)This;

  if (AppName == NULL || Handle == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Status = EnsureClientEnv (&ClientEnvHandle);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  /* 1. IClientEnv_open(ClientEnv, CAppClient_UID=0x97) -> AppClient */
  ZeroMem (Args, sizeof (Args));
  Uid = CAPPCLIENT_UID;
  Args[0].Buf.Ptr  = &Uid;
  Args[0].Buf.Size = sizeof (Uid);
  Err = SmciInvokeRaw (ClientEnvHandle, 0, Args, ObjectCounts_pack (1, 0, 0, 1));
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "NoAvbSmci: IClientEnv_open(CAppClient) failed: %d\n", Err));
    return EFI_LOAD_ERROR;
  }
  AppClientHandle = (UINT32)(UINTN)Args[1].Obj.Context;

  /* 2. IAppClient_getAppObject(AppClient, "keymaster64") -> AppOpener */
  ZeroMem (Args, sizeof (Args));
  Args[0].Buf.Ptr  = (VOID *)DistName;
  Args[0].Buf.Size = AsciiStrLen (DistName);
  Err = SmciInvokeRaw (AppClientHandle, 0, Args, ObjectCounts_pack (1, 0, 0, 1));
  if (Err != 0) {
    ZeroMem (Args, sizeof (Args));
    Args[0].Buf.Ptr  = (VOID *)AppName;
    Args[0].Buf.Size = AsciiStrLen (AppName);
    Err = SmciInvokeRaw (AppClientHandle, 0, Args, ObjectCounts_pack (1, 0, 0, 1));
  }
  (VOID)SmciInvokeRaw (AppClientHandle, Object_OP_Release, NULL, 0);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "NoAvbSmci: IAppClient_getAppObject(%a) failed: %d\n", AppName, Err));
    return EFI_NOT_FOUND;
  }
  AppOpenerHandle = (UINT32)(UINTN)Args[1].Obj.Context;

  /* 3. IOpener_open(AppOpener, CKMHal_UID=150) -> KmHal */
  ZeroMem (Args, sizeof (Args));
  Uid = CKMHAL_UID;
  Args[0].Buf.Ptr  = &Uid;
  Args[0].Buf.Size = sizeof (Uid);
  Err = SmciInvokeRaw (AppOpenerHandle, 0, Args, ObjectCounts_pack (1, 0, 0, 1));
  (VOID)SmciInvokeRaw (AppOpenerHandle, Object_OP_Release, NULL, 0);
  if (Err != 0) {
    DEBUG ((DEBUG_ERROR, "NoAvbSmci: IOpener_open(CKMHal) failed: %d\n", Err));
    return EFI_LOAD_ERROR;
  }
  KmHalHandle = (UINT32)(UINTN)Args[1].Obj.Context;

  *Handle = KmHalHandle;
  DEBUG ((DEBUG_WARN, "NoAvbSmci: KeyMint handle=0x%x ready\n", KmHalHandle));
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
NoAvbQseecomShutdownApp (
  IN QCOM_QSEECOM_PROTOCOL  *This,
  IN UINT32                  Handle
  )
{
  (VOID)This;
  if (Handle != 0) {
    (VOID)SmciInvokeRaw (Handle, Object_OP_Release, NULL, 0);
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
NoAvbQseecomSendCmd (
  IN     QCOM_QSEECOM_PROTOCOL  *This,
  IN     UINT32                  Handle,
  IN     UINT8                  *SendBuf,
  IN     UINT32                  SBufLen,
  IN OUT UINT8                  *RspBuf,
  IN     UINT32                  RBufLen
  )
{
  SMCI_ARG Args[2];
  INT32    Err;

  (VOID)This;

  if (Handle == 0 || SendBuf == NULL || RspBuf == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Args, sizeof (Args));
  Args[0].Buf.Ptr  = SendBuf;
  Args[0].Buf.Size = SBufLen;
  Args[1].Buf.Ptr  = RspBuf;
  Args[1].Buf.Size = RBufLen;

  Err = SmciInvokeRaw (Handle, 0, Args, ObjectCounts_pack (1, 1, 0, 0));
  return (Err == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

STATIC
EFI_STATUS
EFIAPI
NoAvbQseecomStartAppByGuid (
  IN  QCOM_QSEECOM_PROTOCOL  *This,
  IN  EFI_GUID               *EfiGuid,
  OUT UINT32                 *HandleId
  )
{
  (VOID)This; (VOID)EfiGuid; (VOID)HandleId;
  return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI StubScmSysCall (IN QCOM_SCM_PROTOCOL *This, IN OUT CONST VOID *Cmd)
{
  (VOID)This; (VOID)Cmd; return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI StubScmFastCall2 (IN QCOM_SCM_PROTOCOL *This, IN UINT32 Id, IN UINT32 P0, IN UINT32 P1)
{
  (VOID)This;
  return (ArmSmc64Call (Id | ARM_SMCCC_FAST_CALL, 0x2, P0, P1, 0, 0, NULL) == 0) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

STATIC EFI_STATUS EFIAPI StubScmGetVersion (IN QCOM_SCM_PROTOCOL *This, IN OUT UINT32 *Version)
{
  (VOID)This;
  if (Version != NULL) *Version = 0x00010000U;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI StubScmRegisterCb (IN QCOM_SCM_PROTOCOL *This, IN UINT32 ListenerId, IN QcomScmListenerCallbackPtr Cb, IN VOID *CbHandle, IN UINT8 *SharedBuf, IN UINTN SharedBufLen)
{
  (VOID)This; (VOID)ListenerId; (VOID)Cb; (VOID)CbHandle; (VOID)SharedBuf; (VOID)SharedBufLen;
  return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI StubScmSendCmd (IN QCOM_SCM_PROTOCOL *This, IN AppCmdType CmdId, IN UINT32 *AppId, IN OUT VOID *Req, IN UINTN ReqLen, IN OUT VOID *Rsp, IN UINTN RspLen)
{
  (VOID)This; (VOID)CmdId; (VOID)AppId; (VOID)Req; (VOID)ReqLen; (VOID)Rsp; (VOID)RspLen;
  return EFI_UNSUPPORTED;
}

STATIC EFI_STATUS EFIAPI StubScmEbs (IN QCOM_SCM_PROTOCOL *This)
{
  (VOID)This; return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI StubScmDeRegisterCb (IN QCOM_SCM_PROTOCOL *This, IN UINT32 ListenerId)
{
  (VOID)This; (VOID)ListenerId; return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI NoAvbScmGetClientEnv (IN QCOM_SCM_PROTOCOL *This, OUT VOID *ClientEnvObject)
{
  struct {
    INT32 (*Invoke)(VOID *, UINT32, VOID *, UINT32);
    VOID  *Context;
  } *Obj = ClientEnvObject;
  UINT32 ClientEnvHandle = 0;
  EFI_STATUS Status;

  (VOID)This;
  if (Obj == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  Status = EnsureClientEnv (&ClientEnvHandle);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Obj->Invoke  = SmciObjectInvokeAdapter;
  Obj->Context = (VOID *)(UINTN)ClientEnvHandle;
  return EFI_SUCCESS;
}

STATIC QCOM_SCM_PROTOCOL mNoAvbScmProtocol = {
  QCOM_SCM_PROTOCOL_REVISION,
  StubScmSysCall,
  StubScmFastCall2,
  StubScmGetVersion,
  StubScmRegisterCb,
  StubScmSendCmd,
  StubScmEbs,
  NoAvbScmSipSysCall,
  StubScmDeRegisterCb,
  NoAvbScmGetClientEnv,
  NoAvbScmSipSysCall
};

STATIC QCOM_QSEECOM_PROTOCOL mNoAvbQseecomProtocol = {
  QCOM_QSEECOM_PROTOCOL_REVISION,
  NoAvbQseecomStartApp,
  NoAvbQseecomShutdownApp,
  NoAvbQseecomSendCmd,
  NoAvbQseecomStartAppByGuid
};

STATIC
VOID
EFIAPI
NoAvbSmciExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID      *Context
  )
{
  (VOID)Event;
  (VOID)Context;

  if (mClientEnvHandle != 0) {
    (VOID)SmciInvokeRaw (mClientEnvHandle, Object_OP_Release, NULL, 0);
    mClientEnvHandle = 0;
  }

  if (mShmBridgeActive) {
    (VOID)ArmSmc64Call (
            QCOM_SCM_MP_SHM_BRIDGE_DELETE,
            0x00000001U,
            mShmBridgeHandle,
            0,
            0,
            0,
            NULL
            );
    mShmBridgeActive = FALSE;
  }
}

EFI_STATUS
EFIAPI
NoAvbSmciDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE Handle = NULL;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  (VOID)gBS->CreateEventEx (
               EVT_NOTIFY_SIGNAL,
               TPL_CALLBACK,
               NoAvbSmciExitBootServices,
               NULL,
               &gEfiEventExitBootServicesGuid,
               &mEbsEvent
               );

  DEBUG ((DEBUG_WARN, "NoAvbSmciDxe: installed (lazy SHMBridge)\n"));

  return gBS->InstallMultipleProtocolInterfaces (
                &Handle,
                &gQcomScmProtocolGuid,
                &mNoAvbScmProtocol,
                &gQcomQseecomProtocolGuid,
                &mNoAvbQseecomProtocol,
                NULL
                );
}
