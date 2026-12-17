// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Read-only BSD VFS firmware reader for large firmware blobs staged
// on the macOS Data volume (e.g. /private/var/ngpu/firmware/vpu40_1v.mbn), avoiding kernel
// __DATA_CONST bloat.
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <kern/kalloc.h>
#include <stdint.h>
#include <stddef.h>

struct opd2515_vfs_fw {
    vnode_t vp;
    uint64_t size;
};

int opd2515_vfs_fw_open(const char *path, void **handle, uint64_t *size)
{
    if (!path || !handle || !size) return EINVAL;
    struct opd2515_vfs_fw *fw = kalloc_type(struct opd2515_vfs_fw, Z_WAITOK | Z_ZERO);
    if (!fw) return ENOMEM;

    vfs_context_t ctx = vfs_context_kernel();
    int err = vnode_open(path, FREAD, 0, 0, &fw->vp, ctx);
    if (err) {
        kfree_type(struct opd2515_vfs_fw, fw);
        return err;
    }

    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    err = vnode_getattr(fw->vp, &va, ctx);
    if (err || !VATTR_IS_SUPPORTED(&va, va_data_size) || va.va_data_size == 0) {
        vnode_close(fw->vp, FREAD, ctx);
        kfree_type(struct opd2515_vfs_fw, fw);
        return err ? err : EFTYPE;
    }

    fw->size = va.va_data_size;
    *handle = fw;
    *size = fw->size;
    return 0;
}

int opd2515_vfs_fw_read(void *handle, uint64_t offset, void *to, size_t length)
{
    struct opd2515_vfs_fw *fw = (struct opd2515_vfs_fw *)handle;
    if (!fw || !fw->vp || (!to && length)) return EINVAL;
    vfs_context_t ctx = vfs_context_kernel();
    uint8_t *out = (uint8_t *)to;
    while (length) {
        const int want = (length > (1u << 24)) ? (1 << 24) : (int)length;
        int resid = want;
        int err = vn_rdwr(UIO_READ, fw->vp, (caddr_t)out, want, (off_t)offset,
                          UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx),
                          &resid, vfs_context_proc(ctx));
        if (err) return err;
        if (resid == want) return EIO;
        const size_t got = (size_t)(want - resid);
        out += got;
        offset += got;
        length -= got;
    }
    return 0;
}

void opd2515_vfs_fw_close(void *handle)
{
    struct opd2515_vfs_fw *fw = (struct opd2515_vfs_fw *)handle;
    if (!fw) return;
    if (fw->vp) {
        vnode_close(fw->vp, FREAD, vfs_context_kernel());
    }
    kfree_type(struct opd2515_vfs_fw, fw);
}
