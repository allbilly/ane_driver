// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Raw H13 counter snapshots. Descriptor semantics stay with the analyzer. */
#include "ane_perf.h"

bool ane_perf_capture(struct ane_perf_ring *ring, const struct ane_perf_ops *ops,
		      void *ctx, u64 id, u64 ns, u32 mask)
{
	struct ane_perf_sample *sample;
	u32 status = 0;

	if (!ring || !ring->slots || !ring->capacity || !ops || !ops->ready ||
	    !ops->read || !ops->offsets || !ops->ready(ctx))
		return false;
	if (ops->status)
		status = ops->status(ctx);
	if (ring->head >= ring->capacity)
		ring->lost++;
	sample = &ring->slots[ring->head++ % ring->capacity];
	sample->seq = ring->captured++;
	sample->id = id;
	sample->ns = ns;
	sample->mask = mask & ((1u << ANE_PERF_DESCRIPTORS) - 1);
	sample->status = status;
	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++) {
		for (int i = 0; i < ANE_PERF_INSTANCES; i++)
			sample->raw[d][i] = 0;
		if (!(sample->mask & (1u << d)))
			continue;
		for (int i = 0; i < ANE_PERF_INSTANCES; i++) {
			if (!ops->read(ctx, ops->offsets[d], &sample->raw[d][i]))
				sample->status |= ANE_PERF_READ_ERROR;
		}
	}
	return true;
}
