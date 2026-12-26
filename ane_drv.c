// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2022 Eileen Yoon <eyn@gmx.com>
 * Per-job DART confinement and wedge preservation ported from
 * omacom/linux-aurora aurora-7.3.0-6 drivers/accel/ane/ane_drv.c.
 */

#include <linux/interrupt.h>
#include <linux/iommu.h>
#include <linux/module.h>
#include <linux/of_device.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>

#include "ane.h"
#include "ane_dart.h"
#include "ane_tm.h"
#include "ane_submit.h"

#define CMD_BUF_BDX 0
#define KRN_BUF_BDX 1

static bool map_wc;
module_param(map_wc, bool, 0644);
MODULE_PARM_DESC(map_wc, "Map GEM buffers write-combining instead of cacheable (default N)");

static bool retain_client;
module_param(retain_client, bool, 0644);
MODULE_PARM_DESC(retain_client, "Keep this DRM client's previous BOs accessible between jobs (default N: strict per-job DMA)");

struct ane_bo {
	struct drm_gem_object base;
	struct list_head node;
	struct list_head mapped_node;
	struct drm_mm_node *mm;
	struct sg_table sgt;
	u32 npages;
	struct page **pages;
	dma_addr_t iova;
	u64 client_id;
	u64 job_seq;
	bool mapped;
};

struct ane_preserved {
	struct list_head list;
	struct drm_mm_node *mm;
	struct page **pages;
	u32 npages;
	bool mapped;
};

#define to_bo(gem) (container_of(gem, struct ane_bo, base))

static struct ane_bo *bo_lookup(struct drm_file *file, u32 handle)
{
	struct drm_gem_object *gem = drm_gem_object_lookup(file, handle);

	if (!gem)
		return NULL;
	return to_bo(gem);
}

static size_t ane_bo_iova_size(u32 npages, unsigned long shift)
{
	return (size_t)npages << shift;
}

static unsigned long ane_iommu_clear_range(struct ane_device *ane,
					   u64 start, u64 end)
{
	size_t page_size = 1UL << ane->shift;
	unsigned long cleared = 0;

	lockdep_assert_held(&ane->iommu_lock);
	for (u64 iova = start; iova < end; iova += page_size) {
		if (iommu_unmap(ane->domain, iova, page_size) == page_size)
			cleared++;
	}
	return cleared;
}

static int ane_iommu_map_batch(struct ane_device *ane, struct ane_bo *bo,
			       int prot)
{
	size_t size = ane_bo_iova_size(bo->npages, ane->shift);
	unsigned long strays;
	ssize_t mapped;

	lockdep_assert_held(&ane->iommu_lock);
	mapped = iommu_map_sgtable(ane->domain, bo->iova, &bo->sgt, prot);
	if (mapped == -EEXIST) {
		strays = ane_iommu_clear_range(ane, bo->iova, bo->iova + size);
		if (strays) {
			dev_warn(ane->dev,
				 "cleared %lu stray DART PTE(s) in %#llx+%#zx\n",
				 strays, bo->iova, size);
			mapped = iommu_map_sgtable(ane->domain, bo->iova,
						   &bo->sgt, prot);
		}
	}

	if (mapped >= 0 && (size_t)mapped != size) {
		ane_iommu_clear_range(ane, bo->iova, bo->iova + size);
		mapped = -EIO;
	}
	if (mapped < 0) {
		dev_err(ane->dev, "iommu_map_sgtable failed at %#llx+%#zx: %zd\n",
			bo->iova, size, mapped);
		return mapped;
	}
	return 0;
}

static int ane_iommu_reserve(struct ane_device *ane, struct ane_bo *bo)
{
	int err;

	lockdep_assert_held(&ane->engine_lock);
	if (bo->mm)
		return -EBUSY;

	bo->mm = kzalloc(sizeof(*bo->mm), GFP_KERNEL);
	if (!bo->mm)
		return -ENOMEM;

	mutex_lock(&ane->iommu_lock);
	err = drm_mm_insert_node_generic(&ane->mm, bo->mm,
					 ane_bo_iova_size(bo->npages, ane->shift),
					 1UL << ane->shift, ANE_MM_BO_UNMAPPED,
					 0);
	mutex_unlock(&ane->iommu_lock);
	if (err < 0) {
		dev_err(ane->dev, "out of ANE space: %d\n", err);
		kfree(bo->mm);
		bo->mm = NULL;
		return err;
	}

	bo->iova = bo->mm->start;
	return 0;
}

static int ane_bo_dart_map_locked(struct ane_device *ane, struct ane_bo *bo)
{
	int err;

	lockdep_assert_held(&ane->engine_lock);
	lockdep_assert_held(&ane->iommu_lock);
	if (bo->mapped)
		return 0;
	if (!bo->mm)
		return -EINVAL;
	if (WARN_ON_ONCE(ane_dart_scratch_in(ane, bo->mm)))
		return -EBUSY;

	err = ane_iommu_map_batch(ane, bo,
				  IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE);
	if (err < 0)
		return err;

	bo->mm->color = ANE_MM_BO_MAPPED;
	bo->mapped = true;
	list_add_tail(&bo->mapped_node, &ane->mapped_list);
	return 0;
}

static bool ane_bo_dart_unmap_locked(struct ane_device *ane, struct ane_bo *bo,
				     struct iommu_iotlb_gather *gather)
{
	size_t size = ane_bo_iova_size(bo->npages, ane->shift);
	size_t unmapped;

	lockdep_assert_held(&ane->engine_lock);
	lockdep_assert_held(&ane->iommu_lock);
	if (!bo->mapped)
		return false;

	unmapped = iommu_unmap_fast(ane->domain, bo->iova, size, gather);
	if (unmapped != size) {
		dev_err(ane->dev, "unmap short at %#llx+%#zx: %zu\n",
			bo->iova, size, unmapped);
		ane_iommu_clear_range(ane, bo->iova, bo->iova + size);
	}
	bo->mm->color = ANE_MM_BO_UNMAPPED;
	list_del_init(&bo->mapped_node);
	bo->mapped = false;
	return true;
}

static void ane_iommu_unmap_pages(struct ane_device *ane, struct ane_bo *bo)
{
	struct iommu_iotlb_gather gather;
	struct drm_mm_node *mm = bo->mm;

	lockdep_assert_held(&ane->engine_lock);
	if (!mm)
		return;

	list_del_init(&bo->node);
	iommu_iotlb_gather_init(&gather);

	mutex_lock(&ane->iommu_lock);
	if (ane_bo_dart_unmap_locked(ane, bo, &gather))
		iommu_iotlb_sync(ane->domain, &gather);
	WARN_ON_ONCE(ane_dart_scratch_in(ane, mm));
	drm_mm_remove_node(mm);
	bo->mm = NULL;
	bo->iova = 0;
	mutex_unlock(&ane->iommu_lock);

	kfree(mm);
}

static int ane_dart_confine(struct ane_device *ane, struct ane_bo **job,
			    int count, u64 client)
{
	struct iommu_iotlb_gather gather;
	struct ane_bo *bo, *tmp;
	bool dirty = false;
	u64 seq;
	int err = 0;

	lockdep_assert_held(&ane->engine_lock);
	/* A shared handle may name a foreign BO. Fall back to strict mode for
	 * the entire job; never cache a mixed set under one client's ID.
	 */
	if (!READ_ONCE(retain_client))
		client = 0;
	for (int i = 0; client && i < count; i++)
		if (job[i]->client_id != client)
			client = 0;
	seq = ++ane->job_seq;
	for (int i = 0; i < count; i++)
		job[i]->job_seq = seq;

	iommu_iotlb_gather_init(&gather);
	mutex_lock(&ane->iommu_lock);

	if (!ane_can_reuse_domain(ane->mapped_client, client)) {
		list_for_each_entry_safe(bo, tmp, &ane->mapped_list, mapped_node)
			if (bo->job_seq != seq)
				dirty |= ane_bo_dart_unmap_locked(ane, bo, &gather);
	}
	ane->mapped_client = 0;

	/* Complete fast unmaps before installing the next job's mappings. */
	if (dirty)
		iommu_iotlb_sync(ane->domain, &gather);
	for (int i = 0; i < count; i++) {
		err = ane_bo_dart_map_locked(ane, job[i]);
		if (err)
			break;
	}

	if (!err)
		ane->mapped_client = client;
	mutex_unlock(&ane->iommu_lock);
	return err;
}

static void ane_preserve_bo(struct ane_device *ane, struct ane_bo *bo)
{
	struct ane_preserved *p;

	lockdep_assert_held(&ane->engine_lock);
	mutex_lock(&ane->iommu_lock);
	bo->mm->color = ANE_MM_PRESERVED;
	mutex_unlock(&ane->iommu_lock);

	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p) {
		dev_err(ane->dev, "wedged: preserve registry full, leaking\n");
		bo->mm = NULL;
		bo->pages = NULL;
		return;
	}
	p->mm = bo->mm;
	p->pages = bo->pages;
	p->npages = bo->npages;
	p->mapped = bo->mapped;
	list_add_tail(&p->list, &ane->preserved_list);
	bo->mm = NULL;
	bo->pages = NULL;
}

static void ane_reclaim_preserved(struct ane_device *ane)
{
	struct ane_preserved *p, *tmp;
	unsigned long count = 0;

	lockdep_assert_held(&ane->engine_lock);
	ane_dart_release_scratch(ane, ane->scratch, ane->scratch_pages);
	ane->scratch_pages = 0;

	list_for_each_entry_safe(p, tmp, &ane->preserved_list, list) {
		u64 iova = p->mm->start;

		mutex_lock(&ane->iommu_lock);
		for (u32 i = 0; p->mapped && i < p->npages; i++) {
			size_t unmapped;

			unmapped = iommu_unmap(ane->domain,
					       iova + ((u64)i << ane->shift),
					       1UL << ane->shift);
			if (unmapped != 1UL << ane->shift)
				dev_err(ane->dev,
					"preserved unmap short at %#llx: %zu\n",
					iova + ((u64)i << ane->shift),
					unmapped);
		}
		drm_mm_remove_node(p->mm);
		mutex_unlock(&ane->iommu_lock);

		kfree(p->mm);
		for (u32 i = 0; i < p->npages; i++)
			put_page(p->pages[i]);
		kfree(p->pages);
		list_del(&p->list);
		kfree(p);
		count++;
	}
	if (count)
		dev_info(ane->dev, "reclaimed %lu wedge-preserved mapping(s)\n",
			 count);
}

static void ane_gem_object_free(struct drm_gem_object *gem)
{
	struct ane_device *ane = gem->dev->dev_private;
	struct ane_bo *bo = to_bo(gem);

	mutex_lock(&ane->engine_lock);
	if (bo->mm) {
		if ((atomic_read(&ane->wedged) && bo->mapped) ||
		    ane_dart_scratch_in(ane, bo->mm)) {
			dev_err(ane->dev, "wedged: preserving bo mapping\n");
			list_del_init(&bo->node);
			list_del_init(&bo->mapped_node);
			ane_preserve_bo(ane, bo);
			bo->mapped = false;
		} else {
			ane_iommu_unmap_pages(ane, bo);
		}
	}
	mutex_unlock(&ane->engine_lock);

	sg_free_table(&bo->sgt);
	if (bo->pages) {
		drm_gem_put_pages(gem, bo->pages, true, true);
		bo->pages = NULL;
	}
	drm_gem_object_release(gem);
	kfree(bo);
}

static vm_fault_t ane_gem_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct drm_gem_object *gem = vma->vm_private_data;
	struct ane_bo *bo = to_bo(gem);
	struct page *page;
	pgoff_t offset;

	if (!bo->pages)
		return VM_FAULT_SIGBUS;

	offset = (vmf->address - vma->vm_start) >> PAGE_SHIFT;
	if (offset >= bo->npages)
		return VM_FAULT_SIGBUS;
	page = bo->pages[offset];

	return vmf_insert_page(vma, vmf->address, page);
}

static const struct vm_operations_struct drm_gem_ane_vm_ops = {
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
	.fault = ane_gem_vm_fault,
};

static const struct drm_gem_object_funcs ane_gem_object_funcs = {
	.free = ane_gem_object_free,
	.vm_ops = &drm_gem_ane_vm_ops,
};

static int ane_bo_init(struct drm_device *drm, void *data,
		       struct drm_file *file)
{
	struct ane_device *ane = drm->dev_private;
	struct drm_ane_bo_init *args = data;
	struct drm_gem_object *gem;
	struct ane_bo *bo;
	u64 rounded;
	int err;

	if (args->pad || !args->size)
		return -EINVAL;
	rounded = round_up(args->size, PAGE_SIZE);
	if (rounded < args->size || rounded > ane->iova_span)
		return -EINVAL;

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return -ENOMEM;
	INIT_LIST_HEAD(&bo->node);
	INIT_LIST_HEAD(&bo->mapped_node);
	bo->client_id = file->client_id;

	gem = &bo->base;
	gem->funcs = &ane_gem_object_funcs;
	err = drm_gem_object_init(drm, gem, rounded);
	if (err < 0)
		goto free;

	err = drm_gem_create_mmap_offset(gem);
	if (err < 0)
		goto put_object;

	args->offset = drm_vma_node_offset_addr(&gem->vma_node);

	bo->npages = gem->size >> PAGE_SHIFT;
	bo->pages = drm_gem_get_pages(gem);
	if (IS_ERR(bo->pages)) {
		err = PTR_ERR(bo->pages);
		bo->pages = NULL;
		goto put_object;
	}

	err = sg_alloc_table_from_pages(&bo->sgt, bo->pages, bo->npages, 0,
					ane_bo_iova_size(bo->npages, ane->shift),
					GFP_KERNEL);
	if (err)
		goto put_object;

	mutex_lock(&ane->engine_lock);
	if (ane->removed || atomic_read(&ane->wedged)) {
		if (atomic_read(&ane->wedged))
			dev_err_ratelimited(ane->dev,
					    "wedged: refusing bo init\n");
		err = -ENODEV;
		goto unlock_put;
	}

	err = ane_iommu_reserve(ane, bo);
	if (err < 0)
		goto unlock_put;
	list_add_tail(&bo->node, &ane->bo_list);

	err = drm_gem_handle_create(file, gem, &args->handle);
	mutex_unlock(&ane->engine_lock);
	drm_gem_object_put(gem);
	return err;

unlock_put:
	mutex_unlock(&ane->engine_lock);
put_object:
	drm_gem_object_put(gem);
	return err;
free:
	kfree(bo);
	return err;
}

static int ane_bo_free(struct drm_device *drm, void *data,
		       struct drm_file *file)
{
	struct ane_device *ane = drm->dev_private;
	struct drm_ane_bo_free *args = data;
	struct ane_bo *bo;

	if (args->pad)
		return -EINVAL;

	mutex_lock(&ane->engine_lock);
	if (ane->removed || atomic_read(&ane->wedged)) {
		if (atomic_read(&ane->wedged))
			dev_err_ratelimited(ane->dev,
					    "wedged: refusing bo free\n");
		mutex_unlock(&ane->engine_lock);
		return -ENODEV;
	}
	bo = bo_lookup(file, args->handle);
	mutex_unlock(&ane->engine_lock);
	if (!bo)
		return -EINVAL;

	drm_gem_handle_delete(file, args->handle);
	drm_gem_object_put(&bo->base);
	return 0;
}

static int ane_submit(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct ane_device *ane = drm->dev_private;
	struct drm_ane_submit *args = data;
	struct ane_bo *bo;
	struct ane_bo *buffers[ANE_TILE_COUNT] = {};
	struct ane_bo *btsp = NULL;
	struct ane_bo *job[ANE_TILE_COUNT + 1];
	struct ane_request req;
	u64 start = 0, locking = 0, locked = 0;
	int njob = 0;
	int err = -EINVAL;

	memset(&req, 0, sizeof(req));

	if (args->pad || !args->tsk_size || !args->td_count ||
	    args->td_count > 0xffff || args->td_size < 4 ||
	    args->td_size > 0x40000 || (args->td_size & 3) ||
	    !args->handles[CMD_BUF_BDX] || args->handles[KRN_BUF_BDX] ||
	    !args->btsp_handle) {
		return -EINVAL;
	}

	if (atomic_read(&ane->wedged)) {
		dev_err_ratelimited(ane->dev, "wedged: refusing submit\n");
		return -ECANCELED;
	}

	req.qid = 4;
	req.nid = ANE_FIFO_NID;
	req.td_size = args->td_size;
	req.td_count = args->td_count;
	req.profile_submit = ane_tm_profiling();
	if (req.profile_submit)
		start = ktime_get_ns();

	for (int bdx = 0; bdx < ANE_TILE_COUNT; bdx++) {
		if (args->handles[bdx]) {
			bo = bo_lookup(file, args->handles[bdx]);
			buffers[bdx] = bo;
			if (!bo || !bo->iova)
				goto put_buffers;
			req.bar[bdx] = lower_32_bits(bo->iova);
		}
	}

	btsp = bo_lookup(file, args->btsp_handle);
	if (!btsp || !btsp->iova ||
	    ane_check_sizes(args->td_count, args->td_size, args->tsk_size,
			    buffers[CMD_BUF_BDX]->base.size, btsp->base.size))
		goto put_buffers;
	req.btsp_iova = lower_32_bits(btsp->iova);

	/*
	 * The microcode and weights are packed @ 16 gran for bank aligned
	 * access. Since this isn't page aligned, we represent the two as one
	 * buffer and calculate the delimiter (where the weights would start).
	 */
	req.bar[KRN_BUF_BDX] =
		req.bar[CMD_BUF_BDX] + round_up(args->tsk_size, ANE_CMD_GRAN);

	for (int bdx = 0; bdx < ANE_TILE_COUNT; bdx++)
		if (buffers[bdx])
			job[njob++] = buffers[bdx];
	job[njob++] = btsp;

	if (req.profile_submit)
		locking = ktime_get_ns();
	mutex_lock(&ane->engine_lock);
	if (req.profile_submit)
		locked = ktime_get_ns();
	if (ane->removed) {
		err = -ENODEV;
		goto unlock;
	}
	if (atomic_read(&ane->wedged)) {
		dev_err_ratelimited(ane->dev, "wedged: refusing submit\n");
		err = -ECANCELED;
		goto unlock;
	}

	err = ane_dart_confine(ane, job, njob, file->client_id);
	if (req.profile_submit) {
		req.lookup_ns = locking - start;
		req.lock_ns = locked - locking;
		req.confine_ns = ktime_get_ns() - locked;
	}
	if (err) {
		dev_err_ratelimited(ane->dev, "job buffers not mapped: %d\n",
				    err);
		goto unlock;
	}

	err = ane_tm_enqueue(ane, &req);
	if (err < 0)
		goto unlock;

	/* Keep the shared provider IRQ from consuming the fault latch while
	 * the serialized completion poll is responsible for fault handling.
	 */
	ane_boost_begin(ane);
	disable_irq(ane->dart_irq);
	err = ane_tm_execute(ane, &req);
	enable_irq(ane->dart_irq);
	ane_boost_end(ane);
	if (err) {
		ane->mapped_client = 0;
		ane->bars_valid = false;
	}

unlock:
	mutex_unlock(&ane->engine_lock);
put_buffers:
	if (btsp)
		drm_gem_object_put(&btsp->base);
	for (int bdx = 0; bdx < ANE_TILE_COUNT; bdx++)
		if (buffers[bdx])
			drm_gem_object_put(&buffers[bdx]->base);
	return err;
}

static const struct drm_ioctl_desc ane_drm_ioctls[] = {
	DRM_IOCTL_DEF_DRV(ANE_BO_INIT, ane_bo_init, 0),
	DRM_IOCTL_DEF_DRV(ANE_BO_FREE, ane_bo_free, 0),
	DRM_IOCTL_DEF_DRV(ANE_SUBMIT, ane_submit, 0),
};

static int ane_drm_open(struct drm_device *drm, struct drm_file *file)
{
	struct ane_device *ane = drm->dev_private;
	int err;

	err = pm_runtime_resume_and_get(ane->dev);
	if (err < 0)
		return err;

	pm_runtime_mark_last_busy(ane->dev);
	pm_runtime_put_autosuspend(ane->dev);

	return err;
}

static void ane_drm_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct ane_device *ane = drm->dev_private;

	if (pm_runtime_resume_and_get(ane->dev) < 0)
		return;

	pm_runtime_mark_last_busy(ane->dev);
	pm_runtime_put_autosuspend(ane->dev);
}

static long ane_drm_unlocked_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	struct drm_file *filp = file->private_data;
	struct drm_device *drm = filp->minor->dev;
	struct ane_device *ane = drm->dev_private;
	long err;

	err = pm_runtime_resume_and_get(ane->dev);
	if (err < 0)
		return err;

	err = drm_ioctl(file, cmd, arg);

	pm_runtime_mark_last_busy(ane->dev);
	pm_runtime_put_autosuspend(ane->dev);

	return err;
}

static int ane_drm_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct drm_gem_object *gem;
	struct ane_bo *bo;
	int err;

	err = drm_gem_mmap(file, vma);
	if (err < 0)
		return err;

	vma->vm_pgoff = 0;
	gem = vma->vm_private_data;
	bo = to_bo(gem);

	vm_flags_mod(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP, VM_PFNMAP);

	vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);
	if (READ_ONCE(map_wc))
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	vma->vm_page_prot = pgprot_decrypted(vma->vm_page_prot);

	if (vma_pages(vma) == 0)
		return -ENXIO;
	return vm_map_pages(vma, bo->pages, bo->npages);
}

static const struct file_operations ane_drm_fops = {
	.owner = THIS_MODULE,
	.open = accel_open,
	.release = drm_release,
	.unlocked_ioctl = ane_drm_unlocked_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = ane_drm_mmap,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};

static const struct drm_driver ane_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_COMPUTE_ACCEL,
	.open = ane_drm_open,
	.postclose = ane_drm_postclose,
	.ioctls = ane_drm_ioctls,
	.num_ioctls = ARRAY_SIZE(ane_drm_ioctls),
	.fops = &ane_drm_fops,
	.name = "ane",
	.desc = "Apple Neural Engine driver",
};

static int ane_iommu_domain_init(struct ane_device *ane)
{
	dma_addr_t min_iova, max_iova;
	struct iommu_domain *domain = iommu_get_domain_for_dev(ane->dev);

	if (!domain)
		return -EPROBE_DEFER;
	if (!iommu_is_dma_domain(domain) || !domain->pgsize_bitmap)
		return -EINVAL;

	ane->domain = domain;
	ane->shift = __ffs(ane->domain->pgsize_bitmap);

	min_iova = ane->hw->dart.vm_base;
	max_iova = min_iova + ane->hw->dart.vm_size - (1UL << ane->shift);
	if (ane->shift != PAGE_SHIFT ||
	    min_iova < domain->geometry.aperture_start ||
	    max_iova - 1 > domain->geometry.aperture_end)
		return -EINVAL;
	ane->iova_span = max_iova - min_iova;

	drm_mm_init(&ane->mm, min_iova, ane->iova_span);

	return 0;
}

static void ane_iommu_domain_free(struct ane_device *ane)
{
	drm_mm_takedown(&ane->mm);
}

static void ane_detach_genpd(struct ane_device *ane)
{
	if (ane->pd_count <= 1)
		return;

	for (int i = ane->pd_count - 1; i >= 0; i--) {
		if (ane->pd_link[i])
			device_link_del(ane->pd_link[i]);
		if (!IS_ERR_OR_NULL(ane->pd_dev[i]))
			dev_pm_domain_detach(ane->pd_dev[i], true);
	}
}

static int ane_attach_genpd(struct ane_device *ane)
{
	struct device *dev = ane->dev;

	ane->pd_count = of_count_phandle_with_args(
		dev->of_node, "power-domains", "#power-domain-cells");
	if (ane->pd_count <= 1)
		return 0;

	ane->pd_dev = devm_kcalloc(dev, ane->pd_count, sizeof(*ane->pd_dev),
				   GFP_KERNEL);
	if (!ane->pd_dev)
		return -ENOMEM;

	ane->pd_link = devm_kcalloc(dev, ane->pd_count, sizeof(*ane->pd_link),
				    GFP_KERNEL);
	if (!ane->pd_link)
		return -ENOMEM;

	for (int i = 0; i < ane->pd_count; i++) {
		ane->pd_dev[i] = dev_pm_domain_attach_by_id(dev, i);
		if (IS_ERR(ane->pd_dev[i])) {
			ane_detach_genpd(ane);
			return PTR_ERR(ane->pd_dev[i]);
		}

		ane->pd_link[i] =
			device_link_add(dev, ane->pd_dev[i],
					DL_FLAG_STATELESS | DL_FLAG_PM_RUNTIME |
						DL_FLAG_RPM_ACTIVE);
		if (!ane->pd_link[i]) {
			ane_detach_genpd(ane);
			return -EINVAL;
		}
	}

	return 0;
}

/* Translation and invalidation belong to apple-dart. Only access the
 * fault registers through these aliases, never claim the provider MMIO.
 */
static int ane_fault_banks_init(struct ane_device *ane)
{
	struct device_node *np = ane->dev->of_node;
	void __iomem **banks[] = { &ane->dart0, &ane->dart1, &ane->dart2 };

	if (!of_device_is_compatible(np, "apple,t8103-ane") ||
	    of_count_phandle_with_args(np, "iommus", "#iommu-cells") != 3)
		return -EINVAL;

	for (int i = 0; i < 3; i++) {
		struct of_phandle_args args;
		struct resource res;
		int irq, ret;

		ret = of_parse_phandle_with_args(np, "iommus", "#iommu-cells",
						 i, &args);
		if (ret)
			return ret;
		if (!of_device_is_compatible(args.np, "apple,t8103-dart") ||
		    !of_device_is_available(args.np) ||
		    args.args_count != 1 || args.args[0] ||
		    of_address_to_resource(args.np, 0, &res) ||
		    res.start != 0x26b800000ULL + i * 0x10000 ||
		    resource_size(&res) != 0x4000) {
			of_node_put(args.np);
			return -EINVAL;
		}
		irq = of_irq_get(args.np, 0);
		of_node_put(args.np);
		if (irq < 0)
			return irq;
		if (!irq || (i && irq != ane->dart_irq))
			return -EINVAL;
		ane->dart_irq = irq;
		*banks[i] = devm_ioremap(ane->dev, res.start, resource_size(&res));
		if (!*banks[i])
			return -ENOMEM;
	}
	return 0;
}

static int ane_platform_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ane_device *ane;
	struct drm_device *drm;
	struct resource *res, *engine_res;
	int err;

	ane = devm_drm_dev_alloc(dev, &ane_drm_driver, struct ane_device, drm);
	if (IS_ERR(ane))
		return PTR_ERR(ane);

	platform_set_drvdata(pdev, ane);
	ane->dev = dev;
	ane->hw = of_device_get_match_data(dev);

	drm = &ane->drm;
	drm->dev_private = ane;

	INIT_LIST_HEAD(&ane->bo_list);
	INIT_LIST_HEAD(&ane->mapped_list);
	INIT_LIST_HEAD(&ane->preserved_list);
	atomic_set(&ane->wedged, 0);
	ane->removed = false;

	err = ane_attach_genpd(ane);
	if (err < 0) {
		dev_err(dev, "failed to attatch power domains\n");
		return err;
	}

	ane->irq = platform_get_irq_byname(pdev, "ane");
	if (ane->irq < 0) {
		err = -ENODEV;
		goto detach_genpd;
	}

	ane->engine = devm_platform_ioremap_resource_byname(pdev, "engine");
	if (IS_ERR(ane->engine)) {
		err = PTR_ERR(ane->engine);
		goto detach_genpd;
	}

	/* Optional counter window. Absent on current kernels, so the gated
	 * collector stays inert; never fall back to ane->engine. The resource
	 * must cover the whole counter page: descriptor offsets are translated
	 * into it, so a short mapping would turn a valid offset into an
	 * out-of-bounds read. */
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "perf");
	if (res) {
		engine_res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
							 "engine");
		if (resource_size(res) < ANE_PERF_WINDOW_SIZE) {
			dev_err(dev, "perf resource too small: %pR\n", res);
			err = -EINVAL;
			goto detach_genpd;
		}
		/* The window must start at the counter block: descriptor
		 * offsets are translated from the ANE aperture into it, so a
		 * shifted or misaligned start would read the wrong registers
		 * (and a read can hang an unclocked block). */
		if (!IS_ALIGNED(res->start, ANE_PERF_WINDOW_SIZE)) {
			dev_err(dev, "perf resource not page-aligned: %pR\n", res);
			err = -EINVAL;
			goto detach_genpd;
		}
		if (engine_res && resource_overlaps(res, engine_res)) {
			dev_err(dev, "perf resource overlaps engine: %pR\n", res);
			err = -EINVAL;
			goto detach_genpd;
		}
		/* The H13 counter-block offset is decoded from T8103 only, so
		 * require the exact derived address there: alignment alone
		 * would accept a window shifted by one page. Other chips keep
		 * the alignment, size and overlap checks. */
		if (engine_res &&
		    of_device_is_compatible(dev->of_node, "apple,t8103-ane") &&
		    res->start != engine_res->start - ANE_PERF_ENGINE_APERTURE_OFFSET +
					   ANE_PERF_WINDOW_BASE) {
			dev_err(dev, "perf resource not at the counter block: %pR\n",
				res);
			err = -EINVAL;
			goto detach_genpd;
		}
		ane->perf_base = devm_ioremap_resource(dev, res);
		if (IS_ERR(ane->perf_base)) {
			err = PTR_ERR(ane->perf_base);
			goto detach_genpd;
		}
		dev_info(dev, "perf counter window: %pR\n", res);
	}


	err = ane_fault_banks_init(ane);
	if (err) {
		dev_err_probe(dev, err, "need three T8103 DART providers on stream 0\n");
		goto detach_genpd;
	}
	mutex_init(&ane->iommu_lock);
	mutex_init(&ane->engine_lock);

	err = ane_iommu_domain_init(ane);
	if (err < 0)
		goto detach_genpd;
	err = ane_boost_init(ane);
	if (err)
		dev_warn(dev, "CPU frequency boost unavailable: %d\n", err);
	ane_tm_enable(ane);

	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);

	pm_runtime_get_noresume(dev);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);

	ane_timeline_init(ane);
	err = drm_dev_register(drm, 0);
	if (err < 0)
		goto disable_pm;

	dev_info(dev, "loaded ane (three DARTs, retain_client=%d)\n", retain_client);

	return 0;

disable_pm:
	ane_timeline_remove(ane);
	pm_runtime_disable(dev);
	ane_boost_exit(ane);
	pm_runtime_dont_use_autosuspend(dev);
	ane_iommu_domain_free(ane);
detach_genpd:
	ane_detach_genpd(ane);
	return err;
}

static void ane_platform_remove(struct platform_device *pdev)
{
	struct ane_device *ane = platform_get_drvdata(pdev);
	int resumed = pm_runtime_resume_and_get(ane->dev);

	mutex_lock(&ane->engine_lock);
	ane->removed = true;
	mutex_unlock(&ane->engine_lock);

	ane_timeline_remove(ane);
	drm_dev_unregister(&ane->drm);
	if (resumed >= 0) {
		ane_tm_disable(ane);
		pm_runtime_put_noidle(ane->dev);
	}
	mutex_lock(&ane->engine_lock);
	ane_reclaim_preserved(ane);
	mutex_unlock(&ane->engine_lock);

	pm_runtime_disable(ane->dev);
	ane_boost_exit(ane);
	pm_runtime_dont_use_autosuspend(ane->dev);
	ane_iommu_domain_free(ane);
	ane_detach_genpd(ane);
}

static int __maybe_unused ane_runtime_suspend(struct device *dev)
{
	ane_boost_suspend(dev_get_drvdata(dev));
	return 0;
}

static int __maybe_unused ane_runtime_resume(struct device *dev)
{
	struct ane_device *ane = dev_get_drvdata(dev);

	ane_tm_enable(ane);
	return 0;
}

// clang-format off
static const struct dev_pm_ops ane_pm_ops = {
	SET_RUNTIME_PM_OPS(ane_runtime_suspend, ane_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend, pm_runtime_force_resume)
};
// clang-format on

static const struct ane_hw ane_hw_t8020 = {
	.dart = {
		.vm_base = 0x4000,
		.vm_size = 0xe0000000,
	},
};

static const struct of_device_id ane_of_match[] = {
	{ .compatible = "apple,t8103-ane", .data = &ane_hw_t8020 },
	{}
};

MODULE_DEVICE_TABLE(of, ane_of_match);

static struct platform_driver ane_platform_driver = {
    .probe  = ane_platform_probe,
    .remove = ane_platform_remove,
    .driver =
	{
	    .name	    = "ane",
	    .pm             = pm_ptr(&ane_pm_ops),
	    .of_match_table = ane_of_match,
	},
};

module_platform_driver(ane_platform_driver);

MODULE_AUTHOR("Eileen Yoon <eyn@gmx.com>");
MODULE_DESCRIPTION("Apple Neural Engine driver");
MODULE_SOFTDEP("pre: ane_dt");
MODULE_LICENSE("Dual MIT/GPL");
