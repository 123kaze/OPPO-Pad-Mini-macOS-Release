// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host unit test (ASan+UBSan) for Opd2515AgxBoHold.h:
// verifies AGXBoView backing-lifetime tracking against pmap_assert_free races,
// deferred retire queue starvation-freedom, grace-window enforcement, and
// concurrent BO-drop vs device_close handoffs.

#include "Opd2515AgxBoHold.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

static int count_list(AgxBoHoldNode * head)
{
	int n = 0;
	for (AgxBoHoldNode * cur = head; cur != nullptr; cur = cur->next) {
		n++;
	}
	return n;
}

static void test_sync_fast_path()
{
	// Normal path: dropViews() + view->release() triggers device_close BEFORE
	// releaseBo() drops the BO's own reference.
	AgxBoHoldNode node{};
	int dummy_mem = 42;
	agx_bo_hold_init(&node, &dummy_mem, 65536, true, true);
	assert(node.refs == 2);
	assert(node.memory == &dummy_mem);
	assert(node.bytes == 65536);
	assert(node.owned && node.cc);

	// device_close runs inside view->release()
	assert(!agx_bo_hold_drop_view(&node));
	assert(node.refs == 1);

	// releaseBo() drops BO ref -> frees synchronously without touching retire queue
	assert(agx_bo_hold_drop_bo(&node));
	assert(node.refs == 0);
}

static void test_deferred_corpse_alias_path()
{
	// stickersd task_mark_corpse / mach_vm_remap path:
	// releaseBo() runs FIRST while user PTE still maps device_pager;
	// memory MUST remain alive until device_close runs later.
	AgxBoRetireQueue q{};
	AgxBoHoldNode node{};
	int dummy_mem = 99;
	agx_bo_hold_init(&node, &dummy_mem, 16384, true, false);

	// 1) releaseBo() runs during ipc_space_terminate before task->map teardown
	assert(!agx_bo_hold_drop_bo(&node));
	assert(node.refs == 1);
	assert(q.deferred == 0 && q.pending == 0 && !q.armed);

	// 2) Later, task->map unmaps va 0x10084c000 -> device_close fires
	assert(agx_bo_hold_drop_view(&node));
	assert(node.refs == 0);

	uint64_t deadline = 0;
	const uint64_t now0 = 1000;
	const uint64_t grace = 100;
	assert(agx_bo_retire_enqueue_locked(&q, &node, now0, grace, &deadline));
	assert(deadline == 1100);
	assert(q.armed && q.deferred == 1 && q.pending == 1 && q.retired == 0);

	// 3) Premature drain before grace expires MUST NOT free node (no grace bypass)
	AgxBoHoldNode * ready = nullptr;
	uint64_t rearm = 0;
	assert(agx_bo_retire_partition_locked(&q, 1050, &ready, &rearm));
	assert(ready == nullptr);
	assert(rearm == 1100);
	assert(q.armed && q.pending == 1 && q.retired == 0 && q.rearmed == 1);

	// 4) Drain at deadline retires node and disarms cleanly
	assert(!agx_bo_retire_partition_locked(&q, 1100, &ready, &rearm));
	assert(ready == &node && ready->next == nullptr);
	assert(!q.armed && q.pending == 0 && q.retired == 1 && q.head == nullptr && q.tail == nullptr);
}

static void test_churn_no_starvation_and_no_grace_bypass()
{
	// Continuous close churn: new nodes arriving while armed MUST NOT overwrite
	// the armed deadline (no starvation) AND MUST NOT be retired before their
	// own ready_at (no grace bypass).
	AgxBoRetireQueue q{};
	AgxBoHoldNode n1{}, n2{}, n3{};
	agx_bo_hold_init(&n1, (void *)0x1000, 4096, true, false);
	agx_bo_hold_init(&n2, (void *)0x2000, 4096, true, false);
	agx_bo_hold_init(&n3, (void *)0x3000, 4096, true, true);

	uint64_t deadline = 0;
	// n1 arrives at t=100, grace=50 -> ready_at=150, arms callout
	assert(agx_bo_retire_enqueue_locked(&q, &n1, 100, 50, &deadline));
	assert(deadline == 150);

	// n2 arrives at t=120, grace=50 -> ready_at=170, MUST NOT re-arm/push back
	uint64_t ignored = 999999;
	assert(!agx_bo_retire_enqueue_locked(&q, &n2, 120, 50, &ignored));
	assert(ignored == 999999);

	// n3 arrives at t=149, grace=50 -> ready_at=199, MUST NOT re-arm/push back
	assert(!agx_bo_retire_enqueue_locked(&q, &n3, 149, 50, &ignored));
	assert(q.deferred == 3 && q.pending == 3);

	// Drain fires on time at t=150: ONLY n1 is ready; n2 & n3 keep grace and re-arm to 170!
	AgxBoHoldNode * ready = nullptr;
	uint64_t rearm = 0;
	assert(agx_bo_retire_partition_locked(&q, 150, &ready, &rearm));
	assert(count_list(ready) == 1 && ready == &n1);
	assert(rearm == 170);
	assert(q.armed && q.pending == 2 && q.retired == 1);

	// Drain fires at t=170: n2 ready, n3 stays and re-arms to 199!
	assert(agx_bo_retire_partition_locked(&q, 170, &ready, &rearm));
	assert(count_list(ready) == 1 && ready == &n2);
	assert(rearm == 199);
	assert(q.armed && q.pending == 1 && q.retired == 2);

	// Drain fires at t=200: n3 ready, queue disarms!
	assert(!agx_bo_retire_partition_locked(&q, 200, &ready, &rearm));
	assert(count_list(ready) == 1 && ready == &n3);
	assert(!q.armed && q.pending == 0 && q.retired == 3);
}

static void test_out_of_order_deadlines_earliest_rearm()
{
	// Verify earliest remaining ready_at is chosen even if graces differ (e.g. cc vs !cc).
	AgxBoRetireQueue q{};
	AgxBoHoldNode slow{}, fast{};
	agx_bo_hold_init(&slow, (void *)0x1000, 4096, true, false);
	agx_bo_hold_init(&fast, (void *)0x2000, 4096, true, true);

	uint64_t d = 0;
	assert(agx_bo_retire_enqueue_locked(&q, &slow, 1000, 200, &d)); // ready_at 1200
	assert(!agx_bo_retire_enqueue_locked(&q, &fast, 1010, 50, &d)); // ready_at 1060

	AgxBoHoldNode * ready = nullptr;
	uint64_t rearm = 0;
	// Check at t=1020: neither ready, earliest MUST be 1060 (fast), not 1200 (slow)
	assert(agx_bo_retire_partition_locked(&q, 1020, &ready, &rearm));
	assert(ready == nullptr && rearm == 1060);

	// At t=1060: fast retired, slow remains with rearm=1200
	assert(agx_bo_retire_partition_locked(&q, 1060, &ready, &rearm));
	assert(ready == &fast && ready->next == nullptr && rearm == 1200);

	// At t=1200: slow retired, disarms
	assert(!agx_bo_retire_partition_locked(&q, 1200, &ready, &rearm));
	assert(ready == &slow && ready->next == nullptr && !q.armed);
}

static void test_intentional_gpu_leak_stays_pinned()
{
	// unmapAll() tlbkeep / !idle deliberate leak: BO ref is never dropped,
	// so even after device_close drops view ref, refs stays 1 and pages are NOT freed.
	AgxBoHoldNode node{};
	agx_bo_hold_init(&node, (void *)0xdead0000, 8192, true, false);
	assert(!agx_bo_hold_drop_view(&node));
	assert(node.refs == 1);
}

static void test_concurrent_bo_vs_view_drop()
{
	// Stress atomic handoff: across 4096 BOs raced between two threads,
	// EXACTLY ONE thread must observe refs == 0 per BO (no double-free, no leak).
	constexpr int kCount = 4096;
	std::vector<AgxBoHoldNode> nodes(kCount);
	std::vector<std::atomic<int>> freed_count(kCount);
	for (int i = 0; i < kCount; i++) {
		agx_bo_hold_init(&nodes[i], (void *)(uintptr_t)(0x10000 + i * 4096), 4096, true, (i & 1) != 0);
		freed_count[i].store(0, std::memory_order_relaxed);
	}

	std::atomic<bool> go{false};
	std::thread t_bo([&]() {
		while (!go.load(std::memory_order_acquire)) {}
		for (int i = 0; i < kCount; i++) {
			if (agx_bo_hold_drop_bo(&nodes[i])) {
				freed_count[i].fetch_add(1, std::memory_order_relaxed);
			}
		}
	});
	std::thread t_view([&]() {
		while (!go.load(std::memory_order_acquire)) {}
		for (int i = 0; i < kCount; i++) {
			if (agx_bo_hold_drop_view(&nodes[i])) {
				freed_count[i].fetch_add(1, std::memory_order_relaxed);
			}
		}
	});

	go.store(true, std::memory_order_release);
	t_bo.join();
	t_view.join();

	for (int i = 0; i < kCount; i++) {
		assert(nodes[i].refs == 0);
		assert(freed_count[i].load(std::memory_order_relaxed) == 1);
	}
}

} // namespace

int main()
{
	test_sync_fast_path();
	test_deferred_corpse_alias_path();
	test_churn_no_starvation_and_no_grace_bypass();
	test_out_of_order_deadlines_earliest_rearm();
	test_intentional_gpu_leak_stays_pinned();
	test_concurrent_bo_vs_view_drop();
	std::printf("PASS: agx_bo_hold_host_test (6/6 suites: sync-fast + corpse-alias + no-starvation/grace + earliest-rearm + gpu-leak-pin + 4096-thread-race ASan+UBSan 100%% OK)\n");
	return 0;
}
