/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* XNU VFS firmware loader for WCN7850 Bluetooth TLV/NVM blobs under /private/var/ngpu/firmware/. */
#ifndef HOUJI_BLUETOOTH_FIRMWARE_H
#define HOUJI_BLUETOOTH_FIRMWARE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void *houji_bt_mem_alloc(size_t size);
void houji_bt_mem_free(void *ptr, size_t size);

bool houji_bt_firmware_exists(const char *relpath);
int houji_bt_firmware_read(const char *name, const uint8_t **out_data, size_t *out_size);
void houji_bt_firmware_free(const uint8_t *data, size_t size);

#ifdef __cplusplus
}
#endif

#endif
