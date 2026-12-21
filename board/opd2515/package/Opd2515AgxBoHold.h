/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Pure zero-kernel-dependency lifetime & deferred-retire state machine for
 * AGXBoView physical descriptors (Opd2515AgxAccelerator.cpp).
 *
 * Shared directly between the XNU kernel driver and Mac host Gate C ASan+UBSan
 * unit tests (tests/agx_bo_hold_host_test.cpp).
 *
 * Contract:
 *   - Every AGXBoView (kIOMemoryTypePhysical64) pairs with a heap-allocated
 *     AgxBoHoldNode holding `refs = 2`: one reference owned by the AGXBo slot
 *     and one owned by XNU's iokit_physical_descriptor_close_notify callback
 *     (device_close / memory_object_last_unmap, or IOGeneralMemoryDescriptor::free
 *     when never mapped).
 *   - AgxBoHoldNode holds NO pointer to AGXDeviceUserClient or any client lock,
 *     because device_close and deferred drain may run after client destruction.
 *   - Fast path: if device_close fires synchronously during releaseBo()'s
 *     view->release() (all mappings already gone), agx_bo_hold_drop_bo() returns
 *     true so releaseBo() frees `memory` synchronously with zero thread handoff.
 *   - Deferred path: if a VM alias (mach_vm_remap / mach_memory_entry / corpse
 *     vm_map_entry / cross-task mapping) outlives releaseBo(), device_close fires
 *     later and agx_bo_hold_drop_view() returns true. The caller enqueues the
 *     node with a per-node `ready_at = now + grace` under a leaf spinlock,
 *     releases the spinlock, and arms the pre-allocated thread_call ONLY on the
 *     `!armed -> armed` transition (preventing both deadline-pushback starvation
 *     and premature grace bypass).
 */
#ifndef OPD2515_AGX_BO_HOLD_H
#define OPD2515_AGX_BO_HOLD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct AgxBoHoldNode {
	void *          memory;     /* wired IOMemoryDescriptor * owned until refs == 0 */
	uint64_t        bytes;
	uint64_t        ready_at;   /* absolute time when deferred node may be freed */
	AgxBoHoldNode * next;
	int32_t         refs;       /* 2 = BO + view device_pager; atomic sub_fetch */
	bool            owned;
	bool            cc;
};

struct AgxBoRetireQueue {
	AgxBoHoldNode * head;
	AgxBoHoldNode * tail;
	bool            armed;
	uint64_t        sync_freed;
	uint64_t        deferred;
	uint64_t        retired;
	uint64_t        pending;
	uint64_t        rearmed;
	uint64_t        init_fail;
};

static inline void
agx_bo_hold_init(AgxBoHoldNode * node, void * memory, uint64_t bytes, bool owned, bool cc)
{
	node->memory   = memory;
	node->bytes    = bytes;
	node->ready_at = 0;
	node->next     = NULL;
	__atomic_store_n(&node->refs, 2, __ATOMIC_RELEASE);
	node->owned    = owned;
	node->cc       = cc;
}

/* Drop the BO slot's reference; returns true iff this caller must free `memory` now. */
static inline bool
agx_bo_hold_drop_bo(AgxBoHoldNode * node)
{
	return __atomic_sub_fetch(&node->refs, 1, __ATOMIC_ACQ_REL) == 0;
}

/* Drop the device_pager view's reference; returns true iff this caller must enqueue deferred retire. */
static inline bool
agx_bo_hold_drop_view(AgxBoHoldNode * node)
{
	return __atomic_sub_fetch(&node->refs, 1, __ATOMIC_ACQ_REL) == 0;
}

/*
 * Enqueue a zero-ref node onto the FIFO retire queue (caller MUST hold leaf spinlock).
 * Sets `*out_arm_deadline` and returns true iff the caller MUST arm the delayed callout
 * AFTER unlocking the spinlock (`!armed -> armed` transition only, preventing starvation).
 */
static inline bool
agx_bo_retire_enqueue_locked(
	AgxBoRetireQueue * q,
	AgxBoHoldNode *    node,
	uint64_t           now,
	uint64_t           grace,
	uint64_t *         out_arm_deadline)
{
	const uint64_t ready_at = now + grace;

	node->ready_at = ready_at;
	node->next     = NULL;
	if (q->tail != NULL) {
		q->tail->next = node;
	} else {
		q->head = node;
	}
	q->tail = node;
	q->deferred++;
	q->pending++;

	if (!q->armed) {
		q->armed = true;
		if (out_arm_deadline != NULL) {
			*out_arm_deadline = ready_at;
		}
		return true;
	}
	return false;
}

/*
 * Partition the retire queue at `now` (caller MUST hold leaf spinlock).
 *   - Nodes with (int64_t)(now - node->ready_at) >= 0 are moved to `*out_ready_head`
 *     (caller frees them AFTER unlocking).
 *   - Remaining not-yet-ready nodes stay in `q`.
 *   - If any remain, keeps `q->armed = true`, writes the earliest remaining `ready_at`
 *     to `*out_rearm_deadline`, increments `q->rearmed`, and returns true so caller
 *     re-arms the delayed callout AFTER unlocking.
 *   - If none remain, clears `q->armed = false` and returns false.
 */
static inline bool
agx_bo_retire_partition_locked(
	AgxBoRetireQueue * q,
	uint64_t           now,
	AgxBoHoldNode **   out_ready_head,
	uint64_t *         out_rearm_deadline)
{
	AgxBoHoldNode * ready_head = NULL;
	AgxBoHoldNode * ready_tail = NULL;
	AgxBoHoldNode * keep_head  = NULL;
	AgxBoHoldNode * keep_tail  = NULL;
	uint64_t        earliest   = 0;
	bool            have_keep  = false;

	AgxBoHoldNode * cur = q->head;
	while (cur != NULL) {
		AgxBoHoldNode * next = cur->next;
		cur->next = NULL;
		if ((int64_t)(now - cur->ready_at) >= 0) {
			if (ready_tail != NULL) {
				ready_tail->next = cur;
			} else {
				ready_head = cur;
			}
			ready_tail = cur;
			q->pending--;
			q->retired++;
		} else {
			if (keep_tail != NULL) {
				keep_tail->next = cur;
			} else {
				keep_head = cur;
			}
			keep_tail = cur;
			if (!have_keep || (int64_t)(cur->ready_at - earliest) < 0) {
				earliest  = cur->ready_at;
				have_keep = true;
			}
		}
		cur = next;
	}

	q->head = keep_head;
	q->tail = keep_tail;
	if (out_ready_head != NULL) {
		*out_ready_head = ready_head;
	}

	if (have_keep) {
		q->armed = true;
		q->rearmed++;
		if (out_rearm_deadline != NULL) {
			*out_rearm_deadline = earliest;
		}
		return true;
	}

	q->armed = false;
	return false;
}

#endif /* OPD2515_AGX_BO_HOLD_H */
