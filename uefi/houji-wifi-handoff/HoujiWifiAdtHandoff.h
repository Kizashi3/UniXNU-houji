/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_WIFI_ADT_HANDOFF_H
#define HOUJI_WIFI_ADT_HANDOFF_H

#include "HoujiWifiReport.h"

/*
 * Invoked from UniXNU DarwinBoot.c after final ADT copy and before
 * ExitBootServices(). Locates the Xiaomi 14 WCN7850 UEFI handoff protocol,
 * prepares the 10 SM8650 power rails / clocks / PCIe0 link (or verifies
 * inherited post-resource state), and fills /chosen/houji-wifi-pcie (168 B).
 */
STATIC EFI_STATUS
HoujiWifiBindAdt (VOID *Tree, UINTN TreeSize)
{
  STATIC EFI_GUID Guid = {
    0xf5b737f6, 0x3b39, 0x438d,
    {0x84, 0xc0, 0x17, 0xcb, 0x11, 0x07, 0x00, 0x03}
  };
  STATIC CONST UINT8 Request[HOUJI_WIFI_REPORT_BYTES] = {'H', 'W', 'F', '1'};
  typedef struct {
    UINT64 Version;
    EFI_STATUS (EFIAPI *Prepare)(struct houji_wifi_report *, UINTN);
  } HOUJI_WIFI_PROTOCOL;

  HOUJI_WIFI_PROTOCOL *Protocol = NULL;
  struct houji_wifi_report Report;
  size_t Offset = 0;
  EFI_STATUS Status;

  int Slot = houji_adt_find_slot(Tree, (size_t)TreeSize, sizeof(Request),
                                 "houji-wifi-pcie", &Offset);
  if (Slot == HOUJI_ADT_ABSENT) {
    return EFI_NOT_FOUND;
  }
  if (Slot != HOUJI_ADT_PRESENT ||
      CompareMem((UINT8 *)Tree + Offset, Request, sizeof(Request)) != 0) {
    return EFI_COMPROMISED_DATA;
  }

  Status = gBS->LocateProtocol(&Guid, NULL, (VOID **)&Protocol);
  if (EFI_ERROR(Status)) {
    return Status;
  }
  if (Protocol == NULL || Protocol->Version != HOUJI_WIFI_REPORT_VERSION ||
      Protocol->Prepare == NULL) {
    return EFI_UNSUPPORTED;
  }

  ZeroMem(&Report, sizeof(Report));
  Status = Protocol->Prepare(&Report, sizeof(Report));
  if (Report.words[0] == HOUJI_WIFI_REPORT_VERSION) {
    CopyMem((UINT8 *)Tree + Offset, &Report, sizeof(Report));
  }
  return Status;
}

#endif /* HOUJI_WIFI_ADT_HANDOFF_H */
