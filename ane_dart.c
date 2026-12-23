// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Joshua Warren
 * Adapted for standalone Fairydust 7.1.13+ T8103 overlay where apple-dart
 * manages dart0 while dart1/dart2 share its TTBR and AIC IRQ 417 stays masked.
 */

#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/mm.h>
#include <linux/slab.h>

#include "ane_dart.h"

static void ane_dart_start_invalidate(void __iomem *regs)
{
	writel(0x1, regs + DART_T8020_STREAM_SELECT);
	writel(DART_T8020_STREAM_COMMAND_INVALIDATE,
	       regs + DART_T8020_STREAM_COMMAND);
}

static int ane_dart_wait_invalidate(struct ane_device *ane, void __iomem *regs,
				    int bank)
{
	u32 cmd;
	int ret;

	ret = readl_poll_timeout_atomic(regs + DART_T8020_STREAM_COMMAND, cmd,
					!(cmd & DART_T8020_STREAM_COMMAND_BUSY),
					1, 100);
	if (ret)
		dev_err(ane->dev, "DART bank %d TLB invalidate timed out\n",
			bank);
	return ret;
}

void ane_dart_invalidate_all_locked(struct ane_device *ane)
{
	lockdep_assert_held(&ane->iommu_lock);
	/* Independent banks share page tables. Start both invalidations
	 * before the synchronous primary flush, then check both completions.
	 */
	ane_dart_start_invalidate(ane->dart1);
	ane_dart_start_invalidate(ane->dart2);
	iommu_flush_iotlb_all(ane->domain);
	ane_dart_wait_invalidate(ane, ane->dart1, 1);
	ane_dart_wait_invalidate(ane, ane->dart2, 2);
}

void ane_dart_invalidate_all(struct ane_device *ane)
{
	mutex_lock(&ane->iommu_lock);
	ane_dart_invalidate_all_locked(ane);
	mutex_unlock(&ane->iommu_lock);
}

#define DART_T8020_ERROR_STREAM_MASK GENMASK(27, 24)
#define DART_T8020_UNMANAGED_SID15_NOTTBR 0x8f000001U

bool ane_dart_faulted(struct ane_device *ane, u64 *iova, u32 *status, int *bank)
{
	void __iomem *regs[3] = { ane->dart0, ane->dart1, ane->dart2 };

	for (int i = 0; i < 3; i++) {
		u32 err = readl(regs[i] + DART_T8020_ERROR);

		if (!(err & DART_T8020_ERROR_FLAG))
			continue;
		if (i >= 1 && err == DART_T8020_UNMANAGED_SID15_NOTTBR) {
			u64 addr = readl(regs[i] + DART_T8020_ERROR_ADDR_LO) |
				   ((u64)readl(regs[i] + DART_T8020_ERROR_ADDR_HI) << 32);

			dev_info_once(ane->dev,
				      "ignoring unmanaged dart%d stream-15 NO_TTBR latch (status=%#x iova=%#llx)\n",
				      i, err, addr);
			writel(err, regs[i] + DART_T8020_ERROR);
			continue;
		}
		if (bank)
			*bank = i;
		if (status)
			*status = err;
		if (iova)
			*iova = readl(regs[i] + DART_T8020_ERROR_ADDR_LO) |
				((u64)readl(regs[i] + DART_T8020_ERROR_ADDR_HI) << 32);
		return true;
	}
	return false;
}

void ane_dart_clear_faults(struct ane_device *ane)
{
	void __iomem *regs[3] = { ane->dart0, ane->dart1, ane->dart2 };

	for (int i = 0; i < 3; i++) {
		u32 err = readl(regs[i] + DART_T8020_ERROR);

		if (err & DART_T8020_ERROR_FLAG)
			writel(err, regs[i] + DART_T8020_ERROR);
	}
}

int ane_dart_scratch_slot(struct ane_device *ane, u64 iova, u64 size,
			  struct drm_mm_node **host)
{
	struct drm_mm *mm = &ane->mm;
	struct drm_mm_node *node;
	u64 base = ane->hw->dart.vm_base;

	*host = NULL;
	if (iova + size < iova)
		return -EINVAL;
	if (iova < base || iova - base > ane->iova_span ||
	    size > ane->iova_span - (iova - base))
		return -ERANGE;
	for (int i = 0; i < ane->scratch_pages; i++)
		if (ane->scratch[i].iova == iova)
			return -EBUSY;
	drm_mm_for_each_node_in_range(node, mm, iova, iova + size) {
		if (node->color != ANE_MM_BO_UNMAPPED ||
		    node->start > iova ||
		    node->start + node->size < iova + size)
			return -EBUSY;
		*host = node;
		return 0;
	}
	return 0;
}

bool ane_dart_scratch_in(struct ane_device *ane, struct drm_mm_node *host)
{
	for (int i = 0; i < ane->scratch_pages; i++)
		if (host && ane->scratch[i].host == host)
			return true;
	return false;
}

int ane_dart_drain_fault(struct ane_device *ane, u64 fault_iova)
{
	struct ane_dart_scratch *scratch;
	struct drm_mm_node *node = NULL, *host;
	struct page *page;
	u64 iova;
	int ret;

	lockdep_assert_held(&ane->engine_lock);
	if (ane->scratch_pages >= ANE_DART_SCRATCH_MAX)
		return -ENOSPC;
	page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!page)
		return -ENOMEM;
	iova = fault_iova & ~((1ULL << ane->shift) - 1);

	mutex_lock(&ane->iommu_lock);
	ret = ane_dart_scratch_slot(ane, iova, BIT(ane->shift), &host);
	if (ret)
		goto refuse;
	if (!host) {
		node = kzalloc(sizeof(*node), GFP_KERNEL);
		if (!node) {
			ret = -ENOMEM;
			goto refuse;
		}
		node->start = iova;
		node->size = BIT(ane->shift);
		node->color = ANE_MM_SCRATCH;
		ret = drm_mm_reserve_node(&ane->mm, node);
		if (ret) {
			kfree(node);
			goto refuse;
		}
	}

	ret = iommu_map(ane->domain, iova, page_to_phys(page),
			BIT(ane->shift), IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE,
			GFP_KERNEL);
	if (ret) {
		if (node) {
			drm_mm_remove_node(node);
			kfree(node);
		}
		goto refuse;
	}
	ane_dart_invalidate_all_locked(ane);
	/* On the polled overlay apple-dart IRQ 417 stays masked, so clear
	 * the W1C fault latch after installing the drain page and flushing
	 * TLBs before resuming the completion poll.
	 */
	ane_dart_clear_faults(ane);
	mutex_unlock(&ane->iommu_lock);

	dev_dbg(ane->dev, "fault drain: page at %#llx in %s\n", iova,
		host ? "an unmapped buffer's range" : "a hole");
	scratch = &ane->scratch[ane->scratch_pages++];
	scratch->iova = iova;
	scratch->page = page;
	scratch->node = node;
	scratch->host = host;
	return 0;

refuse:
	mutex_unlock(&ane->iommu_lock);
	__free_page(page);
	dev_dbg(ane->dev, "fault drain refused at %#llx: %d\n", iova, ret);
	return ret;
}

void ane_dart_release_scratch(struct ane_device *ane,
			      struct ane_dart_scratch *scratch, int pages)
{
	if (!pages)
		return;

	mutex_lock(&ane->iommu_lock);
	for (int i = 0; i < pages; i++) {
		size_t unmapped;

		unmapped = iommu_unmap(ane->domain, scratch[i].iova,
				       BIT(ane->shift));
		if (unmapped != BIT(ane->shift))
			dev_err(ane->dev,
				"scratch unmap short at %#llx: %zu\n",
				scratch[i].iova, unmapped);
		if (scratch[i].node) {
			drm_mm_remove_node(scratch[i].node);
			kfree(scratch[i].node);
		}
		scratch[i].node = NULL;
		scratch[i].host = NULL;
		__free_page(scratch[i].page);
		scratch[i].page = NULL;
	}
	ane_dart_invalidate_all_locked(ane);
	mutex_unlock(&ane->iommu_lock);
}
