// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Raw H13 counter snapshots. Descriptor semantics stay with the analyzer. */
#include "ane_perf.h"

/* From the T8103 25G83 __DATA table (docs/freeane-driver-scope.md). Keep this
 * the only copy: the dump, the MMIO offsets and the host tests all use it. */
const struct ane_perf_desc ane_perf_descriptors[ANE_PERF_DESCRIPTORS] = {
	{ "ANE_NE_NOMINAL_CYCLES", 0x190c080 },
	{ "ANE_NE_THROTTLE_CYCLES", 0x190c088 },
	{ "ANE_NE_COMPUTE_CYCLES", 0x190c098 },
	{ "ANE_NE_INPUT_STALL_CYCLE", 0x190c0a0 },
	{ "ANE_NE_OUTPUT_STALL_CYCLES", 0x190c0a8 },
	{ "ANE_NE_KERNEL_STALL_CYCLES", 0x190c0b0 },
	{ "ANE_L2_THROTTLE_CYCLES", 0x190c090 },
	{ "ANE_DMA_READWRITE_BYTES", 0x190c0b8 },
	{ "ANE_DMA_READ_BYTES", 0x190c0c0 },
	{ "ANE_DPE_ENERGY", 0x190c0c8 },
};

bool ane_perf_window_offset(u32 aperture_offset, u32 *window_offset)
{
	u32 offset;

	if (!window_offset || aperture_offset < ANE_PERF_WINDOW_BASE ||
	    aperture_offset % sizeof(u64))
		return false;
	offset = aperture_offset - ANE_PERF_WINDOW_BASE;
	if (offset > ANE_PERF_WINDOW_SIZE - sizeof(u64))
		return false;
	*window_offset = offset;
	return true;
}

static u32 ane_perf_mask(u32 mask)
{
	return mask & ((1u << ANE_PERF_DESCRIPTORS) - 1);
}

static u32 ane_perf_read_mask(const struct ane_perf_ops *ops, void *ctx,
			      u32 mask, u64 values[ANE_PERF_DESCRIPTORS])
{
	u32 status = ops->status ? ops->status(ctx) : 0;

	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++) {
		values[d] = 0;
		if (!(mask & (1u << d)))
			continue;
		if (!ops->read(ctx, ane_perf_descriptors[d].offset, &values[d]))
			status |= ANE_PERF_READ_ERROR;
	}
	return status;
}

static bool ane_perf_ready(const struct ane_perf_ops *ops, void *ctx)
{
	return ops && ops->ready && ops->read && ops->ready(ctx);
}

bool ane_perf_begin(struct ane_perf_ring *ring, const struct ane_perf_ops *ops,
		    void *ctx, u64 id, u32 mask)
{
	struct ane_perf_sample *sample;

	if (!ring || !ring->slots || !ring->capacity || !ane_perf_ready(ops, ctx))
		return false;
	if (ring->head >= ring->capacity)
		ring->lost++;
	sample = &ring->slots[ring->head++ % ring->capacity];
	sample->seq = ring->captured++;
	sample->id = id;
	sample->ns = 0;
	sample->mask = ane_perf_mask(mask);
	sample->paired = false;
	sample->status = ane_perf_read_mask(ops, ctx, sample->mask, sample->start);
	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++)
		sample->raw[d] = 0;
	return true;
}

bool ane_perf_end(struct ane_perf_ring *ring, const struct ane_perf_ops *ops,
		  void *ctx, u64 ns)
{
	struct ane_perf_sample *sample;

	if (!ring || !ring->slots || !ring->capacity || !ring->head ||
	    !ane_perf_ready(ops, ctx))
		return false;
	sample = &ring->slots[(ring->head - 1) % ring->capacity];
	if (sample->paired)
		return false;
	sample->status |= ane_perf_read_mask(ops, ctx, sample->mask, sample->raw);
	sample->ns = ns;
	sample->paired = true;
	return true;
}

bool ane_perf_pair(const struct ane_perf_ops *ops, void *ctx, u32 mask,
		   u64 first[ANE_PERF_DESCRIPTORS],
		   u64 second[ANE_PERF_DESCRIPTORS], u64 *config, u32 *status)
{
	u32 bits;

	if (!first || !second || !config || !status || !ane_perf_ready(ops, ctx))
		return false;
	/* Config first: it separates a disabled block from counters that are
	 * enabled but read zero. A failed config read stops here, before any
	 * descriptor access; mask 0 therefore reads only config. */
	if (!ops->read(ctx, ANE_PERF_WINDOW_BASE, config)) {
		*status = ANE_PERF_READ_ERROR;
		return false;
	}
	mask = ane_perf_mask(mask);
	bits = ane_perf_read_mask(ops, ctx, mask, first);
	bits |= ane_perf_read_mask(ops, ctx, mask, second);
	*status = bits;
	return true;
}
