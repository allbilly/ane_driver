// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2022 Eileen Yoon <eyn@gmx.com> */

#ifndef __ANE_H__
#define __ANE_H__

#include <linux/atomic.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>

#include <drm/drm_device.h>
#include <drm/drm_mm.h>

#include "uapi/drm/ane_accel.h"
#include "ane_perf.h"

#define ANE_DART_SCRATCH_MAX 64

struct ane_dart_scratch {
	u64 iova;
	struct page *page;
	struct drm_mm_node *node;
	struct drm_mm_node *host;
};

struct ane_device {
	struct drm_device drm;
	struct device *dev;
	const struct ane_hw *hw;

	struct device **pd_dev;
	struct device_link **pd_link;
	int pd_count;

	void __iomem *engine;
	void __iomem *perf_base;
	void __iomem *dart0;
	void __iomem *dart1;
	void __iomem *dart2;

	struct drm_mm mm;
	struct iommu_domain *domain;
	unsigned long shift;
	u64 iova_span;

	struct ane_dart_scratch scratch[ANE_DART_SCRATCH_MAX];
	int scratch_pages;

	struct list_head bo_list;
	struct list_head mapped_list;
	struct list_head preserved_list;
	u64 job_seq;
	u64 mapped_client;
	struct ane_boost {
		struct mutex lock;
		struct delayed_work off;
		struct notifier_block nb;
		struct ane_boost_slot *slots;
		int nslots;
		unsigned long last_end;
		atomic_t stopping;
		bool nb_registered;
		bool busy;
		bool on;
	} boost;

	atomic_t wedged;
	bool removed;

	int irq;
	int dart_irq;

	struct mutex iommu_lock;
	struct mutex engine_lock;
	bool bars_valid;
	int bars_qid;
	u32 bars[ANE_TILE_COUNT];
	struct ane_timeline *timeline;
	struct dentry *timeline_file;
	struct ane_perf_ring perf;
	struct dentry *perf_file;
	struct dentry *perf_pair_file;
	spinlock_t stats_lock;
	u64 busy_ns, busy_since, completed_jobs;
	bool stats_registered;
};

int ane_boost_init(struct ane_device *ane);
void ane_boost_begin(struct ane_device *ane);
void ane_boost_end(struct ane_device *ane);
void ane_boost_suspend(struct ane_device *ane);
void ane_boost_exit(struct ane_device *ane);

struct ane_hw {
	struct {
		u64 vm_base;
		u64 vm_size;
	} dart;
};

struct ane_request {
	int qid;
	u32 nid;
	u32 td_size;
	u32 td_count;
	u32 btsp_iova;
	u32 bar[ANE_TILE_COUNT];
	bool profile_submit;
	u64 lookup_ns, lock_ns, confine_ns;
	u64 enqueue_ns;
};

#endif /* __ANE_H__ */
