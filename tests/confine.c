/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Host unit tests for T8103 scratch-slot rules and two-line event matching. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(n) (1U << (n))
#define ANE_DART_SCRATCH_MAX 64
#define ANE_TM_EVENTS_MAX 0x1000
#define TM_IS_IDLE 0x1

enum ane_mm_color {
	ANE_MM_BO_UNMAPPED = 0,
	ANE_MM_BO_MAPPED = 1,
	ANE_MM_SCRATCH = 2,
	ANE_MM_PRESERVED = 3,
};

struct drm_mm_node {
	u64 start;
	u64 size;
	unsigned long color;
	bool used;
};

struct ane_dart_scratch {
	u64 iova;
	struct drm_mm_node *host;
};

struct fake_device {
	u64 vm_base;
	u64 iova_span;
	struct drm_mm_node nodes[8];
	int node_count;
	struct ane_dart_scratch scratch[ANE_DART_SCRATCH_MAX];
	int scratch_pages;
};

/* Mirrors ane_dart_scratch_slot() in ane_dart.c. */
static int scratch_slot(struct fake_device *d, u64 iova, u64 size,
			struct drm_mm_node **host)
{
	*host = NULL;
	if (iova + size < iova)
		return -EINVAL;
	if (iova < d->vm_base || iova - d->vm_base > d->iova_span ||
	    size > d->iova_span - (iova - d->vm_base))
		return -ERANGE;
	for (int i = 0; i < d->scratch_pages; i++)
		if (d->scratch[i].iova == iova)
			return -EBUSY;
	for (int i = 0; i < d->node_count; i++) {
		struct drm_mm_node *n = &d->nodes[i];

		if (!n->used)
			continue;
		if (n->start + n->size <= iova || n->start >= iova + size)
			continue;
		if (n->color != ANE_MM_BO_UNMAPPED ||
		    n->start > iova ||
		    n->start + n->size < iova + size)
			return -EBUSY;
		*host = n;
		return 0;
	}
	return 0;
}

static void test_scratch_slots(void)
{
	struct fake_device d = { .vm_base = 0x4000, .iova_span = 0x100000 };
	struct drm_mm_node *host = NULL;

	/* Nodes: unmapped BO [0x8000, 0x10000), mapped BO [0x10000, 0x18000),
	 * preserved [0x18000, 0x1c000). */
	d.nodes[0] = (struct drm_mm_node){ 0x8000, 0x8000, ANE_MM_BO_UNMAPPED, true };
	d.nodes[1] = (struct drm_mm_node){ 0x10000, 0x8000, ANE_MM_BO_MAPPED, true };
	d.nodes[2] = (struct drm_mm_node){ 0x18000, 0x4000, ANE_MM_PRESERVED, true };
	d.node_count = 3;

	/* Hole inside range -> allowed, host NULL. */
	assert(scratch_slot(&d, 0x4000, 0x4000, &host) == 0 && host == NULL);
	/* Unmapped BO -> allowed, returns host node. */
	assert(scratch_slot(&d, 0x8000, 0x4000, &host) == 0 && host == &d.nodes[0]);
	/* Mapped BO -> refused. */
	assert(scratch_slot(&d, 0x10000, 0x4000, &host) == -EBUSY);
	/* Preserved range -> refused. */
	assert(scratch_slot(&d, 0x18000, 0x4000, &host) == -EBUSY);
	/* Existing scratch collision -> refused. */
	d.scratch[0] = (struct ane_dart_scratch){ .iova = 0x4000, .host = NULL };
	d.scratch_pages = 1;
	assert(scratch_slot(&d, 0x4000, 0x4000, &host) == -EBUSY);
	/* Out of range (below base / above span / overflow) -> refused. */
	assert(scratch_slot(&d, 0x0, 0x4000, &host) == -ERANGE);
	assert(scratch_slot(&d, 0x104000, 0x4000, &host) == -ERANGE);
	assert(scratch_slot(&d, ~0ULL - 0x1000, 0x4000, &host) == -EINVAL);
	puts("DART scratch-slot confinement rules: PASS");
}

struct fake_tm {
	u32 evtc[2];
	u32 info[2][8];
	u32 idx[2];
	u32 status;
};

static int collect_events(struct fake_tm *tm, u32 nid, u32 td_count,
			  bool match, u32 *finished, u32 *counts)
{
	for (unsigned int line = 0; line < 2; line++) {
		u32 count = tm->evtc[line];

		if (count > ANE_TM_EVENTS_MAX)
			return -EIO;
		for (u32 n = 0; n < count; n++) {
			u32 info = tm->info[line][tm->idx[line]++];

			if (counts)
				counts[line]++;
			if (match && info == (0x05000000 | (nid << 16) |
					      (td_count - 1)))
				*finished |= BIT(line);
		}
		tm->evtc[line] = 0;
	}
	return *finished == 3 && (tm->status & TM_IS_IDLE);
}

static void test_event_matching(void)
{
	u32 finished = 0, counts[2] = { 0, 0 };
	struct fake_tm tm = { 0 };
	const u32 term = 0x05000000 | (0x40U << 16) | 0; /* 1-task, NID 0x40 */

	/* Stale event on both lines ignored (wrong task index / nid). */
	tm.evtc[0] = 1; tm.info[0][0] = 0x05400001;
	tm.evtc[1] = 1; tm.info[1][0] = 0x053f0000;
	tm.status = TM_IS_IDLE;
	assert(collect_events(&tm, 0x40, 1, true, &finished, counts) == 0);
	assert(finished == 0 && counts[0] == 1 && counts[1] == 1);

	/* Single line completion is insufficient. */
	tm.evtc[0] = 1; tm.info[0][1] = term;
	assert(collect_events(&tm, 0x40, 1, true, &finished, counts) == 0);
	assert(finished == 1);

	/* Second line without TM_IS_IDLE still waits. */
	tm.status = 0;
	tm.evtc[1] = 1; tm.info[1][1] = term;
	assert(collect_events(&tm, 0x40, 1, true, &finished, counts) == 0);
	assert(finished == 3);

	/* Once TM_IS_IDLE asserts, completion succeeds. */
	tm.status = TM_IS_IDLE;
	assert(collect_events(&tm, 0x40, 1, true, &finished, counts) == 1);

	/* Event count overflow fails closed. */
	tm.evtc[0] = ANE_TM_EVENTS_MAX + 1;
	assert(collect_events(&tm, 0x40, 1, true, &finished, counts) == -EIO);
	puts("Two-line completion event matching and overflow guard: PASS");
}

int main(void)
{
	test_scratch_slots();
	test_event_matching();
	return 0;
}
