/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_FIRMWARE_H
#define HOUJI_FIRMWARE_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* ADSP worker only. Read the device's own modem_a and modemfirmware_a, never a host-supplied or
 * alternate-slot image. Only ADSP and MPSS images and their DTBs are accepted. */
int houji_fw_open(const char *name, void **handle, uint64_t *size);
int houji_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void houji_fw_close(void *handle);
int houji_mpss_file_open(const char *rel_path, void **handle, uint64_t *size);
int houji_mpss_file_read(void *handle, uint64_t offset, void *to, size_t length);
void houji_mpss_file_close(void *handle);
/* UFS transport: nonzero success, no writes. Each request stays in the
 * selected firmware partition, with at most 32 4-KiB blocks per transfer. */
int houji_modem_partition(uint64_t *blocks);
int houji_fw_partition(int mpss, uint64_t *blocks);
int houji_fw_blocks(int mpss, uint64_t relative_lba, uint32_t blocks, void *to);
void houji_modem_status(unsigned *stage, uint32_t *result, uint32_t *sense);
#ifdef __cplusplus
}
#endif
#endif
