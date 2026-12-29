/** @file
  NULL ArmTransferListLib implementation for platforms without TF-A Transfer List.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/ArmTransferListLib.h>

VOID
EFIAPI
TransferListDump (
  IN TRANSFER_LIST_HEADER  *TransferListHeader
  )
{
  (VOID)TransferListHeader;
}

TRANSFER_LIST_OPS
EFIAPI
TransferListCheckHeader (
  IN TRANSFER_LIST_HEADER  *TransferListHeader
  )
{
  (VOID)TransferListHeader;
  return TRANSFER_LIST_OPS_INVALID;
}

EFI_STATUS
EFIAPI
TransferListGetFromHobList (
  OUT TRANSFER_LIST_HEADER  **TransferList
  )
{
  if (TransferList != NULL) {
    *TransferList = NULL;
  }
  return EFI_NOT_FOUND;
}
