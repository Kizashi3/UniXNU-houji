/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal RFC 1350 / RFC 2347 + Qualcomm RFS TFTP-over-QRTR server (pure C, no heap). */
#ifndef QCOM_TFTP_H
#define QCOM_TFTP_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define QCOM_TFTP_SERVICE      4096u
#define QCOM_TFTP_INSTANCE_MSS 1u
#define QCOM_TFTP_MAX_SESSIONS 8u
#define QCOM_TFTP_MAX_BLKSIZE  1024u
#define QCOM_TFTP_RW_SLOTS     4u
#define QCOM_TFTP_RW_MAX_BYTES 4096u

enum {
    QCOM_TFTP_OP_RRQ   = 1,
    QCOM_TFTP_OP_WRQ   = 2,
    QCOM_TFTP_OP_DATA  = 3,
    QCOM_TFTP_OP_ACK   = 4,
    QCOM_TFTP_OP_ERROR = 5,
    QCOM_TFTP_OP_OACK  = 6,
};

typedef struct {
    int  (*open_ro)(void *ctx, const char *fw_rel_path, void **handle, uint64_t *size);
    int  (*read_ro)(void *ctx, void *handle, uint64_t offset, void *dst, uint32_t length);
    void (*close_ro)(void *ctx, void *handle);
    int  (*send)(void *ctx, uint32_t local_port, uint32_t remote_node, uint32_t remote_port,
                 const uint8_t *data, uint32_t length);
    void (*log_fn)(void *ctx, const char *event, const char *path, uint32_t a, uint32_t b, uint32_t c);
    void *ctx;
} QcomTftpOps;

typedef struct {
    uint8_t  active;
    uint8_t  is_write;
    uint8_t  is_mem;
    uint8_t  last_sent;
    int8_t   mem_slot;
    uint16_t block_num;
    uint16_t blksize;
    uint32_t local_port;
    uint32_t remote_node;
    uint32_t remote_port;
    uint64_t file_size;
    uint64_t pos;
    uint64_t end_pos;
    void    *handle;
    char     path[128];
} QcomTftpSession;

typedef struct {
    uint8_t  used;
    uint32_t size;
    char     path[96];
    uint8_t  data[QCOM_TFTP_RW_MAX_BYTES];
} QcomTftpMemFile;

typedef struct {
    QcomTftpOps     ops;
    uint32_t        listen_port;
    uint32_t        tid_base_port;
    uint32_t        rrq_ok, rrq_err, wrq_ok;
    uint64_t        bytes_sent, bytes_recv;
    QcomTftpSession sessions[QCOM_TFTP_MAX_SESSIONS];
    QcomTftpMemFile mem[QCOM_TFTP_RW_SLOTS];
    uint8_t         tx_buf[4 + QCOM_TFTP_MAX_BLKSIZE];
} QcomTftpServer;

static inline uint16_t qcom_tftp_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static inline void qcom_tftp_put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static inline int qcom_tftp_streq_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
        ++a; ++b;
    }
    return *a == 0 && *b == 0;
}
static inline uint64_t qcom_tftp_parse_u64(const char *s) {
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10u + (uint64_t)(*s - '0'); ++s; }
    return v;
}
static inline uint32_t qcom_tftp_fmt_u64(char *out, uint64_t v) {
    char tmp[24];
    uint32_t n = 0;
    if (!v) { out[0] = '0'; out[1] = 0; return 1; }
    while (v && n < 22) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    for (uint32_t i = 0; i < n; ++i) out[i] = tmp[n - 1 - i];
    out[n] = 0;
    return n;
}
static inline uint32_t qcom_tftp_append_opt(uint8_t *buf, uint32_t pos, uint32_t cap,
                                            const char *key, uint64_t val) {
    char num[24];
    uint32_t klen = (uint32_t)strlen(key);
    uint32_t vlen = qcom_tftp_fmt_u64(num, val);
    if (pos + klen + 1 + vlen + 1 > cap) return pos;
    memcpy(buf + pos, key, klen + 1); pos += klen + 1;
    memcpy(buf + pos, num, vlen + 1); pos += vlen + 1;
    return pos;
}

static inline void qcom_tftp_init(QcomTftpServer *s, uint32_t listen_port, uint32_t tid_base_port,
                                  const QcomTftpOps *ops) {
    memset(s, 0, sizeof(*s));
    s->ops = *ops;
    s->listen_port = listen_port;
    s->tid_base_port = tid_base_port;
    /* Seed shared/server_info.txt matching stock /mnt/vendor/persist/rfs/shared/server_info.txt */
    s->mem[0].used = 1;
    memcpy(s->mem[0].path, "shared/server_info.txt", 23);
    memcpy(s->mem[0].data, "TFTP_SERVER.1.0", 15);
    s->mem[0].size = 15;
}

static inline void qcom_tftp_close_session(QcomTftpServer *s, QcomTftpSession *ses) {
    if (ses->handle && s->ops.close_ro) s->ops.close_ro(s->ops.ctx, ses->handle);
    ses->handle = NULL;
    ses->active = 0;
}

static inline void qcom_tftp_send_error(QcomTftpServer *s, uint32_t local_port,
                                        uint32_t remote_node, uint32_t remote_port,
                                        uint16_t code, const char *msg) {
    uint8_t pkt[96];
    uint32_t mlen = (uint32_t)strlen(msg);
    if (mlen > 80) mlen = 80;
    qcom_tftp_put_be16(pkt, QCOM_TFTP_OP_ERROR);
    qcom_tftp_put_be16(pkt + 2, code);
    memcpy(pkt + 4, msg, mlen);
    pkt[4 + mlen] = 0;
    s->ops.send(s->ops.ctx, local_port, remote_node, remote_port, pkt, 5 + mlen);
}

static inline int qcom_tftp_find_mem(QcomTftpServer *s, const char *norm_path, int create) {
    int free_idx = -1;
    for (int i = 0; i < (int)QCOM_TFTP_RW_SLOTS; ++i) {
        if (s->mem[i].used && !strcmp(s->mem[i].path, norm_path)) return i;
        if (!s->mem[i].used && free_idx < 0) free_idx = i;
    }
    if (!create) return -1;
    if (free_idx < 0) free_idx = QCOM_TFTP_RW_SLOTS - 1;
    s->mem[free_idx].used = 1;
    s->mem[free_idx].size = 0;
    size_t plen = strlen(norm_path);
    if (plen >= sizeof(s->mem[free_idx].path)) plen = sizeof(s->mem[free_idx].path) - 1;
    memcpy(s->mem[free_idx].path, norm_path, plen);
    s->mem[free_idx].path[plen] = 0;
    return free_idx;
}

static inline void qcom_tftp_send_next_data(QcomTftpServer *s, QcomTftpSession *ses) {
    uint64_t rem = (ses->pos < ses->end_pos) ? (ses->end_pos - ses->pos) : 0;
    uint32_t chunk = (rem > ses->blksize) ? ses->blksize : (uint32_t)rem;
    ses->block_num = (uint16_t)(ses->block_num + 1u);
    qcom_tftp_put_be16(s->tx_buf, QCOM_TFTP_OP_DATA);
    qcom_tftp_put_be16(s->tx_buf + 2, ses->block_num);
    if (chunk) {
        if (ses->is_mem) {
            memcpy(s->tx_buf + 4, s->mem[ses->mem_slot].data + ses->pos, chunk);
        } else {
            if (s->ops.read_ro(s->ops.ctx, ses->handle, ses->pos, s->tx_buf + 4, chunk)) {
                qcom_tftp_send_error(s, ses->local_port, ses->remote_node, ses->remote_port, 0, "read failed");
                qcom_tftp_close_session(s, ses);
                return;
            }
        }
        ses->pos += chunk;
        s->bytes_sent += chunk;
    }
    if (chunk < ses->blksize) ses->last_sent = 1;
    s->ops.send(s->ops.ctx, ses->local_port, ses->remote_node, ses->remote_port, s->tx_buf, 4u + chunk);
}

static inline void qcom_tftp_handle_request(QcomTftpServer *s, uint32_t remote_node, uint32_t remote_port,
                                            const uint8_t *data, uint32_t length) {
    if (length < 4) return;
    uint16_t op = qcom_tftp_be16(data);
    if (op != QCOM_TFTP_OP_RRQ && op != QCOM_TFTP_OP_WRQ) return;

    /* Extract filename and mode */
    uint32_t off = 2;
    const char *raw_path = (const char *)(data + off);
    while (off < length && data[off]) ++off;
    if (off >= length) return;
    ++off;
    /* skip mode ("octet") */
    while (off < length && data[off]) ++off;
    if (off >= length) return;
    ++off;

    /* Normalize path (strip leading '/') */
    while (*raw_path == '/') ++raw_path;
    char norm[128];
    size_t nlen = strlen(raw_path);
    if (nlen >= sizeof(norm)) nlen = sizeof(norm) - 1;
    memcpy(norm, raw_path, nlen);
    norm[nlen] = 0;

    /* Parse RFC 2347 + Qualcomm options */
    int has_blksize = 0, has_timeoutms = 0, has_tsize = 0, has_wsize = 0, has_seek = 0, has_rsize = 0;
    uint64_t opt_blksize = 512, opt_timeoutms = 5000, opt_tsize = 0, opt_seek = 0, opt_rsize = 0;
    while (off < length) {
        const char *k = (const char *)(data + off);
        while (off < length && data[off]) ++off;
        if (off >= length) break;
        ++off;
        const char *v = (const char *)(data + off);
        while (off < length && data[off]) ++off;
        if (off >= length) break;
        ++off;
        if (qcom_tftp_streq_ci(k, "blksize")) { has_blksize = 1; opt_blksize = qcom_tftp_parse_u64(v); }
        else if (qcom_tftp_streq_ci(k, "timeoutms")) { has_timeoutms = 1; opt_timeoutms = qcom_tftp_parse_u64(v); }
        else if (qcom_tftp_streq_ci(k, "tsize")) { has_tsize = 1; opt_tsize = qcom_tftp_parse_u64(v); }
        else if (qcom_tftp_streq_ci(k, "wsize")) { has_wsize = 1; (void)qcom_tftp_parse_u64(v); }
        else if (qcom_tftp_streq_ci(k, "seek")) { has_seek = 1; opt_seek = qcom_tftp_parse_u64(v); }
        else if (qcom_tftp_streq_ci(k, "rsize")) { has_rsize = 1; opt_rsize = qcom_tftp_parse_u64(v); }
    }

    /* Pick a free session slot (or reclaim one from same remote_port) */
    int slot = -1;
    for (int i = 0; i < (int)QCOM_TFTP_MAX_SESSIONS; ++i) {
        if (s->sessions[i].active && s->sessions[i].remote_node == remote_node &&
            s->sessions[i].remote_port == remote_port) {
            qcom_tftp_close_session(s, &s->sessions[i]);
            slot = i;
            break;
        }
        if (!s->sessions[i].active && slot < 0) slot = i;
    }
    if (slot < 0) {
        /* Evict oldest slot 0 */
        slot = 0;
        qcom_tftp_close_session(s, &s->sessions[slot]);
    }
    uint32_t tid_port = s->tid_base_port + (uint32_t)slot;

    QcomTftpSession *ses = &s->sessions[slot];
    memset(ses, 0, sizeof(*ses));
    ses->local_port = tid_port;
    ses->remote_node = remote_node;
    ses->remote_port = remote_port;
    ses->blksize = (uint16_t)(opt_blksize > QCOM_TFTP_MAX_BLKSIZE ? QCOM_TFTP_MAX_BLKSIZE :
                              (opt_blksize < 64 ? 512 : opt_blksize));
    memcpy(ses->path, norm, nlen + 1);

    if (op == QCOM_TFTP_OP_WRQ) {
        int mslot = qcom_tftp_find_mem(s, norm, 1);
        ses->active = 1;
        ses->is_write = 1;
        ses->is_mem = 1;
        ses->mem_slot = (int8_t)mslot;
        ses->pos = has_seek ? opt_seek : 0;
        if (ses->pos == 0) s->mem[mslot].size = 0;
        if (s->ops.log_fn) s->ops.log_fn(s->ops.ctx, "WRQ", norm, remote_port, ses->blksize, (uint32_t)opt_tsize);
        /* Build OACK */
        uint8_t oack[192];
        qcom_tftp_put_be16(oack, QCOM_TFTP_OP_OACK);
        uint32_t p = 2;
        if (has_blksize) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "blksize", ses->blksize);
        if (has_timeoutms) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "timeoutms", opt_timeoutms);
        if (has_tsize) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "tsize", opt_tsize);
        if (has_wsize) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "wsize", 1);
        if (has_seek) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "seek", opt_seek);
        if (p > 2) {
            s->ops.send(s->ops.ctx, tid_port, remote_node, remote_port, oack, p);
        } else {
            uint8_t ack[4];
            qcom_tftp_put_be16(ack, QCOM_TFTP_OP_ACK);
            qcom_tftp_put_be16(ack + 2, 0);
            s->ops.send(s->ops.ctx, tid_port, remote_node, remote_port, ack, 4);
        }
        return;
    }

    /* RRQ: map readonly/firmware/<rel> -> modemfirmware_a FAT32, or check in-mem RW/shared files */
    static const char kFwPrefix[] = "readonly/firmware/";
    const size_t fwPrefLen = sizeof(kFwPrefix) - 1;
    void *handle = NULL;
    uint64_t fsize = 0;
    int mslot = -1;
    int opened = 0;

    if (!strncmp(norm, kFwPrefix, fwPrefLen) && s->ops.open_ro) {
        if (!s->ops.open_ro(s->ops.ctx, norm + fwPrefLen, &handle, &fsize)) opened = 1;
    } else {
        mslot = qcom_tftp_find_mem(s, norm, 0);
        if (mslot >= 0) { fsize = s->mem[mslot].size; opened = 1; }
    }

    if (!opened) {
        ++s->rrq_err;
        if (s->ops.log_fn) s->ops.log_fn(s->ops.ctx, "RRQ_ENOENT", norm, remote_port, 0, 0);
        qcom_tftp_send_error(s, tid_port, remote_node, remote_port, 1, "No such file or directory");
        return;
    }

    if (has_seek && opt_seek > fsize) {
        if (handle && s->ops.close_ro) s->ops.close_ro(s->ops.ctx, handle);
        ++s->rrq_err;
        qcom_tftp_send_error(s, tid_port, remote_node, remote_port, 0, "seek past EOF");
        return;
    }

    uint64_t start_off = has_seek ? opt_seek : 0;
    uint64_t avail = fsize - start_off;
    uint64_t xfer_len = (has_rsize && opt_rsize < avail) ? opt_rsize : avail;

    ses->active = 1;
    ses->is_write = 0;
    ses->is_mem = (mslot >= 0) ? 1 : 0;
    ses->mem_slot = (int8_t)mslot;
    ses->handle = handle;
    ses->file_size = fsize;
    ses->pos = start_off;
    ses->end_pos = start_off + xfer_len;
    ses->block_num = 0;
    ses->last_sent = 0;

    if (s->ops.log_fn) s->ops.log_fn(s->ops.ctx, "RRQ", norm, (uint32_t)start_off, (uint32_t)xfer_len, (uint32_t)fsize);

    uint8_t oack[192];
    qcom_tftp_put_be16(oack, QCOM_TFTP_OP_OACK);
    uint32_t p = 2;
    if (has_blksize) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "blksize", ses->blksize);
    if (has_timeoutms) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "timeoutms", opt_timeoutms);
    if (has_tsize) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "tsize", fsize);
    if (has_wsize) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "wsize", 1);
    if (has_seek) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "seek", start_off);
    if (has_rsize) p = qcom_tftp_append_opt(oack, p, sizeof(oack), "rsize", xfer_len);
    if (p > 2) {
        s->ops.send(s->ops.ctx, tid_port, remote_node, remote_port, oack, p);
    } else {
        qcom_tftp_send_next_data(s, ses);
    }
}

static inline void qcom_tftp_handle_tid(QcomTftpServer *s, uint32_t local_port,
                                        uint32_t remote_node, uint32_t remote_port,
                                        const uint8_t *data, uint32_t length) {
    if (length < 4 || local_port < s->tid_base_port ||
        local_port >= s->tid_base_port + QCOM_TFTP_MAX_SESSIONS) return;
    QcomTftpSession *ses = &s->sessions[local_port - s->tid_base_port];
    if (!ses->active || ses->remote_node != remote_node || ses->remote_port != remote_port) return;
    uint16_t op = qcom_tftp_be16(data);

    if (op == QCOM_TFTP_OP_ERROR) {
        uint16_t code = qcom_tftp_be16(data + 2);
        if (code == 9 && !ses->is_write) ++s->rrq_ok; /* End of Transfer after tsize query */
        qcom_tftp_close_session(s, ses);
        return;
    }

    if (!ses->is_write && op == QCOM_TFTP_OP_ACK) {
        uint16_t blk = qcom_tftp_be16(data + 2);
        if (blk != ses->block_num) return;
        if (ses->last_sent) {
            ++s->rrq_ok;
            qcom_tftp_close_session(s, ses);
            return;
        }
        qcom_tftp_send_next_data(s, ses);
        return;
    }

    if (ses->is_write && op == QCOM_TFTP_OP_DATA) {
        uint16_t blk = qcom_tftp_be16(data + 2);
        uint32_t dlen = length - 4u;
        if (blk == (uint16_t)(ses->block_num + 1u)) {
            ses->block_num = blk;
            if (ses->is_mem && ses->mem_slot >= 0) {
                QcomTftpMemFile *mf = &s->mem[ses->mem_slot];
                if (ses->pos < QCOM_TFTP_RW_MAX_BYTES) {
                    uint32_t cp = dlen;
                    if (ses->pos + cp > QCOM_TFTP_RW_MAX_BYTES) cp = (uint32_t)(QCOM_TFTP_RW_MAX_BYTES - ses->pos);
                    memcpy(mf->data + ses->pos, data + 4, cp);
                    if (ses->pos + cp > mf->size) mf->size = (uint32_t)(ses->pos + cp);
                }
            }
            ses->pos += dlen;
            s->bytes_recv += dlen;
        }
        uint8_t ack[4];
        qcom_tftp_put_be16(ack, QCOM_TFTP_OP_ACK);
        qcom_tftp_put_be16(ack + 2, blk);
        s->ops.send(s->ops.ctx, ses->local_port, ses->remote_node, ses->remote_port, ack, 4);
        if (dlen < ses->blksize) {
            ++s->wrq_ok;
            qcom_tftp_close_session(s, ses);
        }
        return;
    }
}

#endif
