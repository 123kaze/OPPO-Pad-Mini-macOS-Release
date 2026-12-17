// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515UfsQueue.h.

#include <cassert>
#include <cstdio>
#include <cstring>

#include "../board/opd2515/package/Opd2515UfsQueue.h"

namespace {

void putBe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

void buildRead16(uint8_t u[32], uint8_t lun, uint8_t slot, uint64_t lba, uint32_t blocks) {
    memset(u, 0, 32);
    u[0] = 0x01;
    u[1] = 0x40;
    u[2] = lun;
    u[3] = slot;
    putBe32(u + 12, blocks * OPD_UFS_BLOCK_SIZE);
    u[16] = 0x88; // READ(16)
    putBe32(u + 18, (uint32_t)(lba >> 32));
    putBe32(u + 22, (uint32_t)lba);
    putBe32(u + 26, blocks);
}

void buildWrite16(uint8_t u[32], uint8_t lun, uint8_t slot, uint64_t lba, uint32_t blocks, bool fua) {
    memset(u, 0, 32);
    u[0] = 0x01;
    u[1] = 0x20;
    u[2] = lun;
    u[3] = slot;
    putBe32(u + 12, blocks * OPD_UFS_BLOCK_SIZE);
    u[16] = 0x8a; // WRITE(16)
    u[17] = fua ? 0x08u : 0x00u;
    putBe32(u + 18, (uint32_t)(lba >> 32));
    putBe32(u + 22, (uint32_t)lba);
    putBe32(u + 26, blocks);
}

void testWhitelistSecurity() {
    OpdUfsPolicy pol = {};
    pol.data_win_set = true;
    pol.data_win_rw = true;
    pol.max_write_blocks = OPD_UFS_SLOT_BLOCKS;
    pol.data_win_first = 50000000ULL;
    pol.data_win_last  = 120000000ULL;

    uint8_t u[32] = {};
    // 0. UFSHCI UTRD DW0 bit 24 (I=1 / UTP_REQ_DESC_INT_CMD) MUST be set so IS.UTRCS fires
    assert((opd_ufs_utrd_dw0(true, false)  & (1u << 24)) != 0u);
    assert((opd_ufs_utrd_dw0(false, true)  & (1u << 24)) != 0u);
    assert((opd_ufs_utrd_dw0(false, false) & (1u << 24)) != 0u);

    // 1. READ(16) allowed on slots 0..31 and LUNs 0..5
    for (uint32_t s = 0; s < 32; ++s) {
        buildRead16(u, (uint8_t)(s % 6), (uint8_t)s, 1000 + s, 8);
        assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(true, false), s, &pol));
        // Wrong task tag MUST be rejected
        assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(true, false), (s + 1) & 31u, &pol));
    }

    // 2. WRITE(16) allowed strictly inside [data_win_first, data_win_last) on LUN 0
    buildWrite16(u, 0, 7, 50000000ULL, 16, false);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 7, &pol));
    buildWrite16(u, 0, 15, 119999999ULL, 1, true);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 15, &pol));

    // 3. Out-of-bounds WRITE(16) MUST be rejected
    buildWrite16(u, 0, 3, 49999999ULL, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    buildWrite16(u, 0, 3, 119999999ULL, 2, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    // Non-zero LUN write MUST be rejected
    buildWrite16(u, 4, 3, 50000000ULL, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    // Oversized write (> OPD_UFS_SLOT_BLOCKS) MUST be rejected
    buildWrite16(u, 0, 3, 50000000ULL, OPD_UFS_SLOT_BLOCKS + 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));
    // Disallowed CDB flags (anything besides FUA 0x08) MUST be rejected
    buildWrite16(u, 0, 3, 50000000ULL, 1, false);
    u[17] = 0x10;
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 3, &pol));

    // 4. Forbidden SCSI opcodes: WRITE(10), UNMAP, FORMAT, MODE SELECT
    const uint8_t badOps[] = { 0x2a, 0x42, 0x04, 0x15, 0x55, 0x8f };
    for (uint8_t op : badOps) {
        buildRead16(u, 0, 2, 50000000ULL, 1);
        u[16] = op;
        assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 2, &pol));
        assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(true, false), 2, &pol));
        assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 2, &pol));
    }

    // 5. RO mode rejects WRITE(16) and SYNC(10)
    OpdUfsPolicy roPol = pol;
    roPol.data_win_rw = false;
    buildWrite16(u, 0, 0, 50000000ULL, 1, false);
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, true), 0, &roPol));
    memset(u, 0, 32);
    u[0] = 0x01; u[3] = 1; u[16] = 0x35; // SYNC(10)
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 1, &pol));
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 1, &roPol));

    // 6. NOP OUT slot 0 only, SSU waking only
    memset(u, 0, 32);
    assert(opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 0, &roPol));
    assert(!opd_ufs_permitted(u, opd_ufs_utrd_dw0(false, false), 1, &roPol));
}

void testMultiSlotQueueAndOutOfOrderReap() {
    OpdUfsQueueState q = {};
    opd_ufs_q_init(&q, 32);
    assert(q.max_slots == 32);

    // Fill all 32 slots concurrently
    uint32_t slots[32] = {};
    for (uint32_t i = 0; i < 32; ++i) {
        assert(opd_ufs_q_alloc_slot(&q, &slots[i]));
        assert(slots[i] == i);
        assert(opd_ufs_q_mark_inflight(&q, slots[i]));
    }
    assert(q.peak_inflight == 32);
    uint32_t extra = 99;
    assert(!opd_ufs_q_alloc_slot(&q, &extra));

    // Out-of-order hardware completion: slots 3, 17, 31 clear first
    uint32_t hwDbr = 0xffffffffu ^ ((1u << 3) | (1u << 17) | (1u << 31));
    uint32_t done = opd_ufs_q_reap_hw_dbr(&q, hwDbr, true);
    assert(done == ((1u << 3) | (1u << 17) | (1u << 31)));
    assert(opd_ufs_q_is_done(&q, 3));
    assert(opd_ufs_q_is_done(&q, 17));
    assert(opd_ufs_q_is_done(&q, 31));
    assert(!opd_ufs_q_is_done(&q, 0));
    assert(q.cur_inflight == 29);
    assert(q.total_irq_reaps == 3);

    // Free slot 17 and reallocate immediately
    opd_ufs_q_free_slot(&q, 17);
    uint32_t reused = 99;
    assert(opd_ufs_q_alloc_slot(&q, &reused));
    assert(reused == 17);
    assert(opd_ufs_q_mark_inflight(&q, reused));

    // Simulate timeout on slot 5 -> quarantined in err_mask (never reallocated!)
    opd_ufs_q_mark_timeout(&q, 5);
    opd_ufs_q_free_slot(&q, 5);
    assert((q.err_mask & (1u << 5)) != 0u);
    assert(!opd_ufs_q_alloc_slot(&q, &extra));

    // Drain remaining via poll reap
    uint32_t rem = opd_ufs_q_reap_hw_dbr(&q, 0u, false);
    assert(rem != 0u);
    assert(q.cur_inflight == 0u);
    assert(q.total_timeouts == 1u);
}

void testQd1FallbackAndDescriptors() {
    OpdUfsQueueState q = {};
    opd_ufs_q_init(&q, 1);
    uint32_t s = 99;
    assert(opd_ufs_q_alloc_slot(&q, &s) && s == 0);
    assert(!opd_ufs_q_alloc_slot(&q, &s));
    assert(opd_ufs_q_mark_inflight(&q, 0));
    assert(opd_ufs_q_reap_hw_dbr(&q, 0u, false) == 1u);
    assert(opd_ufs_q_is_done(&q, 0));
    opd_ufs_q_free_slot(&q, 0);
    assert(opd_ufs_q_alloc_slot(&q, &s) && s == 0);

    assert(opd_ufs_utrd_dw0(true, false) == ((1u << 28) | (2u << 25) | (1u << 24)));
    assert(opd_ufs_utrd_dw0(false, true) == ((1u << 28) | (1u << 25) | (1u << 24)));
    assert(opd_ufs_utrd_dw6() == (((512u / 4u) << 16) | (512u / 4u)));
    assert(opd_ufs_utrd_dw7(64u) == (((1024u / 4u) << 16) | 64u));
}

} // namespace

int main() {
    testWhitelistSecurity();
    testMultiSlotQueueAndOutOfOrderReap();
    testQd1FallbackAndDescriptors();
    std::printf("PASS: ufs_queue_host_test (3/3 suites: per-slot whitelist, 32-slot OOO reap/timeout, QD=1 fallback + ASan/UBSan)\n");
    return 0;
}
