/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_WIFI_REPORT_H
#define HOUJI_WIFI_REPORT_H

#include <stdint.h>
#include <stddef.h>

#define HOUJI_WIFI_REPORT_VERSION  5u
#define HOUJI_WIFI_REPORT_BYTES    168u
#define HOUJI_WIFI_RAIL_MASK_10    0x3ffu
#define HOUJI_WIFI_CLK_MASK        4095u
#define HOUJI_WIFI_HANDOFF_MAGIC   0x584e554cu  /* "XNUL" */
#define HOUJI_WIFI_PCI_ID_WCN7850  0x110717cbu

/*
 * 168-byte little-endian UEFI -> XNU PCIe0/WCN7850 handoff report.
 * Matches gwl_report_handoff() in patches/xnu/houji-wifi-native.patch.
 *
 * Key validated offsets:
 *   +0   version      == 5
 *   +4   stage        == 16 (link up) or 18 (inherited post-resource fastpath)
 *   +8   magic/detail == 0x584e554c ("XNUL") for stage 18
 *   +12  error        == 0
 *   +16  suberror     == 0
 *   +20  fault        == 0
 *   +32  rails_mask   == 0x3ff (10 Xiaomi 14 SM8650 rails incl. ldok6)
 *   +36  clocks_mask  == 0xfff (4095)
 *   +40  phy_status   (bit 6 == 0, != 0xffffffff)
 *   +44  ltssm        (bit 29 set when stage == 16)
 *   +48  link_status  (bit 10 set when stage == 16)
 *   +52  pci_id       (0x110717cb for stage == 16; 0 for stage == 18)
 *   +56  pci_cmd      (bit 2 clear for stage == 16; 0 for stage == 18)
 *   +72  wlan_gpio    (bits [1:0] == 3 for stage == 18)
 *   +76  ep_vendor    ((val & 0xffff) == 0x17cb for stage == 18)
 *   +96  perst_gpio   (((val >> 16) & 0x23c) == 0x200 && (val & 3) == 0)
 *   +108 fastpath_ok  == 1 for stage == 18
 */
struct houji_wifi_report {
  uint32_t words[42];
};

_Static_assert(sizeof(struct houji_wifi_report) == HOUJI_WIFI_REPORT_BYTES,
               "houji_wifi_report must be exactly 168 bytes");

#define HOUJI_ADT_ABSENT   0
#define HOUJI_ADT_PRESENT  1
#define HOUJI_ADT_INVALID  (-1)

static inline uint32_t
houji_adt_u32(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int
houji_adt_streq(const uint8_t *field32, const char *want)
{
  for (size_t i = 0; i < 32; ++i) {
    char c = (char)field32[i];
    if (c != want[i]) return 0;
    if (c == '\0') return 1;
  }
  return 0;
}

/*
 * Walk a flattened little-endian Apple Device Tree to locate a fixed-size
 * property slot (e.g. /chosen/houji-wifi-pcie, 168 bytes).
 */
static inline int
houji_adt_walk_slot(const uint8_t *buf, size_t total, size_t *cursor,
                    size_t want_len, const char *want_prop,
                    size_t *out_offset, int *found)
{
  if (*cursor + 8 > total) return HOUJI_ADT_INVALID;
  uint32_t nprops = houji_adt_u32(buf + *cursor);
  uint32_t nchildren = houji_adt_u32(buf + *cursor + 4);
  *cursor += 8;
  for (uint32_t i = 0; i < nprops; ++i) {
    if (*cursor + 36 > total) return HOUJI_ADT_INVALID;
    const uint8_t *key = buf + *cursor;
    uint32_t sz = houji_adt_u32(buf + *cursor + 32) & 0x00ffffffu;
    size_t val_off = *cursor + 36;
    size_t padded = (sz + 3u) & ~3u;
    if (val_off + padded > total) return HOUJI_ADT_INVALID;
    if (houji_adt_streq(key, want_prop)) {
      if (*found || sz != want_len) return HOUJI_ADT_INVALID;
      *out_offset = val_off;
      *found = 1;
    }
    *cursor = val_off + padded;
  }
  for (uint32_t c = 0; c < nchildren; ++c) {
    int rc = houji_adt_walk_slot(buf, total, cursor, want_len, want_prop, out_offset, found);
    if (rc < 0) return rc;
  }
  return *found ? HOUJI_ADT_PRESENT : HOUJI_ADT_ABSENT;
}

static inline int
houji_adt_find_slot(const void *tree, size_t tree_size, size_t want_len,
                    const char *want_prop, size_t *out_offset)
{
  size_t cursor = 0;
  int found = 0;
  int rc = houji_adt_walk_slot((const uint8_t *)tree, tree_size, &cursor,
                               want_len, want_prop, out_offset, &found);
  if (rc < 0 || cursor != tree_size) return HOUJI_ADT_INVALID;
  return rc;
}

#endif /* HOUJI_WIFI_REPORT_H */
