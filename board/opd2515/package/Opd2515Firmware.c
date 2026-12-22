// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Strictly READ-ONLY on-device firmware loader for remote processors
// (ADSP, SOCCP, WPSS/WCN7750, BT). Reads directly from UFS LUN4 GPT partitions following the
// active Qualcomm A/B boot slot (`boot_a`/`boot_b` GPT attributes, with `fw_slot=a|b` override).
// Zero firmware blobs are ever bundled into boot.img or committed to Git.
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <string.h>
#include "Opd2515FwSlot.h"
#include "qcom/FatVolume.h"
#include "qcom/QcomMdt.h"

extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
extern boolean_t PE_parse_boot_arg_str(const char *arg_string, char *arg_ptr, int max_arg);
extern void sm8845_usbcon_printf(const char *fmt, ...);

char opd2515_fw_active_slot(void);
const char *opd2515_fw_active_slot_name(void);
int opd2515_fw_open(const char *path, void **handle, uint64_t *size);
int opd2515_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void opd2515_fw_close(void *handle);
void opd2515_fw_survey(void);
int opd2515_fw_read_part_file(const char *part_name, const char *path, uint8_t **out_buf, uint32_t *out_size);
int opd2515_fw_read_slot_file(const char *part_base, const char *path,
                              uint8_t **out_buf, uint32_t *out_size,
                              char *out_part_used, size_t out_part_cap);
void opd2515_fw_free_buf(uint8_t *buf, uint32_t size);
void opd2515_fw_list_part(const char *part_name, const char *dir_path, const char *filter);
void opd2515_fw_list_slot_part(const char *part_base, const char *dir_path, const char *filter);

struct opd_partition {
    uint32_t lun;
    uint64_t first;
    uint64_t blocks;
    uint64_t cached;
    uint8_t block[4096];
};

static struct opd_partition *gModemPart;
static FatVolume *gModemVol;
static char gModemPartName[OPD_FW_PART_NAME_MAX];
static volatile uint32_t gModemState; /* 0 = unmounted, 1 = publishing, 2 = mounted */

static volatile uint32_t gSlotState; /* 0 = unresolved, 1 = publishing, 2 = resolved */
static OpdFwSlotInfo gSlotInfo;

static void publishActiveSlot(const OpdFwSlotInfo *info, uint32_t lun, bool haveLun)
{
    uint32_t expect = 0u;
    if (!__atomic_compare_exchange_n(&gSlotState, &expect, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    gSlotInfo = *info;
    __atomic_store_n(&gSlotState, 2u, __ATOMIC_RELEASE);
    if (haveLun) {
        sm8845_usbcon_printf(
            "[fw] active A/B slot: _%c (src=%s lun=%u boot_a=%s:0x%016llx boot_b=%s:0x%016llx)\r\n",
            info->slot, opd_fw_slot_source_name(info->source), lun,
            info->has_boot_a ? "ok" : "none", (unsigned long long)info->boot_a_attrs,
            info->has_boot_b ? "ok" : "none", (unsigned long long)info->boot_b_attrs);
    } else {
        sm8845_usbcon_printf("[fw] active A/B slot: _%c (src=%s)\r\n",
                             info->slot, opd_fw_slot_source_name(info->source));
    }
}

/*
 * Resolve active Qualcomm A/B boot slot from boot-arg override (`fw_slot=a|b`) or UFS LUN4
 * primary GPT (`boot_a` / `boot_b` attributes). Never permanently caches the default `'a'`
 * before UFS is ready (e.g. during early-boot BT polling).
 */
static bool resolveActiveSlot(OpdFwSlotInfo *out)
{
    if (__atomic_load_n(&gSlotState, __ATOMIC_ACQUIRE) == 2u) {
        if (out) *out = gSlotInfo;
        return true;
    }

    OpdFwSlotInfo info;
    bzero(&info, sizeof(info));
    info.slot = 'a';
    info.source = OPD_FW_SLOT_SRC_DEFAULT;

    char arg[16];
    bzero(arg, sizeof(arg));
    if (PE_parse_boot_arg_str("fw_slot", arg, (int)sizeof(arg))) {
        char ov = opd_fw_parse_slot_override(arg);
        if (ov == 'a' || ov == 'b') {
            info.slot = ov;
            info.source = OPD_FW_SLOT_SRC_BOOT_ARG;
            publishActiveSlot(&info, 0u, false);
            if (out) *out = info;
            return true;
        }
    }

    uint32_t lun = 0u;
    uint64_t first = 0ULL, blocks = 0ULL;
    if (!native_ufs_part_find("boot_a", &lun, &first, &blocks) &&
        !native_ufs_part_find("boot_b", &lun, &first, &blocks)) {
        if (out) *out = info;
        return false;
    }

    uint8_t *hdr = (uint8_t *)IOMallocData(OPD_FW_GPT_BLOCK_SIZE);
    if (!hdr) {
        if (out) *out = info;
        return false;
    }
    bool ok = false;
    uint64_t entriesLba = 0ULL;
    uint32_t numEntries = 0u, entSize = 0u;
    if (native_ufs_part_read(lun, 1ULL, 1u, hdr) &&
        opd_fw_parse_gpt_header(hdr, OPD_FW_GPT_BLOCK_SIZE, &entriesLba, &numEntries, &entSize)) {
        const uint32_t entBlocks = (numEntries * entSize + OPD_FW_GPT_BLOCK_SIZE - 1u) / OPD_FW_GPT_BLOCK_SIZE;
        const size_t entBytes = (size_t)entBlocks * OPD_FW_GPT_BLOCK_SIZE;
        uint8_t *entBuf = (uint8_t *)IOMallocData(entBytes);
        if (entBuf) {
            if (native_ufs_part_read(lun, entriesLba, entBlocks, entBuf)) {
                opd_fw_detect_slot_from_gpt_entries(entBuf, entBytes, numEntries, entSize, &info);
                ok = true;
            }
            IOFreeData(entBuf, entBytes);
        }
    }
    IOFreeData(hdr, OPD_FW_GPT_BLOCK_SIZE);

    if (ok) {
        publishActiveSlot(&info, lun, true);
    }
    if (out) *out = info;
    return ok;
}

char opd2515_fw_active_slot(void)
{
    OpdFwSlotInfo info;
    (void)resolveActiveSlot(&info);
    return (info.slot == 'b') ? 'b' : 'a';
}

const char *opd2515_fw_active_slot_name(void)
{
    return (opd2515_fw_active_slot() == 'b') ? "_b" : "_a";
}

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
    uint32_t st = __atomic_load_n(&gModemState, __ATOMIC_ACQUIRE);
    while (st == 1u) {
        IOSleep(2);
        st = __atomic_load_n(&gModemState, __ATOMIC_ACQUIRE);
    }
    if (st == 2u) return 0;

    OpdFwSlotInfo sinfo;
    const bool resolved = resolveActiveSlot(&sinfo);
    char names[2][OPD_FW_PART_NAME_MAX];
    if (!opd_fw_slot_part_order("modem", sinfo.slot, names[0], names[1])) {
        return EINVAL;
    }

    struct opd_partition *p = IOMallocType(struct opd_partition);
    FatVolume *v = IOMallocType(FatVolume);
    if (!p || !v) {
        if (p) IOFreeType(p, struct opd_partition);
        if (v) IOFreeType(v, FatVolume);
        return ENOMEM;
    }
    int rc = ENOENT;
    int firstRc = 0;
    unsigned mountedIdx = 0u;
    const unsigned maxTries = opd_fw_slot_allows_fallback(&sinfo, resolved) ? 2u : 1u;
    for (unsigned i = 0u; i < maxTries && rc; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(names[i], &p->lun, &p->first, &blocks)) {
            rc = ENXIO;
            if (i == 0u) firstRc = rc;
            continue;
        }
        p->blocks = blocks;
        p->cached = UINT64_MAX;
        rc = fat_mount(v, blocks * 4096u, partReadBytes, p) ? EFTYPE : 0;
        if (i == 0u) firstRc = rc;
        if (!rc) mountedIdx = i;
    }
    if (rc) {
        IOFreeType(p, struct opd_partition);
        IOFreeType(v, FatVolume);
        return rc;
    }
    uint32_t expect0 = 0u;
    if (!__atomic_compare_exchange_n(&gModemState, &expect0, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOFreeType(p, struct opd_partition);
        IOFreeType(v, FatVolume);
        while (__atomic_load_n(&gModemState, __ATOMIC_ACQUIRE) == 1u) {
            IOSleep(2);
        }
        return (__atomic_load_n(&gModemState, __ATOMIC_ACQUIRE) == 2u) ? 0 : EIO;
    }
    if (mountedIdx == 1u) {
        sm8845_usbcon_printf("[fw] WARN: %s unavailable (rc=%d), fell back to %s\r\n",
                             names[0], firstRc, names[1]);
    }
    gModemPart = p;
    gModemVol = v;
    strlcpy(gModemPartName, names[mountedIdx], sizeof(gModemPartName));
    __atomic_store_n(&gModemState, 2u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[fw] mounted %s (active=_%c LUN%u first=%llu blocks=%llu)\r\n",
                         gModemPartName, sinfo.slot, p->lun,
                         (unsigned long long)p->first, (unsigned long long)p->blocks);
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
    OpdFwSlotInfo sinfo;
    const bool resolved = resolveActiveSlot(&sinfo);
    sm8845_usbcon_printf("[fw] slot: _%c (resolved=%u src=%s boot_a=0x%016llx boot_b=0x%016llx)\r\n",
                         sinfo.slot, resolved ? 1u : 0u, opd_fw_slot_source_name(sinfo.source),
                         (unsigned long long)sinfo.boot_a_attrs,
                         (unsigned long long)sinfo.boot_b_attrs);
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
    char soccpSpec[40], btSpec[40];
    snprintf(soccpSpec, sizeof(soccpSpec), "part:soccp_%c", sinfo.slot);
    snprintf(btSpec, sizeof(btSpec), "part:bluetooth_%c", sinfo.slot);
    const char *const kSpecs[] = {
        "modem:adsp",
        "modem:adsp_dtb",
        "modem:wcn7750/wpss",
        "modem:wpss",
        "modem:soccp",
        "modem:soccp_dtb",
        soccpSpec,
        btSpec,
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

static int readPartFileInternal(const char *part_name, const char *path,
                                uint8_t **out_buf, uint32_t *out_size,
                                enum OpdFwReadOutcome *out_outcome)
{
    if (out_outcome) *out_outcome = OPD_FW_READ_IO_ERR;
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
    int rc = ENXIO;
    enum OpdFwReadOutcome outcome = OPD_FW_READ_PART_MISSING;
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
                    outcome = OPD_FW_READ_IO_ERR;
                } else if (fat_read(v, &f, 0, buf, f.size) == FatOk) {
                    *out_buf = buf;
                    *out_size = f.size;
                    rc = 0;
                    outcome = OPD_FW_READ_OK;
                } else {
                    IOFreeData(buf, f.size);
                    rc = EIO;
                    outcome = OPD_FW_READ_IO_ERR;
                }
            } else {
                rc = ENOENT;
                outcome = OPD_FW_READ_FILE_MISSING;
            }
        } else {
            rc = EFTYPE;
            outcome = OPD_FW_READ_VOL_INVALID;
        }
    }
    IOFreeType(p, struct opd_partition);
    IOFreeType(v, FatVolume);
    if (out_outcome) *out_outcome = outcome;
    return rc;
}

int opd2515_fw_read_part_file(const char *part_name, const char *path, uint8_t **out_buf, uint32_t *out_size)
{
    return readPartFileInternal(part_name, path, out_buf, out_size, NULL);
}

int opd2515_fw_read_slot_file(const char *part_base, const char *path,
                              uint8_t **out_buf, uint32_t *out_size,
                              char *out_part_used, size_t out_part_cap)
{
    if (out_part_used && out_part_cap > 0u) out_part_used[0] = '\0';
    if (!part_base || !*part_base || !path || !*path || !out_buf || !out_size) return EINVAL;

    OpdFwSlotInfo sinfo;
    const bool resolved = resolveActiveSlot(&sinfo);
    char primary[OPD_FW_PART_NAME_MAX];
    char fallback[OPD_FW_PART_NAME_MAX];
    if (!opd_fw_slot_part_order(part_base, sinfo.slot, primary, fallback)) return EINVAL;

    enum OpdFwReadOutcome outcome = OPD_FW_READ_IO_ERR;
    int rc = readPartFileInternal(primary, path, out_buf, out_size, &outcome);
    if (rc == 0) {
        if (out_part_used && out_part_cap > 0u) strlcpy(out_part_used, primary, out_part_cap);
        return 0;
    }

    if (opd_fw_slot_allows_fallback(&sinfo, resolved) &&
        opd_fw_outcome_allows_slot_fallback(outcome)) {
        enum OpdFwReadOutcome fbOutcome = OPD_FW_READ_IO_ERR;
        int fbRc = readPartFileInternal(fallback, path, out_buf, out_size, &fbOutcome);
        if (fbRc == 0) {
            sm8845_usbcon_printf("[fw] WARN: %s unavailable (rc=%d), fell back to %s:%s\r\n",
                                 primary, rc, fallback, path);
            if (out_part_used && out_part_cap > 0u) strlcpy(out_part_used, fallback, out_part_cap);
            return 0;
        }
    }

    if (out_part_used && out_part_cap > 0u) strlcpy(out_part_used, primary, out_part_cap);
    return rc;
}

void opd2515_fw_free_buf(uint8_t *buf, uint32_t size)
{
    if (buf && size) IOFreeData(buf, size);
}

void opd2515_fw_list_slot_part(const char *part_base, const char *dir_path, const char *filter)
{
    if (!part_base || !*part_base) return;
    OpdFwSlotInfo sinfo;
    (void)resolveActiveSlot(&sinfo);
    char partName[OPD_FW_PART_NAME_MAX];
    if (!opd_fw_format_slot_part(part_base, sinfo.slot, partName, sizeof(partName))) return;
    opd2515_fw_list_part(partName, dir_path, filter);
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
