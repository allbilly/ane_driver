// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Host test: mock counter registers, no MMIO or kernel calls. */
#include <assert.h>
#include <stdio.h>
#include "../ane_perf.c"

struct fake {
	bool ready;
	bool fail_first;
	bool clear_on_read;
	u32 status;
	u64 counters[ANE_PERF_DESCRIPTORS];
	u32 offsets[ANE_PERF_DESCRIPTORS];
	unsigned int reads;
};

static bool fake_ready(void *ctx)
{
	return ctx && ((struct fake *)ctx)->ready;
}

static bool fake_read(void *ctx, u32 offset, u64 *value)
{
	struct fake *f = ctx;
	int index = -1;

	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++)
		if (f->offsets[d] == offset)
			index = d;
	assert(index >= 0);
	f->reads++;
	if (f->fail_first && f->reads == 1)
		return false;
	*value = f->counters[index];
	if (f->clear_on_read)
		f->counters[index] = 0;
	return true;
}

static u32 fake_status(void *ctx)
{
	return ((struct fake *)ctx)->status;
}

int main(void)
{
	struct ane_perf_sample slots[2];
	struct ane_perf_ring ring = { .slots = slots, .capacity = 2 };
	struct fake fake = { .ready = true };
	struct ane_perf_ops ops = {
		.ready = fake_ready, .read = fake_read, .status = fake_status,
		.offsets = fake.offsets,
	};

	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++) {
		fake.offsets[d] = 0x190c080 + 8 * d;
		fake.counters[d] = 0x100 + d;
	}

	/* Not ready: no reads and no record. */
	fake.ready = false;
	assert(!ane_perf_capture(&ring, &ops, &fake, 1, 10, 0x3ff));
	assert(fake.reads == 0 && ring.captured == 0 && ring.head == 0);

	/* Mask selects descriptors, each read once. */
	fake.ready = true;
	assert(ane_perf_capture(&ring, &ops, &fake, 7, 1234, 0x5));
	assert(fake.reads == 2);
	assert(slots[0].seq == 0 && slots[0].id == 7 && slots[0].ns == 1234);
	assert(slots[0].mask == 0x5 && slots[0].status == 0);
	assert(slots[0].raw[0] == 0x100 && slots[0].raw[2] == 0x102);
	assert(slots[0].raw[1] == 0);

	/* Adjacent snapshots with no intervening work distinguish persistent
	 * counters from ones that clear on read. */
	fake.reads = 0;
	fake.clear_on_read = true;
	fake.counters[0] = 9;
	assert(ane_perf_capture(&ring, &ops, &fake, 8, 1235, 0x1));
	assert(slots[1].raw[0] == 9);
	assert(ane_perf_capture(&ring, &ops, &fake, 9, 1236, 0x1));
	assert(slots[0].raw[0] == 0);
	fake.clear_on_read = false;
	fake.counters[0] = 9;
	assert(ane_perf_capture(&ring, &ops, &fake, 10, 1237, 0x1));
	assert(slots[1].raw[0] == 9);
	assert(ane_perf_capture(&ring, &ops, &fake, 11, 1238, 0x1));
	assert(slots[0].raw[0] == 9);

	/* Ring wrap reports the overwritten sample as lost. */
	assert(ring.captured == 5 && ring.head == 5 && ring.lost == 3);
	assert(slots[0].seq == 4 && slots[0].id == 11);
	assert(slots[1].seq == 3 && slots[1].id == 10);

	/* Status bits are recorded verbatim. */
	fake.status = ANE_PERF_RESET | ANE_PERF_OVERFLOW;
	assert(ane_perf_capture(&ring, &ops, &fake, 12, 1239, 0x1));
	assert(slots[1].status == (ANE_PERF_RESET | ANE_PERF_OVERFLOW));

	/* A failed read is explicit; remaining descriptors are still read. */
	fake.status = 0;
	fake.fail_first = true;
	fake.reads = 0;
	assert(ane_perf_capture(&ring, &ops, &fake, 13, 1240, 0x3));
	assert(slots[0].status == ANE_PERF_READ_ERROR);
	assert(fake.reads == 2);

	/* Masks are clamped to the descriptor count. */
	fake.fail_first = false;
	assert(ane_perf_capture(&ring, &ops, &fake, 14, 1241, ~0u));
	assert(slots[1].mask == (1u << ANE_PERF_DESCRIPTORS) - 1);

	/* Missing inputs are rejected without touching ops. */
	assert(!ane_perf_capture(NULL, &ops, &fake, 1, 1, 1));
	assert(!ane_perf_capture(&ring, NULL, &fake, 1, 1, 1));
	assert(!ane_perf_capture(&ring, &ops, NULL, 1, 1, 1));
	{
		struct ane_perf_ring empty = {};
		assert(!ane_perf_capture(&empty, &ops, &fake, 1, 1, 1));
	}
	printf("perf: ok\n");
	return 0;
}
