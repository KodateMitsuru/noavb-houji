/** @file
  Minimal no-op EFI_CLOCK_PROTOCOL / NPA provider for stage 2.

  Stage 1 already initialized clocks.  Provide the protocols with harmless
  success stubs so drivers that locate them do not reinitialize clock hardware.
**/
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/DebugLib.h>

STATIC CONST EFI_GUID mClockProtocolGuid = {
  0x241afae6, 0x885f, 0x4f6c, { 0xa7, 0xea, 0xc2, 0x8e, 0xab, 0x79, 0xc3, 0xe5 }
};

STATIC CONST EFI_GUID mNpaProtocolGuid = {
  0x79d6c870, 0x725e, 0x489e, { 0xa0, 0xa1, 0x27, 0xe7, 0xa5, 0xd0, 0xcb, 0x35 }
};

STATIC EFI_STATUS EFIAPI
StubClockCall (
  IN UINT64 This,
  IN UINT64 Arg1,
  IN UINT64 Arg2,
  IN UINT64 Arg3
  )
{
  (VOID)This;
  (VOID)Arg1;
  (VOID)Arg2;
  (VOID)Arg3;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
StubClockGetId (
  IN UINT64 This,
  IN UINT64 Name,
  IN UINT64 OutHandle,
  IN UINT64 Arg3
  )
{
  (VOID)This;
  (VOID)Name;
  (VOID)Arg3;
  if (OutHandle != 0) {
    *(UINT64 *)(UINTN)OutHandle = 0x1001;
  }
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
StubClockGetEnabled (
  IN UINT64 This,
  IN UINT64 Handle,
  IN UINT64 OutEnabled,
  IN UINT64 Arg3
  )
{
  (VOID)This;
  (VOID)Handle;
  (VOID)Arg3;
  if (OutEnabled != 0) {
    *(UINT8 *)(UINTN)OutEnabled = 1;
  }
  return EFI_SUCCESS;
}

STATIC UINT64 mClockProtocol[64];
STATIC UINT64 mNpaProtocol[64];

EFI_STATUS
EFIAPI
NoAvbClockStubInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable
  )
{
  UINTN      Index;
  EFI_STATUS Status;

  (VOID)SystemTable;

  mClockProtocol[0] = 0x0000000000010009ULL;
  for (Index = 1; Index < ARRAY_SIZE (mClockProtocol); Index++) {
    mClockProtocol[Index] = (UINT64)(UINTN)StubClockCall;
  }
  mClockProtocol[1] = (UINT64)(UINTN)StubClockGetId;
  mClockProtocol[4] = (UINT64)(UINTN)StubClockGetEnabled;

  mNpaProtocol[0] = 0x0000000000010000ULL;
  for (Index = 1; Index < ARRAY_SIZE (mNpaProtocol); Index++) {
    mNpaProtocol[Index] = (UINT64)(UINTN)StubClockCall;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &mClockProtocolGuid,
                  mClockProtocol,
                  &mNpaProtocolGuid,
                  mNpaProtocol,
                  NULL);
  DEBUG ((DEBUG_INFO, "NoAvbClockStub: install -> %r\n", Status));
  return Status;
}
