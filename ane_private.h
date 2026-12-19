/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef ANE_PRIVATE_H
#define ANE_PRIVATE_H
#include "ane_guard.h"

struct device;
struct iommu_domain;

/* Single-use job, zero-initialized, owned under engine_lock. No user handles.
 * Keep this object alive through quarantine; discard is pre-handoff only.
 */
struct ane_private {
	struct ane_guard guard;
	struct ane_guard_ops ops;
	struct ane_region regions[AG_SLOTS];
	struct device *dev;
	struct iommu_domain *domain;
	unsigned int mapped;
	bool sealed, uncertain, completed;
	u8 output[64];
};

int ane_private_stage(struct ane_private *job, struct device *dev,
		      const u8 *text, u64 text_size, const u8 *input,
		      u64 input_size, u8 fill);
int ane_private_discard(struct ane_private *job);

#endif
