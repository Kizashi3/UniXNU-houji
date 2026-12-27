/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* XNU VFS firmware loader for WCN7850 Bluetooth TLV/NVM blobs staged in gpuaddon. */
#include "HoujiBluetoothFirmware.h"

#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
extern int vnode_size(vnode_t vp, off_t *sizep, vfs_context_t ctx);

#define HOUJI_BT_FW_MAX (2u * 1024u * 1024u)

static int try_read_path(const char *fullpath, const uint8_t **out_data, size_t *out_size)
{
    vfs_context_t ctx = vfs_context_create(NULL);
    if (!ctx) return -ENOMEM;

    vnode_t vp = NULLVP;
    int err = vnode_open(fullpath, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (err != 0 || !vp) {
        vfs_context_rele(ctx);
        return err ? -err : -ENOENT;
    }

    off_t fsize = 0;
    err = vnode_size(vp, &fsize, ctx);
    if (err != 0 || fsize <= 0 || (uint64_t)fsize > HOUJI_BT_FW_MAX) {
        vnode_close(vp, FREAD, ctx);
        vfs_context_rele(ctx);
        return err ? -err : -EINVAL;
    }

    uint8_t *buf = (uint8_t *)houji_bt_mem_alloc((size_t)fsize);
    if (!buf) {
        vnode_close(vp, FREAD, ctx);
        vfs_context_rele(ctx);
        return -ENOMEM;
    }

    int resid = 0;
    err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)fsize, 0, UIO_SYSSPACE, IO_NODELOCKED,
                  vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    vnode_close(vp, FREAD, ctx);
    vfs_context_rele(ctx);

    if (err != 0 || resid != 0) {
        houji_bt_mem_free(buf, (size_t)fsize);
        return err ? -err : -EIO;
    }

    *out_data = buf;
    *out_size = (size_t)fsize;
    return 0;
}

bool houji_bt_firmware_exists(const char *relpath)
{
    if (!relpath || !relpath[0]) return false;
    char full[256];
    snprintf(full, sizeof(full), "/private/var/ngpu/firmware/%s", relpath);
    vfs_context_t ctx = vfs_context_create(NULL);
    if (!ctx) return false;
    vnode_t vp = NULLVP;
    int err = vnode_lookup(full, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (err == 0 && vp) {
        vnode_put(vp);
        vfs_context_rele(ctx);
        return true;
    }
    vfs_context_rele(ctx);
    return false;
}

int houji_bt_firmware_read(const char *name, const uint8_t **out_data, size_t *out_size)
{
    if (!name || !out_data || !out_size) return -EINVAL;
    *out_data = NULL;
    *out_size = 0;

    char full[256];
    snprintf(full, sizeof(full), "/private/var/ngpu/firmware/%s", name);
    int rc = try_read_path(full, out_data, out_size);
    if (rc == 0) {
        printf("HOUJI-BT-FW: loaded %s (%zu B)\n", full, *out_size);
        return 0;
    }

    /* Fallback if btqca passed bare filename without qca/ prefix */
    if (strncmp(name, "qca/", 4) != 0) {
        snprintf(full, sizeof(full), "/private/var/ngpu/firmware/qca/%s", name);
        rc = try_read_path(full, out_data, out_size);
        if (rc == 0) {
            printf("HOUJI-BT-FW: loaded %s (%zu B)\n", full, *out_size);
            return 0;
        }
    }

    printf("HOUJI-BT-FW: miss %s (rc=%d)\n", name, rc);
    return rc;
}

void houji_bt_firmware_free(const uint8_t *data, size_t size)
{
    if (data && size) {
        houji_bt_mem_free((void *)(uintptr_t)data, size);
    }
}
