/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef ANE_GUARD_H
#define ANE_GUARD_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#endif

/* Internal T8103 one-task policy. No UAPI. All transitions under engine_lock.
 * The owner must keep private pages, domain, device and power references
 * until release(), including across close, timeout and failed recovery.
 */
#define ANE_GUARD_PAGE 16384U
enum ane_slot { AG_CMD, AG_CONST, AG_INPUT, AG_OUTPUT, AG_BOOT, AG_SLOTS };
enum ane_phase { AG_READY, AG_HELD, AG_RUNNING, AG_QUARANTINED, AG_RETIRED };
enum ane_access { AG_READ = 1, AG_WRITE = 2 };

struct ane_region {
	u64 iova, size;
	const u8 *bytes; /* private, CPU-sealed contiguous view */
	u64 physical[3]; /* page bases, in DMA order */
};

struct ane_sample {
	bool idle, pending, fault;
	u32 nid, qid;
	u64 ticks; /* monotonic extended hardware time in the event clock domain */
};

struct ane_event {
	u32 info, line;
	u64 ticks;
};

struct ane_guard_ops {
	/* Return zero only for an exclusive, empty domain with pinned snapshots. */
	int (*exclusive)(void *ctx);
	/* -ECANCELED certifies no translation was installed in a still-detached
	 * domain. Any other error leaves ownership uncertain. */
	int (*map)(void *ctx, u64 iova, u64 physical, enum ane_access access);
	/* Zero only after exactly one page was removed. */
	int (*unmap)(void *ctx, u64 iova);
	int (*sync)(void *ctx);
	int (*sample)(void *ctx, struct ane_sample *s);
	/* 0 empty, 1 event, negative error. Must read both IRQ lines. */
	int (*next)(void *ctx, struct ane_event *e);
	int (*start)(void *ctx, const struct ane_region *regions);
	int (*power_down)(void *ctx);
	int (*verify_off)(void *ctx);
	int (*power_up)(void *ctx);
	int (*verify_on)(void *ctx);
	int (*verify_domain)(void *ctx);
	void (*release)(void *ctx, bool completed);
};

struct ane_guard {
	enum ane_phase phase;
	struct ane_region regions[AG_SLOTS];
	const struct ane_guard_ops *ops;
	void *ctx;
	u64 mapped[7], fence, latest, last_sample;
	unsigned int n, lines;
	u8 fill;
	bool uncertain;
};

/* Supply sealed private pages, never user GEM mappings. begin takes
 * ownership after argument, payload and exclusive-domain checks. On error inspect phase:
 * QUARANTINED retains ownership. poll returns 1 only on validated completion,
 * 0 when pending, negative on error. An expired deadline always wins.
 */
int ane_guard_validate(const struct ane_region *regions);
int ane_guard_begin(struct ane_guard *g, const struct ane_guard_ops *ops,
		    void *ctx, const struct ane_region *regions);
int ane_guard_poll(struct ane_guard *g, bool expired);
int ane_guard_retire(struct ane_guard *g);

#endif
