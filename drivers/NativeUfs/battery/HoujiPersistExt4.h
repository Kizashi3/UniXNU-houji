/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal read-only ext4 reader for Xiaomi 14 LUN 5 "persist" partition (/sensors/registry/...). */
#ifndef HOUJI_PERSIST_EXT4_H
#define HOUJI_PERSIST_EXT4_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t ino;
    uint32_t size;
    uint16_t mode;
} HoujiExt4Stat;

int houji_persist_ext4_init(void);
int houji_persist_ext4_stat(const char *path, HoujiExt4Stat *out);
int houji_persist_ext4_read(uint32_t ino, uint32_t offset, void *buf, uint32_t len, uint32_t *out_read);
/* Enumerate directory entries: call with *cursor=0; returns 1 with name_out/ino_out, 0 at EOF, <0 on err. */
int houji_persist_ext4_readdir(uint32_t dir_ino, uint32_t *cursor, char *name_out, uint32_t name_cap, uint32_t *ino_out);

#ifdef __cplusplus
}
#endif
#endif
