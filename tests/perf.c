// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Host test: mock counter registers, no MMIO or kernel calls. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../ane_perf.c"

struct fake {
	bool ready;
	int fail_index;
	bool clear_on_read;
	bool fail_config;
	u32 status;
	u64 counters[ANE_PERF_DESCRIPTORS];
	u64 config;
	unsigned int reads;
	unsigned int config_reads;
	unsigned int order[256];
	unsigned int order_len;
};

static bool fake_ready(void *ctx)
{
	return ctx && ((struct fake *)ctx)->ready;
}

static bool fake_read(void *ctx, u32 offset, u64 *value)
{
	struct fake *f = ctx;
	u32 window;
	int index = -1;

	assert(ane_perf_window_offset(offset, &window));
	assert(window == offset - ANE_PERF_WINDOW_BASE);
	assert(f->order_len < 256);
	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++)
		if (ane_perf_descriptors[d].offset == offset)
			index = d;
	if (offset == ANE_PERF_WINDOW_BASE) {
		f->order[f->order_len++] = 0;
		f->config_reads++;
		if (f->fail_config)
			return false;
		*value = f->config;
		return true;
	}
	assert(index >= 0);
	f->order[f->order_len++] = index + 1;
	if (index == f->fail_index)
		return false;
	f->reads++;
	*value = f->counters[index];
	if (f->clear_on_read)
		f->counters[index] = 0;
	return true;
}

static u32 fake_status(void *ctx)
{
	return ((struct fake *)ctx)->status;
}

static const struct ane_perf_ops fake_ops = {
	.ready = fake_ready, .read = fake_read, .status = fake_status,
};

static void test_descriptor_table(void)
{
	static const char *const names[ANE_PERF_DESCRIPTORS] = {
		"ANE_NE_NOMINAL_CYCLES", "ANE_NE_THROTTLE_CYCLES",
		"ANE_NE_COMPUTE_CYCLES", "ANE_NE_INPUT_STALL_CYCLE",
		"ANE_NE_OUTPUT_STALL_CYCLES", "ANE_NE_KERNEL_STALL_CYCLES",
		"ANE_L2_THROTTLE_CYCLES", "ANE_DMA_READWRITE_BYTES",
		"ANE_DMA_READ_BYTES", "ANE_DPE_ENERGY",
	};

	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++) {
		assert(strcmp(ane_perf_descriptors[d].name, names[d]) == 0);
		assert(ane_perf_descriptors[d].offset % 8 == 0);
		for (int e = 0; e < d; e++) {
			assert(strcmp(ane_perf_descriptors[d].name,
				      ane_perf_descriptors[e].name) != 0);
			assert(ane_perf_descriptors[d].offset !=
			       ane_perf_descriptors[e].offset);
		}
	}
	/* The table is not sorted by offset: L2 throttle is sixth. */
	assert(ane_perf_descriptors[6].offset == 0x190c090);
}

static void test_window_offsets(void)
{
	u64 regs[ANE_PERF_WINDOW_SIZE / sizeof(u64)] = {};
	u32 window;

	/* The config register is the first word of the mapped page. */
	assert(ane_perf_window_offset(ANE_PERF_WINDOW_BASE, &window));
	assert(window == 0);
	/* Every descriptor lands on its own in-window word. */
	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++) {
		assert(ane_perf_window_offset(ane_perf_descriptors[d].offset,
					      &window));
		assert(window == ane_perf_descriptors[d].offset -
				 ANE_PERF_WINDOW_BASE);
		assert(window + sizeof(u64) <= ANE_PERF_WINDOW_SIZE);
		assert(regs[window / sizeof(u64)] == 0);
		regs[window / sizeof(u64)] = 0x1000 + d;
	}
	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++) {
		assert(ane_perf_window_offset(ane_perf_descriptors[d].offset,
					      &window));
		assert(regs[window / sizeof(u64)] == (u64)(0x1000 + d));
	}
	/* Below the window, misaligned and crossing the end are rejected. */
	assert(!ane_perf_window_offset(ANE_PERF_WINDOW_BASE - sizeof(u64),
				       &window));
	assert(!ane_perf_window_offset(ANE_PERF_WINDOW_BASE + 4, &window));
	assert(!ane_perf_window_offset(ANE_PERF_WINDOW_BASE +
				       ANE_PERF_WINDOW_SIZE - 4, &window));
	assert(!ane_perf_window_offset(ANE_PERF_WINDOW_BASE, NULL));
}

int main(void)
{
	struct ane_perf_sample slots[2];
	struct ane_perf_ring ring = { .slots = slots, .capacity = 2 };
	struct fake fake = { .ready = true, .fail_index = -1 };
	u64 first[ANE_PERF_DESCRIPTORS], second[ANE_PERF_DESCRIPTORS], config;
	u32 status;

	test_descriptor_table();
	test_window_offsets();
	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++)
		fake.counters[d] = 0x100 + d;

	/* Not ready: no reads and no slot. */
	fake.ready = false;
	assert(!ane_perf_begin(&ring, &fake_ops, &fake, 1, 0x3ff));
	assert(fake.reads == 0 && ring.captured == 0 && ring.head == 0);

	/* Mask selects descriptors; begin and end each read once. */
	fake.ready = true;
	assert(ane_perf_begin(&ring, &fake_ops, &fake, 7, 0x5));
	assert(fake.reads == 2);
	assert(slots[0].seq == 0 && slots[0].id == 7 && slots[0].mask == 0x5);
	assert(slots[0].start[0] == 0x100 && slots[0].start[2] == 0x102);
	assert(slots[0].start[1] == 0 && !slots[0].paired);
	fake.counters[0] = 0x200;
	fake.counters[2] = 0x202;
	assert(ane_perf_end(&ring, &fake_ops, &fake, 1234));
	assert(fake.reads == 4);
	assert(slots[0].paired && slots[0].ns == 1234);
	assert(slots[0].raw[0] == 0x200 && slots[0].raw[2] == 0x202);
	assert(slots[0].raw[1] == 0);
	/* A second end cannot overwrite a closed sample. */
	assert(!ane_perf_end(&ring, &fake_ops, &fake, 1235));

	/* An end without a begin, and an unpaired begin, stay rejected/unpaired. */
	{
		struct ane_perf_ring empty = {};
		assert(!ane_perf_end(&empty, &fake_ops, &fake, 1));
	}
	assert(ane_perf_begin(&ring, &fake_ops, &fake, 8, 0x1));
	assert(!slots[1].paired);

	/* Ring wrap reports the overwritten sample as lost. */
	assert(ane_perf_begin(&ring, &fake_ops, &fake, 9, 0x1));
	assert(ring.captured == 3 && ring.head == 3 && ring.lost == 1);
	assert(slots[0].seq == 2 && slots[0].id == 9);

	/* Status bits are recorded verbatim. */
	fake.status = ANE_PERF_RESET | ANE_PERF_OVERFLOW;
	assert(ane_perf_begin(&ring, &fake_ops, &fake, 10, 0x1));
	assert(slots[1].status == (ANE_PERF_RESET | ANE_PERF_OVERFLOW));
	fake.status = 0;

	/* A failed read is explicit; remaining descriptors are still read. */
	fake.fail_index = 1;
	fake.reads = 0;
	assert(ane_perf_begin(&ring, &fake_ops, &fake, 11, 0x3));
	assert(slots[0].status == ANE_PERF_READ_ERROR);
	assert(fake.reads == 1);
	fake.fail_index = -1;

	/* Masks are clamped to the descriptor count. */
	assert(ane_perf_begin(&ring, &fake_ops, &fake, 12, ~0u));
	assert(slots[1].mask == (1u << ANE_PERF_DESCRIPTORS) - 1);

	/* Idle pair: persistent counters repeat, clearing ones drop to zero. */
	fake.clear_on_read = false;
	fake.counters[3] = 0x55;
	assert(ane_perf_pair(&fake_ops, &fake, 0x8, first, second, &config, &status));
	assert(first[3] == 0x55 && second[3] == 0x55 && status == 0);
	fake.clear_on_read = true;
	assert(ane_perf_pair(&fake_ops, &fake, 0x8, first, second, &config, &status));
	assert(first[3] == 0x55 && second[3] == 0);
	/* Two zeros cannot distinguish persistent from clearing. */
	assert(ane_perf_pair(&fake_ops, &fake, 0x8, first, second, &config, &status));
	assert(first[3] == 0 && second[3] == 0);
	fake.clear_on_read = false;

	/* Config is read first. Mask 0 is config-only; mask 0x100 selects
	 * DMA read (index 8) and reads it twice after config. */
	fake.config = 0x00000fff00000fff;
	fake.reads = fake.config_reads = fake.order_len = 0;
	assert(ane_perf_pair(&fake_ops, &fake, 0, first, second, &config, &status));
	assert(fake.config_reads == 1 && fake.reads == 0);
	assert(config == 0x00000fff00000fff);
	assert(fake.order_len == 1 && fake.order[0] == 0);
	fake.reads = fake.config_reads = fake.order_len = 0;
	assert(ane_perf_pair(&fake_ops, &fake, 0x100, first, second, &config, &status));
	assert(fake.config_reads == 1 && fake.reads == 2);
	assert(fake.order_len == 3 && fake.order[0] == 0 &&
	       fake.order[1] == 9 && fake.order[2] == 9);
	/* A failed config read stops before any descriptor. */
	fake.fail_config = true;
	fake.reads = 0;
	status = 0;
	assert(!ane_perf_pair(&fake_ops, &fake, 0x1, first, second, &config, &status));
	assert(fake.reads == 0 && (status & ANE_PERF_READ_ERROR));
	fake.fail_config = false;

	/* Pair status includes read errors; not ready does no reads. */
	fake.fail_index = 2;
	assert(ane_perf_pair(&fake_ops, &fake, 0x4, first, second, &config, &status));
	assert(status & ANE_PERF_READ_ERROR);
	fake.fail_index = -1;
	fake.reads = fake.config_reads = 0;
	fake.ready = false;
	assert(!ane_perf_pair(&fake_ops, &fake, 0x1, first, second, &config, &status));
	assert(fake.reads == 0 && fake.config_reads == 0);

	/* Missing inputs are rejected without touching ops. */
	fake.ready = true;
	fake.reads = fake.config_reads = 0;
	fake.status = ANE_PERF_UNVERIFIED;
	assert(ane_perf_pair(&fake_ops, &fake, 0, first, second, &config, &status));
	assert(fake.reads == 0 && fake.config_reads == 1 &&
	       status == ANE_PERF_UNVERIFIED);
	fake.status = 0;
	assert(!ane_perf_begin(NULL, &fake_ops, &fake, 1, 1));
	assert(!ane_perf_begin(&ring, NULL, &fake, 1, 1));
	assert(!ane_perf_begin(&ring, &fake_ops, NULL, 1, 1));
	assert(!ane_perf_end(&ring, NULL, &fake, 1));
	assert(!ane_perf_pair(&fake_ops, &fake, 1, first, second, &config, NULL));
	assert(!ane_perf_pair(&fake_ops, &fake, 1, first, second, NULL, &status));
	assert(!ane_perf_pair(NULL, &fake, 1, first, second, &config, &status));
	{
		struct ane_perf_ring empty = {};
		assert(!ane_perf_begin(&empty, &fake_ops, &fake, 1, 1));
	}

	/* A failed end read still closes the sample and records the error. */
	{
		struct ane_perf_sample one[1];
		struct ane_perf_ring ring1 = { .slots = one, .capacity = 1 };

		fake.fail_index = 0;
		assert(ane_perf_begin(&ring1, &fake_ops, &fake, 20, 0x1));
		assert(ane_perf_end(&ring1, &fake_ops, &fake, 99));
		assert(one[0].paired && one[0].ns == 99);
		assert(one[0].status == ANE_PERF_READ_ERROR);
		assert(!ane_perf_end(&ring1, &fake_ops, &fake, 100));
		fake.fail_index = -1;
	}
	printf("perf: ok\n");
	return 0;
}
