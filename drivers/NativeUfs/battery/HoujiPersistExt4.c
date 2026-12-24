/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "HoujiPersistExt4.h"
#include <string.h>

extern int houji_persist_blocks(uint64_t lba, uint32_t blocks, void *to);
extern void *IOMalloc(size_t size);
extern void IOLog(const char *fmt, ...);

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | ((uint32_t)rd16(p + 2) << 16); }

typedef struct {
    int ready;
    uint32_t block_size;
    uint32_t inodes_per_group;
    uint32_t inode_size;
    uint32_t desc_size;
    uint32_t blocks_count;
    uint32_t first_data_block;
} Ext4Sb;

static Ext4Sb gSb;
/* 4 x 4 KiB heap scratch buffers (single-threaded from fastrpcWorker) to avoid XNU 16 KiB kernel stack overflow:
 *   slot 0 (+0x0000): read_fs_block sub-4K bounce
 *   slot 1 (+0x1000): init / read_inode
 *   slot 2 (+0x2000): inode_block_map
 *   slot 3 (+0x3000): read / readdir data block */
static uint8_t *gScratch;

static uint8_t *scratch_slot(unsigned idx)
{
    if (!gScratch) gScratch = (uint8_t *)IOMalloc(4u * 4096u);
    return gScratch ? (gScratch + (size_t)idx * 4096u) : NULL;
}

static int read_fs_block(uint32_t blk, uint8_t *out4k)
{
    if (gSb.block_size == 4096u) {
        return houji_persist_blocks(blk, 1u, out4k);
    }
    /* Support 1K/2K blocks if ever encountered by slicing 4K UFS LBA */
    uint8_t *tmp = scratch_slot(0);
    if (!tmp) return 0;
    uint32_t per = 4096u / gSb.block_size;
    uint32_t lba = blk / per;
    uint32_t sub = blk % per;
    if (!houji_persist_blocks(lba, 1u, tmp)) return 0;
    memcpy(out4k, tmp + sub * gSb.block_size, gSb.block_size);
    return 1;
}

int houji_persist_ext4_init(void)
{
    if (gSb.ready) return 1;
    uint8_t *blk0 = scratch_slot(1);
    if (!blk0 || !houji_persist_blocks(0, 1u, blk0)) return 0;
    const uint8_t *sb = blk0 + 1024;
    if (rd16(sb + 0x38) != 0xef53u) {
        IOLog("HOUJI PERSIST-EXT4: bad magic 0x%04x\n", rd16(sb + 0x38));
        return 0;
    }
    uint32_t log_bs = rd32(sb + 0x18);
    if (log_bs > 2u) return 0;
    gSb.block_size = 1024u << log_bs;
    gSb.blocks_count = rd32(sb + 0x04);
    gSb.first_data_block = rd32(sb + 0x14);
    gSb.inodes_per_group = rd32(sb + 0x28);
    uint32_t rev = rd32(sb + 0x4c);
    gSb.inode_size = (rev >= 1u) ? rd16(sb + 0x58) : 128u;
    uint32_t feat_incompat = rd32(sb + 0x60);
    gSb.desc_size = (feat_incompat & 0x80u) ? rd16(sb + 0xfe) : 32u;
    if (gSb.desc_size < 32u) gSb.desc_size = 32u;
    if (!gSb.inodes_per_group || gSb.inode_size < 128u || gSb.inode_size > 1024u) return 0;
    gSb.ready = 1;
    IOLog("HOUJI PERSIST-EXT4: ready bs=%u blocks=%u ipg=%u isz=%u dsz=%u\n",
          gSb.block_size, gSb.blocks_count, gSb.inodes_per_group, gSb.inode_size, gSb.desc_size);
    return 1;
}

static int read_inode(uint32_t ino, uint8_t *raw256)
{
    if (!gSb.ready || ino == 0) return 0;
    uint8_t *buf = scratch_slot(1);
    if (!buf) return 0;
    uint32_t grp = (ino - 1u) / gSb.inodes_per_group;
    uint32_t idx = (ino - 1u) % gSb.inodes_per_group;
    uint32_t gdt_blk = (gSb.block_size == 1024u) ? 2u : 1u;
    uint32_t desc_off = grp * gSb.desc_size;
    if (!read_fs_block(gdt_blk + desc_off / gSb.block_size, buf)) return 0;
    const uint8_t *gd = buf + (desc_off % gSb.block_size);
    uint32_t itable_blk = rd32(gd + 8);
    uint32_t ibyte = idx * gSb.inode_size;
    if (!read_fs_block(itable_blk + ibyte / gSb.block_size, buf)) return 0;
    uint32_t copy = gSb.inode_size < 256u ? gSb.inode_size : 256u;
    memcpy(raw256, buf + (ibyte % gSb.block_size), copy);
    return 1;
}

static uint32_t inode_block_map(const uint8_t *ino, uint32_t lblock)
{
    uint32_t flags = rd32(ino + 0x20);
    const uint8_t *ib = ino + 0x28;
    uint8_t *node = scratch_slot(2);
    if (!node) return 0;
    if (flags & 0x80000u) {
        /* Extent tree */
        const uint8_t *cur = ib;
        for (int level = 0; level < 4; ++level) {
            if (rd16(cur) != 0xf30au) return 0;
            uint16_t entries = rd16(cur + 2);
            uint16_t depth = rd16(cur + 6);
            if (depth == 0) {
                for (uint16_t i = 0; i < entries; ++i) {
                    const uint8_t *ex = cur + 12 + (uint32_t)i * 12u;
                    uint32_t ee_blk = rd32(ex);
                    uint16_t ee_len = rd16(ex + 4);
                    if (ee_len > 32768u) ee_len = (uint16_t)(ee_len - 32768u);
                    uint32_t ee_start = rd32(ex + 8);
                    if (lblock >= ee_blk && lblock < ee_blk + ee_len)
                        return ee_start + (lblock - ee_blk);
                }
                return 0;
            }
            /* Internal index node: pick last entry with ei_block <= lblock */
            uint32_t next_blk = 0;
            for (uint16_t i = 0; i < entries; ++i) {
                const uint8_t *ix = cur + 12 + (uint32_t)i * 12u;
                uint32_t ei_blk = rd32(ix);
                if (ei_blk <= lblock) next_blk = rd32(ix + 4);
                else break;
            }
            if (!next_blk || !read_fs_block(next_blk, node)) return 0;
            cur = node;
        }
        return 0;
    }
    if (lblock < 12u) return rd32(ib + lblock * 4u);
    uint32_t ptrs = gSb.block_size / 4u;
    uint32_t ind = lblock - 12u;
    if (ind < ptrs) {
        uint32_t iblk = rd32(ib + 48u);
        if (!iblk || !read_fs_block(iblk, node)) return 0;
        return rd32(node + ind * 4u);
    }
    return 0;
}

int houji_persist_ext4_read(uint32_t ino_num, uint32_t offset, void *buf, uint32_t len, uint32_t *out_read)
{
    if (out_read) *out_read = 0;
    if (!houji_persist_ext4_init()) return -1;
    uint8_t ino[256];
    if (!read_inode(ino_num, ino)) return -1;
    uint32_t fsize = rd32(ino + 4);
    if (offset >= fsize || !len) return 0;
    uint32_t remain = fsize - offset;
    if (len > remain) len = remain;
    uint8_t *dst = (uint8_t *)buf;
    uint8_t *blkbuf = scratch_slot(3);
    if (!blkbuf) return -1;
    uint32_t done = 0;
    while (done < len) {
        uint32_t pos = offset + done;
        uint32_t lblk = pos / gSb.block_size;
        uint32_t boff = pos % gSb.block_size;
        uint32_t chunk = gSb.block_size - boff;
        if (chunk > len - done) chunk = len - done;
        uint32_t pblk = inode_block_map(ino, lblk);
        if (!pblk) {
            memset(dst + done, 0, chunk);
        } else {
            if (!read_fs_block(pblk, blkbuf)) return -1;
            memcpy(dst + done, blkbuf + boff, chunk);
        }
        done += chunk;
    }
    if (out_read) *out_read = done;
    return 0;
}

int houji_persist_ext4_readdir(uint32_t dir_ino, uint32_t *cursor, char *name_out, uint32_t name_cap, uint32_t *ino_out)
{
    if (!cursor || !name_out || !name_cap || !houji_persist_ext4_init()) return -1;
    uint8_t ino[256];
    if (!read_inode(dir_ino, ino)) return -1;
    if ((rd16(ino) & 0xf000u) != 0x4000u) return -1;
    uint32_t dsize = rd32(ino + 4);
    uint8_t *blkbuf = scratch_slot(3);
    if (!blkbuf) return -1;
    uint32_t cached_lblk = 0xffffffffu;
    while (*cursor + 8u <= dsize) {
        uint32_t pos = *cursor;
        uint32_t lblk = pos / gSb.block_size;
        uint32_t boff = pos % gSb.block_size;
        if (lblk != cached_lblk) {
            uint32_t pblk = inode_block_map(ino, lblk);
            if (!pblk || !read_fs_block(pblk, blkbuf)) return -1;
            cached_lblk = lblk;
        }
        const uint8_t *de = blkbuf + boff;
        uint32_t e_ino = rd32(de);
        uint16_t rec_len = rd16(de + 4);
        uint8_t name_len = de[6];
        if (rec_len < 8u || boff + rec_len > gSb.block_size) {
            *cursor = (lblk + 1u) * gSb.block_size;
            continue;
        }
        *cursor = pos + rec_len;
        if (e_ino && name_len) {
            uint32_t n = name_len < name_cap - 1u ? name_len : name_cap - 1u;
            memcpy(name_out, de + 8, n);
            name_out[n] = 0;
            if (ino_out) *ino_out = e_ino;
            return 1;
        }
    }
    return 0;
}

int houji_persist_ext4_stat(const char *path, HoujiExt4Stat *out)
{
    if (!path || !houji_persist_ext4_init()) return -1;
    uint32_t cur = 2u; /* EXT4_ROOT_INO */
    const char *p = path;
    while (*p == '/') p++;
    while (*p) {
        const char *q = p;
        while (*q && *q != '/') q++;
        uint32_t slen = (uint32_t)(q - p);
        if (slen == 0) { p = q; continue; }
        uint32_t cursor = 0, child = 0;
        char ename[256];
        int found = 0;
        while (houji_persist_ext4_readdir(cur, &cursor, ename, sizeof ename, &child) == 1) {
            uint32_t elen = (uint32_t)strlen(ename);
            if (elen == slen && memcmp(ename, p, slen) == 0) {
                cur = child;
                found = 1;
                break;
            }
        }
        if (!found) return -1;
        p = q;
        while (*p == '/') p++;
    }
    uint8_t ino[256];
    if (!read_inode(cur, ino)) return -1;
    if (out) {
        out->ino = cur;
        out->mode = rd16(ino);
        out->size = rd32(ino + 4);
    }
    return 0;
}
