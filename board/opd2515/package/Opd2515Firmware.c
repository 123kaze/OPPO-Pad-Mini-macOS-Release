// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Strictly READ-ONLY on-device firmware loader for remote processors
// (ADSP, SOCCP, WPSS/WCN7750). Reads directly from UFS LUN4 GPT partitions (modem_a / modem_b
// FAT volume `/image/...`, or raw partition `part:<name>` such as `part:soccp_a`).
// Zero firmware blobs are ever bundled into boot.img or committed to Git.
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <string.h>
#include "qcom/FatVolume.h"
#include "qcom/QcomMdt.h"

extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
extern void sm8845_usbcon_printf(const char *fmt, ...);

int opd2515_fw_open(const char *path, void **handle, uint64_t *size);
int opd2515_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void opd2515_fw_close(void *handle);
void opd2515_fw_survey(void);

struct opd_partition {
    uint32_t lun;
    uint64_t first;
    uint64_t blocks;
    uint64_t cached;
    uint8_t block[4096];
};

static struct opd_partition *gModemPart;
static FatVolume *gModemVol;
static char gModemPartName[16];

static int partReadBytes(void *context, uint64_t offset, void *to, size_t length)
{
    struct opd_partition *p = (struct opd_partition *)context;
    uint8_t *out = (uint8_t *)to;
    while (length) {
        const uint64_t lba = offset / 4096u;
        const size_t within = (size_t)(offset % 4096u);
        if (lba >= p->blocks) return EIO;
        if (!within && length >= 4096u) {
            uint32_t n = (uint32_t)(length / 4096u);
            if (n > 64u) n = 64u;
            if ((uint64_t)n > p->blocks - lba) n = (uint32_t)(p->blocks - lba);
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return EIO;
            out += (size_t)n * 4096u;
            offset += (uint64_t)n * 4096u;
            length -= (size_t)n * 4096u;
            continue;
        }
        if (p->cached != lba) {
            p->cached = UINT64_MAX;
            if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->block)) return EIO;
            p->cached = lba;
        }
        const size_t avail = 4096u - within;
        const size_t take = avail < length ? avail : length;
        memcpy(out, p->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

static int mountModemPartition(void)
{
    static const char *const kNames[2] = { "modem_a", "modem_b" };
    if (gModemVol) return 0;
    struct opd_partition *p = IOMallocType(struct opd_partition);
    FatVolume *v = IOMallocType(FatVolume);
    if (!p || !v) {
        if (p) IOFreeType(p, struct opd_partition);
        if (v) IOFreeType(v, FatVolume);
        return ENOMEM;
    }
    int rc = ENOENT;
    for (unsigned i = 0; i < 2 && rc; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(kNames[i], &p->lun, &p->first, &blocks)) {
            rc = ENXIO;
            continue;
        }
        p->blocks = blocks;
        p->cached = UINT64_MAX;
        rc = fat_mount(v, blocks * 4096u, partReadBytes, p) ? EFTYPE : 0;
        if (!rc) strlcpy(gModemPartName, kNames[i], sizeof(gModemPartName));
    }
    if (rc) {
        IOFreeType(p, struct opd_partition);
        IOFreeType(v, FatVolume);
        return rc;
    }
    gModemPart = p;
    gModemVol = v;
    return 0;
}

struct opd_modem_split {
    QcomMdtSplit split;
    FatFile piece[QCOM_MDT_MAX_SEGMENTS];
};

static int splitPieceRead(void *context, unsigned piece, uint64_t offset, void *to, size_t length)
{
    struct opd_modem_split *m = (struct opd_modem_split *)context;
    return fat_read(gModemVol, &m->piece[piece], offset, to, length);
}

enum opd_fw_kind {
    OPD_FW_MODEM_SPLIT = 1,
    OPD_FW_MODEM_FLAT  = 2,
    OPD_FW_RAW_PART    = 3,
};

struct opd_fw {
    enum opd_fw_kind kind;
    struct opd_modem_split *split;
    FatFile flat;
    struct opd_partition *raw_part;
};

static int openModemImage(const char *name, struct opd_fw *fw, uint64_t *size)
{
    char path[96];
    int rc = mountModemPartition();
    if (rc) return rc;

    FatFile f;
    snprintf(path, sizeof(path), "image/%s.mbn", name);
    if (fat_open(gModemVol, path, &f) == FatOk && f.size >= 64) {
        fw->kind = OPD_FW_MODEM_FLAT;
        fw->flat = f;
        *size = f.size;
        return 0;
    }

    struct opd_modem_split *m = IOMallocType(struct opd_modem_split);
    if (!m) return ENOMEM;
    FatFile headers;
    snprintf(path, sizeof(path), "image/%s.b00", name);
    rc = fat_open(gModemVol, path, &headers);
    if (rc == FatNotFound) {
        snprintf(path, sizeof(path), "image/%s.mdt", name);
        rc = fat_open(gModemVol, path, &headers);
    }
    if (rc == FatNotFound) rc = ENOENT;
    else if (rc) rc = EIO;
    else if (headers.size < 52 || headers.size > 128 * 1024) rc = EFTYPE;

    uint8_t *bytes = rc ? NULL : (uint8_t *)IOMallocData(headers.size);
    if (!rc && !bytes) rc = ENOMEM;
    if (!rc && fat_read(gModemVol, &headers, 0, bytes, headers.size)) rc = EIO;
    if (!rc && qcom_mdt_split(&m->split, bytes, headers.size)) rc = EFTYPE;
    if (bytes) IOFreeData(bytes, headers.size);

    for (unsigned i = 0; !rc && i < m->split.count; ++i) {
        if (!m->split.piece[i].size) continue;
        snprintf(path, sizeof(path), "image/%s.b%02u", name, i);
        if (fat_open(gModemVol, path, &m->piece[i])) rc = ENOENT;
        else if (m->piece[i].size < m->split.piece[i].size) rc = EFTYPE;
    }
    if (rc) {
        IOFreeType(m, struct opd_modem_split);
        return rc;
    }
    fw->kind = OPD_FW_MODEM_SPLIT;
    fw->split = m;
    *size = m->split.size;
    return 0;
}

static int openRawPart(const char *partName, struct opd_fw *fw, uint64_t *size)
{
    struct opd_partition *p = IOMallocType(struct opd_partition);
    if (!p) return ENOMEM;
    if (!native_ufs_part_find(partName, &p->lun, &p->first, &p->blocks)) {
        IOFreeType(p, struct opd_partition);
        return ENOENT;
    }
    p->cached = UINT64_MAX;
    fw->kind = OPD_FW_RAW_PART;
    fw->raw_part = p;
    *size = p->blocks * 4096u;
    return 0;
}

int opd2515_fw_open(const char *path, void **handle, uint64_t *size)
{
    if (!path || !handle || !size) return EINVAL;
    struct opd_fw *fw = IOMallocType(struct opd_fw);
    if (!fw) return ENOMEM;
    bzero(fw, sizeof(*fw));
    int error = ENOENT;
    if (strncmp(path, "modem:", 6) == 0) {
        error = openModemImage(path + 6, fw, size);
    } else if (strncmp(path, "part:", 5) == 0) {
        error = openRawPart(path + 5, fw, size);
    }
    if (error) {
        IOFreeType(fw, struct opd_fw);
        return error;
    }
    *handle = fw;
    return 0;
}

int opd2515_fw_read(void *handle, uint64_t offset, void *to, size_t length)
{
    struct opd_fw *fw = (struct opd_fw *)handle;
    if (!fw) return EINVAL;
    if (fw->kind == OPD_FW_MODEM_SPLIT) {
        return qcom_mdt_split_read(&fw->split->split, splitPieceRead, fw->split, offset, to, length) ? EIO : 0;
    }
    if (fw->kind == OPD_FW_MODEM_FLAT) {
        return fat_read(gModemVol, &fw->flat, offset, to, length) ? EIO : 0;
    }
    if (fw->kind == OPD_FW_RAW_PART) {
        return partReadBytes(fw->raw_part, offset, to, length);
    }
    return EINVAL;
}

void opd2515_fw_close(void *handle)
{
    struct opd_fw *fw = (struct opd_fw *)handle;
    if (!fw) return;
    if (fw->split) IOFreeType(fw->split, struct opd_modem_split);
    if (fw->raw_part) IOFreeType(fw->raw_part, struct opd_partition);
    IOFreeType(fw, struct opd_fw);
}

static int surveyReadCb(void *ctx, uint64_t offset, void *to, size_t len)
{
    return opd2515_fw_read(ctx, offset, to, len);
}

static void probeOneFw(const char *spec)
{
    void *h = NULL;
    uint64_t sz = 0;
    int rc = opd2515_fw_open(spec, &h, &sz);
    if (rc) {
        sm8845_usbcon_printf("[fw]   %-22s -> open err=%d\r\n", spec, rc);
        return;
    }
    QcomMdtImage *mdt = IOMallocType(QcomMdtImage);
    if (!mdt) {
        opd2515_fw_close(h);
        return;
    }
    int prc = qcom_mdt_parse(mdt, sz, surveyReadCb, h);
    if (prc == QcomMdtOk) {
        sm8845_usbcon_printf("[fw]   %-22s -> OK size=%llu KiB elf%u ph=%u reloc=%u min=0x%llx span=0x%llx hash=%d\r\n",
                             spec, (unsigned long long)(sz >> 10), mdt->elf64 ? 64u : 32u,
                             mdt->count, mdt->relocatable,
                             (unsigned long long)mdt->min_address,
                             (unsigned long long)qcom_mdt_span(mdt),
                             mdt->hash);
    } else {
        sm8845_usbcon_printf("[fw]   %-22s -> opened (%llu KiB), mdt_parse=%d\r\n",
                             spec, (unsigned long long)(sz >> 10), prc);
    }
    IOFreeType(mdt, QcomMdtImage);
    opd2515_fw_close(h);
}

void opd2515_fw_survey(void)
{
    sm8845_usbcon_printf("[fw] === Read-Only On-Device Firmware Survey (UFS LUN4) ===\r\n");
    int mrc = mountModemPartition();
    if (mrc == 0 && gModemPart) {
        sm8845_usbcon_printf("[fw] FAT mounted: %s (LUN%u first=%llu blocks=%llu / %llu MiB)\r\n",
                             gModemPartName, gModemPart->lun,
                             (unsigned long long)gModemPart->first,
                             (unsigned long long)gModemPart->blocks,
                             (unsigned long long)((gModemPart->blocks * 4096ULL) >> 20));
    } else {
        sm8845_usbcon_printf("[fw] FAT mount modem_a/b failed: rc=%d\r\n", mrc);
    }
    static const char *const kSpecs[] = {
        "modem:adsp",
        "modem:adsp_dtb",
        "modem:wcn7750/wpss",
        "modem:wpss",
        "modem:soccp",
        "modem:soccp_dtb",
        "part:soccp_a",
        "part:bluetooth_a",
    };
    for (unsigned i = 0; i < sizeof(kSpecs) / sizeof(kSpecs[0]); ++i) {
        probeOneFw(kSpecs[i]);
    }
}

struct list_ctx {
    const char *filter;
    uint32_t shown;
    uint32_t total;
};

static int strContainsCI(const char *hay, const char *needle)
{
    if (!needle || !*needle) return 1;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i]) {
            char a = p[i]; if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            char b = needle[i]; if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            ++i;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static void listEntryCb(const char *name, uint32_t size, int is_dir, void *ctx)
{
    struct list_ctx *lc = (struct list_ctx *)ctx;
    lc->total++;
    if (lc->filter && !is_dir && !strContainsCI(name, lc->filter)) return;
    if (lc->shown >= 80u) return;
    sm8845_usbcon_printf("[fw]   %s %-36s %u B\r\n", is_dir ? "<DIR>" : "     ", name, size);
    lc->shown++;
    if ((lc->shown & 7u) == 0u) IOSleep(8);
}

int opd2515_fw_read_part_file(const char *part_name, const char *path, uint8_t **out_buf, uint32_t *out_size)
{
    if (!part_name || !*part_name || !path || !*path || !out_buf || !out_size) return EINVAL;
    *out_buf = NULL;
    *out_size = 0;
    struct opd_partition *p = IOMallocType(struct opd_partition);
    FatVolume *v = IOMallocType(FatVolume);
    if (!p || !v) {
        if (p) IOFreeType(p, struct opd_partition);
        if (v) IOFreeType(v, FatVolume);
        return ENOMEM;
    }
    int rc = ENOENT;
    uint64_t blocks = 0;
    if (native_ufs_part_find(part_name, &p->lun, &p->first, &blocks)) {
        p->blocks = blocks;
        p->cached = UINT64_MAX;
        if (fat_mount(v, blocks * 4096u, partReadBytes, p) == FatOk) {
            FatFile f;
            if (fat_open(v, path, &f) == FatOk && !f.directory && f.size > 0 && f.size <= (4u << 20)) {
                uint8_t *buf = (uint8_t *)IOMallocData(f.size);
                if (!buf) {
                    rc = ENOMEM;
                } else if (fat_read(v, &f, 0, buf, f.size) == FatOk) {
                    *out_buf = buf;
                    *out_size = f.size;
                    rc = 0;
                } else {
                    IOFreeData(buf, f.size);
                    rc = EIO;
                }
            }
        } else {
            rc = EFTYPE;
        }
    }
    IOFreeType(p, struct opd_partition);
    IOFreeType(v, FatVolume);
    return rc;
}

void opd2515_fw_free_buf(uint8_t *buf, uint32_t size)
{
    if (buf && size) IOFreeData(buf, size);
}

void opd2515_fw_list_part(const char *part_name, const char *dir_path, const char *filter)
{
    if (!part_name || !*part_name) return;
    struct opd_partition *p = IOMallocType(struct opd_partition);
    FatVolume *v = IOMallocType(FatVolume);
    if (!p || !v) {
        if (p) IOFreeType(p, struct opd_partition);
        if (v) IOFreeType(v, FatVolume);
        return;
    }
    uint64_t blocks = 0;
    if (!native_ufs_part_find(part_name, &p->lun, &p->first, &blocks)) {
        sm8845_usbcon_printf("[fw] list %s:%s -> partition not found\r\n", part_name, dir_path ? dir_path : "/");
    } else {
        p->blocks = blocks;
        p->cached = UINT64_MAX;
        int mrc = fat_mount(v, blocks * 4096u, partReadBytes, p);
        if (mrc != FatOk) {
            sm8845_usbcon_printf("[fw] list %s:%s -> fat_mount rc=%d (blocks=%llu)\r\n",
                                 part_name, dir_path ? dir_path : "/", mrc, (unsigned long long)blocks);
            uint8_t hdr[64];
            if (partReadBytes(p, 0, hdr, sizeof(hdr)) == 0) {
                sm8845_usbcon_printf("[fw]   hdr@0x000:");
                for (unsigned i = 0; i < 32u; ++i) sm8845_usbcon_printf(" %02x", hdr[i]);
                sm8845_usbcon_printf("\r\n");
            }
            if (partReadBytes(p, 0x400u, hdr, sizeof(hdr)) == 0) {
                sm8845_usbcon_printf("[fw]   hdr@0x400:");
                for (unsigned i = 0; i < 32u; ++i) sm8845_usbcon_printf(" %02x", hdr[i]);
                sm8845_usbcon_printf(" (off+0x38=%02x %02x)\r\n", hdr[0x38], hdr[0x39]);
            }
        } else {
            sm8845_usbcon_printf("[fw] === FAT list %s:%s (filter='%s') ===\r\n",
                                 part_name, (dir_path && *dir_path) ? dir_path : "/", filter ? filter : "");
            struct list_ctx lc = { filter, 0, 0 };
            int lrc = fat_list_dir(v, dir_path ? dir_path : "", listEntryCb, &lc);
            sm8845_usbcon_printf("[fw] list done: rc=%d shown=%u/%u\r\n", lrc, lc.shown, lc.total);
        }
    }
    IOFreeType(p, struct opd_partition);
    IOFreeType(v, FatVolume);
}
