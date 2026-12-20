// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency UFS 4.0 Legacy SDB multi-slot queue & whitelist core
// for OPPO Pad Mini (OPD2515 / SM8845P). Shared directly between:
//   - bsd/dev/sm8845_ufs.c (XNU kernel C driver)
//   - tests/ufs_queue_host_test.cpp (Gate C Mac host ASan+UBSan unit test)

#ifndef OPD2515_UFS_QUEUE_H
#define OPD2515_UFS_QUEUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_UFS_MAX_SLOTS       32u
#define OPD_UFS_BLOCK_SIZE      4096u
#define OPD_UFS_SLOT_BLOCKS     64u                         /* 256 KiB per slot */
#define OPD_UFS_SLOT_BUF_BYTES  (OPD_UFS_SLOT_BLOCKS * OPD_UFS_BLOCK_SIZE)
#define OPD_UFS_UCD_STRIDE      4096u                       /* 1 page per slot UCD */
#define OPD_UFS_UCD_CMD_OFF     0u
#define OPD_UFS_UCD_RESP_OFF    512u
#define OPD_UFS_UCD_PRDT_OFF    1024u
#define OPD_UFS_PRDT_MAX        128u
#define OPD_UFS_WLUN_DEVICE     0xd0u
#define OPD_UFS_ESP_MIN_BLOCKS  65536u                      /* 256 MiB / 4 KiB */
#define OPD_UFS_ESP_MAX_BLOCKS  262144u                     /* 1 GiB / 4 KiB */
#define OPD_UFS_ESP_MAX_LEASE_S 180u                        /* max RW lease duration (seconds) */

typedef struct {
    bool     data_win_set;
    bool     data_win_rw;
    bool     esp_win_set;
    bool     esp_win_rw;
    bool     waking;
    uint32_t max_write_blocks;
    uint64_t data_win_first;
    uint64_t data_win_last;
    uint64_t esp_win_first;
    uint64_t esp_win_last;
} OpdUfsPolicy;

typedef struct {
    uint32_t max_slots;
    uint32_t alloc_mask;
    uint32_t in_flight_mask;
    uint32_t done_mask;
    uint32_t err_mask;
    uint32_t next_hint;
    uint32_t cur_inflight;
    uint32_t peak_inflight;
    uint64_t total_allocs;
    uint64_t total_irq_reaps;
    uint64_t total_poll_reaps;
    uint64_t total_timeouts;
} OpdUfsQueueState;

static inline uint32_t opd_ufs_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline uint64_t opd_ufs_be64(const uint8_t *p) {
    return ((uint64_t)opd_ufs_be32(p) << 32) | (uint64_t)opd_ufs_be32(p + 4);
}

static inline uint32_t opd_ufs_utrd_dw0(bool is_read, bool is_write) {
    /* Bit 28: CT=1 (UFS Storage), Bits 26:25: DD, Bit 24: I=1 (UTP_REQ_DESC_INT_CMD -> sets IS.UTRCS) */
    return (1u << 28) | (is_read ? (2u << 25) : (is_write ? (1u << 25) : 0u)) | (1u << 24);
}

static inline uint32_t opd_ufs_utrd_dw6(void) {
    return ((OPD_UFS_UCD_RESP_OFF / 4u) << 16) | (512u / 4u);
}

static inline uint32_t opd_ufs_utrd_dw7(uint32_t prdt_entries) {
    return ((OPD_UFS_UCD_PRDT_OFF / 4u) << 16) | (prdt_entries & 0xffffu);
}

static inline uint16_t opd_ufs_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t opd_ufs_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline bool opd_ufs_lba_in_window(uint64_t lba, uint32_t cnt,
                                         uint64_t first, uint64_t last) {
    return first < last && lba >= first && lba < last && cnt <= last - lba;
}

/* Microsoft Basic Data GUID (0700): EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 */
static inline bool opd_ufs_is_gpt_basic_data_guid(const uint8_t guid[16]) {
    static const uint8_t kBasicDataGuid[16] = {
        0xa2u, 0xa0u, 0xd0u, 0xebu, 0xe5u, 0xb9u, 0x33u, 0x44u,
        0x87u, 0xc0u, 0x68u, 0xb6u, 0xb7u, 0x26u, 0x99u, 0xc7u
    };
    unsigned i;
    if (!guid) {
        return false;
    }
    for (i = 0u; i < 16u; ++i) {
        if (guid[i] != kBasicDataGuid[i]) {
            return false;
        }
    }
    return true;
}

/* Strict FAT32 BPB check for p17 unixnu_esp (supports 512 B and 4096 B logical sectors). */
static inline bool opd_ufs_validate_fat32_bpb(const uint8_t blk0[512]) {
    uint16_t byts_per_sec;
    uint8_t sec_per_clus;
    uint16_t rsvd_sec_cnt;
    uint8_t num_fats;
    uint16_t root_ent_cnt;
    uint16_t tot_sec16;
    uint16_t fat_sz16;
    uint32_t tot_sec32;
    uint32_t fat_sz32;

    if (!blk0) {
        return false;
    }
    if (blk0[510] != 0x55u || blk0[511] != 0xaau) {
        return false;
    }
    if (!((blk0[0] == 0xebu && blk0[2] == 0x90u) || blk0[0] == 0xe9u)) {
        return false;
    }
    byts_per_sec = opd_ufs_le16(blk0 + 11);
    if (byts_per_sec != 512u && byts_per_sec != 4096u) {
        return false;
    }
    sec_per_clus = blk0[13];
    if (sec_per_clus == 0u || (sec_per_clus & (sec_per_clus - 1u)) != 0u) {
        return false;
    }
    rsvd_sec_cnt = opd_ufs_le16(blk0 + 14);
    num_fats = blk0[16];
    root_ent_cnt = opd_ufs_le16(blk0 + 17);
    tot_sec16 = opd_ufs_le16(blk0 + 19);
    fat_sz16 = opd_ufs_le16(blk0 + 22);
    tot_sec32 = opd_ufs_le32(blk0 + 32);
    fat_sz32 = opd_ufs_le32(blk0 + 36);
    if (rsvd_sec_cnt == 0u || num_fats == 0u || num_fats > 2u ||
        root_ent_cnt != 0u || tot_sec16 != 0u || fat_sz16 != 0u ||
        tot_sec32 == 0u || fat_sz32 == 0u) {
        return false;
    }
    /* FAT32 filesystem type label at offset 82 ("FAT32   ") */
    return blk0[82] == 'F' && blk0[83] == 'A' && blk0[84] == 'T' &&
           blk0[85] == '3' && blk0[86] == '2';
}

/* Validate LUN0 p17 unixnu_esp LBA bounds: 256MiB..1GiB, away from primary/backup GPT and unixnu. */
static inline bool opd_ufs_validate_esp_geometry(uint64_t first, uint64_t last,
                                                 uint64_t lun0_blocks,
                                                 bool has_unixnu,
                                                 uint64_t unixnu_first,
                                                 uint64_t unixnu_last) {
    uint64_t blocks;
    if (lun0_blocks <= 68u || first < 34u || first > last || last >= lun0_blocks) {
        return false;
    }
    if (last > lun0_blocks - 35u) {
        return false;
    }
    blocks = last - first + 1u;
    if (blocks < OPD_UFS_ESP_MIN_BLOCKS || blocks > OPD_UFS_ESP_MAX_BLOCKS) {
        return false;
    }
    if (has_unixnu && !(last < unixnu_first || first > unixnu_last)) {
        return false;
    }
    return true;
}

// Non-bypassable per-slot UPIU + UTRD DW0 safety whitelist.
// Must be verified AFTER writing the slot UCD/UTRD and BEFORE ringing UTRLDBR.
static inline bool opd_ufs_permitted(const uint8_t u[32], uint32_t dw0,
                                     uint32_t slot, const OpdUfsPolicy *pol) {
    uint8_t op;
    uint32_t dir;

    if (!u || !pol || slot >= OPD_UFS_MAX_SLOTS) {
        return false;
    }
    if ((dw0 >> 28) != 1u) {
        return false;
    }
    op = u[16];
    dir = (dw0 >> 25) & 3u;

    if (dir == 1u) {
        uint64_t lba;
        uint32_t cnt;
        bool in_data;
        bool in_esp;
        /* Hard LBA-whitelisted WRITE(16) strictly inside verified Data OR leased ESP window only. */
        if (u[0] != 0x01u || u[1] != 0x20u || u[2] != 0u || u[3] != (uint8_t)slot ||
            op != 0x8au || (u[17] & ~0x08u) != 0u) {
            return false;
        }
        lba = opd_ufs_be64(u + 18);
        cnt = opd_ufs_be32(u + 26);
        if (cnt == 0u || cnt > pol->max_write_blocks ||
            opd_ufs_be32(u + 12) != cnt * OPD_UFS_BLOCK_SIZE) {
            return false;
        }
        in_data = pol->data_win_set && pol->data_win_rw &&
                  opd_ufs_lba_in_window(lba, cnt, pol->data_win_first, pol->data_win_last);
        in_esp = pol->esp_win_set && pol->esp_win_rw &&
                 opd_ufs_lba_in_window(lba, cnt, pol->esp_win_first, pol->esp_win_last);
        return in_data || in_esp;
    }

    if ((u[1] & 0x20u) != 0u) {
        return false;
    }

    if (u[0] == 0x00u) { /* NOP OUT (slot 0 only, bytes 1..31 zero) */
        unsigned i;
        if (dir != 0u || slot != 0u) {
            return false;
        }
        for (i = 1u; i < 32u; i++) {
            if (u[i] != 0u) {
                return false;
            }
        }
        return true;
    }

    if (u[0] == 0x16u) { /* QUERY READ ATTRIBUTE bCurrentPowerMode (0x02) only */
        return dir == 0u && u[1] == 0u && u[2] == 0u && u[3] == (uint8_t)slot &&
               u[5] == 0x01u && u[12] == 0x03u && u[13] == 0x02u;
    }

    if (u[0] != 0x01u || u[3] != (uint8_t)slot) {
        return false;
    }

    if (u[2] == OPD_UFS_WLUN_DEVICE) {
        return pol->waking && op == 0x1bu && u[16 + 4] == 0x10u &&
               (u[16 + 1] & 1u) == 0u && dir == 0u &&
               (u[1] & 0x60u) == 0u && opd_ufs_be32(u + 12) == 0u;
    }

    if (u[2] > 7u) {
        return false;
    }

    switch (op) {
    case 0x00u: /* TEST UNIT READY */
    case 0x12u: /* INQUIRY */
    case 0x25u: /* READ CAPACITY(10) */
    case 0x28u: /* READ(10) */
    case 0x88u: /* READ(16) */
        return true;
    case 0x35u: /* SYNCHRONIZE CACHE(10): LUN 0 only when RW Data or leased ESP window is open */
        return ((pol->data_win_set && pol->data_win_rw) ||
                (pol->esp_win_set && pol->esp_win_rw)) &&
               dir == 0u && u[1] == 0u && u[2] == 0u && opd_ufs_be32(u + 12) == 0u;
    case 0x9eu: /* SERVICE ACTION IN(16): READ CAPACITY(16) only */
        return (u[17] & 0x1fu) == 0x10u;
    default:
        return false;
    }
}

static inline uint32_t opd_ufs_popcount32(uint32_t x) {
    uint32_t c = 0u;
    while (x != 0u) {
        x &= (x - 1u);
        c++;
    }
    return c;
}

static inline void opd_ufs_q_init(OpdUfsQueueState *st, uint32_t max_slots) {
    if (!st) return;
    if (max_slots < 1u) max_slots = 1u;
    if (max_slots > OPD_UFS_MAX_SLOTS) max_slots = OPD_UFS_MAX_SLOTS;
    st->max_slots = max_slots;
    st->alloc_mask = 0u;
    st->in_flight_mask = 0u;
    st->done_mask = 0u;
    st->err_mask = 0u;
    st->next_hint = 0u;
    st->cur_inflight = 0u;
    st->peak_inflight = 0u;
    st->total_allocs = 0u;
    st->total_irq_reaps = 0u;
    st->total_poll_reaps = 0u;
    st->total_timeouts = 0u;
}

static inline uint32_t opd_ufs_q_valid_mask(const OpdUfsQueueState *st) {
    if (!st || st->max_slots == 0u) return 0u;
    if (st->max_slots >= 32u) return 0xffffffffu;
    return (1u << st->max_slots) - 1u;
}

static inline bool opd_ufs_q_alloc_slot(OpdUfsQueueState *st, uint32_t *out_slot) {
    uint32_t valid;
    uint32_t free_mask;
    uint32_t i;

    if (!st || !out_slot) return false;
    valid = opd_ufs_q_valid_mask(st);
    free_mask = valid & ~(st->alloc_mask | st->err_mask);
    if (free_mask == 0u) return false;

    for (i = 0u; i < st->max_slots; ++i) {
        uint32_t s = (st->next_hint + i) % st->max_slots;
        if ((free_mask >> s) & 1u) {
            st->alloc_mask |= (1u << s);
            st->done_mask &= ~(1u << s);
            st->next_hint = (s + 1u) % st->max_slots;
            st->total_allocs++;
            *out_slot = s;
            return true;
        }
    }
    return false;
}

static inline bool opd_ufs_q_mark_inflight(OpdUfsQueueState *st, uint32_t slot) {
    uint32_t bit;
    if (!st || slot >= st->max_slots) return false;
    bit = 1u << slot;
    if ((st->alloc_mask & bit) == 0u || (st->in_flight_mask & bit) != 0u) {
        return false;
    }
    st->in_flight_mask |= bit;
    st->done_mask &= ~bit;
    st->cur_inflight = opd_ufs_popcount32(st->in_flight_mask);
    if (st->cur_inflight > st->peak_inflight) {
        st->peak_inflight = st->cur_inflight;
    }
    return true;
}

// Reap all slots whose hardware UTRLDBR bit has cleared to 0.
// Returns the bitmask of newly completed slots.
static inline uint32_t opd_ufs_q_reap_hw_dbr(OpdUfsQueueState *st, uint32_t hw_dbr, bool from_irq) {
    uint32_t completed;
    uint32_t n;
    if (!st) return 0u;
    completed = st->in_flight_mask & ~hw_dbr;
    if (completed == 0u) return 0u;
    st->in_flight_mask &= ~completed;
    st->done_mask |= completed;
    st->cur_inflight = opd_ufs_popcount32(st->in_flight_mask);
    n = opd_ufs_popcount32(completed);
    if (from_irq) {
        st->total_irq_reaps += n;
    } else {
        st->total_poll_reaps += n;
    }
    return completed;
}

static inline bool opd_ufs_q_is_done(const OpdUfsQueueState *st, uint32_t slot) {
    if (!st || slot >= st->max_slots) return false;
    return ((st->done_mask >> slot) & 1u) != 0u;
}

static inline void opd_ufs_q_mark_timeout(OpdUfsQueueState *st, uint32_t slot) {
    uint32_t bit;
    if (!st || slot >= st->max_slots) return;
    bit = 1u << slot;
    st->in_flight_mask &= ~bit;
    st->err_mask |= bit;
    st->cur_inflight = opd_ufs_popcount32(st->in_flight_mask);
    st->total_timeouts++;
}

static inline void opd_ufs_q_free_slot(OpdUfsQueueState *st, uint32_t slot) {
    uint32_t bit;
    if (!st || slot >= st->max_slots) return;
    bit = 1u << slot;
    st->alloc_mask &= ~bit;
    st->in_flight_mask &= ~bit;
    st->done_mask &= ~bit;
    st->cur_inflight = opd_ufs_popcount32(st->in_flight_mask);
}

#ifdef __cplusplus
}
#endif

#endif /* OPD2515_UFS_QUEUE_H */
