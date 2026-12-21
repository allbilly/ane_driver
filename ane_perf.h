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

/* Aperture offset of the H13 counter block. Descriptor offsets stay relative
 * to the ANE aperture (as in Apple's table); the "perf" platform resource
 * maps this page, so every access is translated by ane_perf_window_offset()
 * and a read never runs past the mapping. */
#define ANE_PERF_WINDOW_BASE 0x190c000u
#define ANE_PERF_WINDOW_SIZE 0x1000u
/* T8103 engine subrange offset in the ANE aperture (engine starts at
 * 0x26bc04000 inside the aperture at 0x26a000000). Used only to cross-check
 * a "perf" resource that claims the counter block on T8103. */
#define ANE_PERF_ENGINE_APERTURE_OFFSET 0x1c04000u

enum ane_perf_status {
	ANE_PERF_RESET = 1u << 0,
	ANE_PERF_OVERFLOW = 1u << 1,
	ANE_PERF_READ_ERROR = 1u << 2,
	/* Counter width, reset behavior or clock semantics are unverified, so
	 * deltas must not be trusted until calibration clears this. */
	ANE_PERF_UNVERIFIED = 1u << 3,
};

struct ane_perf_desc {
	const char *name;
	u32 offset;
};

/* ANEH13_PerfCtr entries in descriptor-table order: name and register
 * offset. Shared by the driver dump and the host tests. */
extern const struct ane_perf_desc ane_perf_descriptors[ANE_PERF_DESCRIPTORS];

/* Translate an aperture-relative register offset into the mapped counter
 * window. False for a NULL output, an offset below the window, a misaligned
 * offset or a 64-bit read that would cross the window end. */
bool ane_perf_window_offset(u32 aperture_offset, u32 *window_offset);

struct ane_perf_ops {
	/* True only inside the verified powered window with all flags set. */
	bool (*ready)(void *ctx);
	/* One plain 64-bit read. False means the value is unusable. */
	bool (*read)(void *ctx, u32 offset, u64 *value);
	/* Optional hardware reset/overflow bits, or NULL. */
	u32 (*status)(void *ctx);
};

struct ane_perf_sample {
	u64 seq, id, ns;
	u32 mask, status;
	bool paired; /* end[] was captured */
	u64 start[ANE_PERF_DESCRIPTORS];
	u64 raw[ANE_PERF_DESCRIPTORS];
};

struct ane_perf_ring {
	struct ane_perf_sample *slots;
	u32 capacity;
	u64 head, captured, lost;
};

/* Capture the pre-submission snapshot into a new ring slot. Returns false
 * without any read unless ready(ctx). */
bool ane_perf_begin(struct ane_perf_ring *ring, const struct ane_perf_ops *ops,
		    void *ctx, u64 id, u32 mask);

/* Capture the post-submission snapshot into the most recent slot. Marks it
 * paired. Returns false without any read unless ready(ctx). */
bool ane_perf_end(struct ane_perf_ring *ring, const struct ane_perf_ops *ops,
		  void *ctx, u64 ns);

/* Read the config register, then every selected descriptor twice with no
 * intervening work. Persistent counters return equal pairs; a counter that
 * clears on read returns its value followed by zero. Returns false without
 * any read unless ready(ctx), and false after only the config read if that
 * read fails. On success, *config holds the config register and *status the
 * hardware bits and any descriptor read errors. */
bool ane_perf_pair(const struct ane_perf_ops *ops, void *ctx, u32 mask,
		   u64 first[ANE_PERF_DESCRIPTORS],
		   u64 second[ANE_PERF_DESCRIPTORS], u64 *config, u32 *status);

#endif /* ANE_PERF_H */
