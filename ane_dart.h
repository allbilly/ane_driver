/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Ported from omacom/linux-aurora aurora-7.3.0-6 drivers/accel/ane/ane_dart.c */
#ifndef __ANE_DART_H__
#define __ANE_DART_H__

#include "ane.h"

#define DART_T8020_STREAM_COMMAND		0x20
#define DART_T8020_STREAM_COMMAND_BUSY		BIT(2)
#define DART_T8020_STREAM_COMMAND_INVALIDATE	BIT(20)
#define DART_T8020_STREAM_SELECT		0x34
#define DART_T8020_ERROR			0x40
#define DART_T8020_ERROR_FLAG			BIT(31)
#define DART_T8020_ERROR_ADDR_LO		0x50
#define DART_T8020_ERROR_ADDR_HI		0x54

enum ane_mm_color {
	ANE_MM_BO_UNMAPPED = 0,
	ANE_MM_BO_MAPPED = 1,
	ANE_MM_SCRATCH = 2,
	ANE_MM_PRESERVED = 3,
};

void ane_dart_invalidate_all_locked(struct ane_device *ane);
void ane_dart_invalidate_all(struct ane_device *ane);
bool ane_dart_faulted(struct ane_device *ane, u64 *iova, u32 *status, int *bank);
void ane_dart_clear_faults(struct ane_device *ane);

int ane_dart_scratch_slot(struct ane_device *ane, u64 iova, u64 size,
			  struct drm_mm_node **host);
bool ane_dart_scratch_in(struct ane_device *ane, struct drm_mm_node *host);
int ane_dart_drain_fault(struct ane_device *ane, u64 fault_iova);
void ane_dart_release_scratch(struct ane_device *ane,
			      struct ane_dart_scratch *scratch, int pages);

#endif /* __ANE_DART_H__ */
