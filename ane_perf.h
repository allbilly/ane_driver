/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef ANE_PERF_H
#define ANE_PERF_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t u32;
typedef uint64_t u64;
#endif

/* H13 counter block: ten 64-bit descriptors. The static M1 table selects one
 * 64-bit read per descriptor; the sixteen-instance sum path needs runtime
 * entry flags that are zero there. Raw values only; no scale, wrap or reset
 * inference happens here. */
#define ANE_PERF_DESCRIPTORS 10

enum ane_perf_status {
	ANE_PERF_RESET = 1u << 0,
	ANE_PERF_OVERFLOW = 1u << 1,
	ANE_PERF_READ_ERROR = 1u << 2,
};

struct ane_perf_ops {
	/* True only inside the verified powered window with all flags set. */
	bool (*ready)(void *ctx);
	/* One high-word-agreement read. False means the value is unusable. */
	bool (*read)(void *ctx, u32 offset, u64 *value);
	/* Optional hardware reset/overflow bits, or NULL. */
	u32 (*status)(void *ctx);
	/* ANE_PERF_DESCRIPTORS MMIO offsets, in descriptor-table order. */
	const u32 *offsets;
};

struct ane_perf_sample {
	u64 seq, id, ns;
	u32 mask, status;
	u64 raw[ANE_PERF_DESCRIPTORS];
};

struct ane_perf_ring {
	struct ane_perf_sample *slots;
	u32 capacity;
	u64 head, captured, lost;
};

/* Capture one submission. Overwrites the oldest sample when full and counts
 * it as lost. Returns false without any read unless ready(ctx). */
bool ane_perf_capture(struct ane_perf_ring *ring, const struct ane_perf_ops *ops,
		      void *ctx, u64 id, u64 ns, u32 mask);

#endif /* ANE_PERF_H */
