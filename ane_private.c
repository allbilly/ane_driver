// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Detached T8103 DMA backend. No domain attachment, MMIO or submission. */
#include "ane_private.h"
#ifdef __KERNEL__
#include <linux/device.h>
#include <linux/iommu.h>
#include <linux/mm.h>
#include <linux/string.h>
#endif

#define AG_PAGE ANE_GUARD_PAGE

/* These are IOVAs in a NEW domain, not pointers or live device addresses.
 * Leave an unmapped guard page between regions and after the last region.
 */
static const unsigned int offsets[AG_SLOTS] = { 1, 5, 7, 9, 11 };

static bool detached(struct ane_private *j)
{
	return j->domain && j->domain != iommu_get_domain_for_dev(j->dev);
}

static int uncertain(struct ane_private *j)
{
	j->uncertain = true;
	return -EIO;
}

static void destroy(struct ane_private *j)
{
	if (j->domain)
		iommu_domain_free(j->domain);
	j->domain = NULL;
	for (unsigned int i = 0; i < AG_SLOTS; i++) {
		struct ane_region *r = &j->regions[i];

		if (r->bytes) {
			memzero_explicit((void *)r->bytes, r->size);
			free_pages_exact((void *)r->bytes, r->size);
		}
		*r = (struct ane_region){0};
	}
	put_device(j->dev);
	j->dev = NULL;
	j->sealed = false;
}

static int exclusive(void *ctx)
{
	struct ane_private *j = ctx;

	if (!j->sealed || j->uncertain || j->mapped || !detached(j))
		return -EBUSY;
	/* Ownership comes from fresh allocation and no exported domain handle.
	 * Check all reserved pages, including the gaps, before and after use. */
	for (unsigned int i = 0; i <= 12; i++)
		if (iommu_iova_to_phys(j->domain, i * AG_PAGE))
			return uncertain(j);
	return 0;
}

static bool translated(struct ane_private *j, u64 va, u64 pa)
{
	return iommu_iova_to_phys(j->domain, va) == pa &&
		iommu_iova_to_phys(j->domain, va + AG_PAGE - 1) ==
		(pa ? pa + AG_PAGE - 1 : 0);
}

/* Translate an ordinal only from the private allocation inventory. */
static const struct ane_region *region_at(struct ane_private *j, unsigned int n,
					 unsigned int *index)
{
	if (n >= 7)
		return NULL;
	*index = n < 3 ? n : 0;
	return &j->regions[n < 3 ? AG_CMD : n - 2];
}

static int map_private(void *ctx, u64 va, u64 pa, enum ane_access access)
{
	struct ane_private *j = ctx;
	unsigned int index;
	const struct ane_region *r = region_at(j, j->mapped, &index);
	int prot;

	if (!r || !j->sealed || j->uncertain || !detached(j) ||
	    va != r->iova + index * AG_PAGE || pa != r->physical[index] ||
	    access != (r == &j->regions[AG_OUTPUT] ? AG_WRITE : AG_READ) ||
	    !translated(j, va, 0))
		return uncertain(j);
	prot = access == AG_WRITE ? IOMMU_WRITE : IOMMU_READ;
	if (iommu_map(j->domain, va, pa, AG_PAGE, prot, GFP_KERNEL)) {
		/* Exactly one minimum-size page in a never-attached domain. */
		if (detached(j) && translated(j, va, 0))
			return -ECANCELED;
		return uncertain(j);
	}
	if (!translated(j, va, pa))
		return uncertain(j);
	j->mapped++;
	return 0;
}

static int unmap_private(void *ctx, u64 va)
{
	struct ane_private *j = ctx;
	unsigned int index;
	const struct ane_region *r = region_at(j, j->mapped - 1, &index);

	if (!r || j->uncertain || !detached(j) ||
	    va != r->iova + index * AG_PAGE || !translated(j, va, r->physical[index]) ||
	    iommu_unmap(j->domain, va, AG_PAGE) != AG_PAGE || !translated(j, va, 0))
		return uncertain(j);
	j->mapped--;
	return 0;
}

static int sync_private(void *ctx)
{
	struct ane_private *j = ctx;

	if (j->uncertain || !detached(j))
		return uncertain(j);
	iommu_flush_iotlb_all(j->domain);
	return 0;
}

static int verify_private(void *ctx)
{
	struct ane_private *j = ctx;

	if (j->mapped != 7 || j->uncertain || !detached(j))
		return uncertain(j);
	for (unsigned int n = 0; n < 7; n++) {
		unsigned int index;
		const struct ane_region *r = region_at(j, n, &index);

		if (!translated(j, r->iova + index * AG_PAGE, r->physical[index]))
			return uncertain(j);
	}
	for (unsigned int i = 0; i < AG_SLOTS; i++) {
		const struct ane_region *r = &j->regions[i];

		if (!translated(j, r->iova - AG_PAGE, 0) ||
		    !translated(j, r->iova + r->size, 0))
			return uncertain(j);
	}
#ifdef __KERNEL__
	/* Generic Linux translation queries cannot attest DART permissions,
	 * stream routing, or device-side synchronization. Never report ready. */
	return -EOPNOTSUPP;
#else
	return mock_verify_permissions(j->domain);
#endif
}

static void release_private(void *ctx, bool completed)
{
	struct ane_private *j = ctx;

	/* Guard has checked quiescence, reverse unmap, sync and exclusive(). */
	if (completed)
		memcpy(j->output, j->regions[AG_OUTPUT].bytes, sizeof(j->output));
	j->completed = completed;
	destroy(j);
}

static const struct ane_guard_ops private_ops = {
	.exclusive = exclusive, .map = map_private, .unmap = unmap_private,
	.sync = sync_private, .verify_domain = verify_private,
	.release = release_private,
};

int ane_private_discard(struct ane_private *j)
{
	if (!j || j->guard.phase != AG_READY || exclusive(j))
		return -EBUSY;
	destroy(j);
	j->guard.phase = AG_RETIRED;
	return 0;
}

static int allocate_private(struct ane_private *j, struct device *dev)
{
	int err = -ENOMEM;

	j->dev = get_device(dev);
	if (!j->dev)
		return -ENODEV;
	j->domain = iommu_paging_domain_alloc(dev);
	if (IS_ERR_OR_NULL(j->domain)) {
		err = j->domain ? PTR_ERR(j->domain) : -ENOMEM;
		j->domain = NULL;
		goto fail;
	}
	if (!detached(j)) {
		/* Never free the device's existing domain. */
		j->domain = NULL;
		err = -EBUSY;
		goto fail;
	}
	if ((j->domain->pgsize_bitmap & (2 * AG_PAGE - 1)) != AG_PAGE) {
		err = -EOPNOTSUPP;
		goto fail;
	}
	for (unsigned int i = 0; i < AG_SLOTS; i++) {
		struct ane_region *r = &j->regions[i];
		unsigned int pages = i == AG_CMD ? 3 : 1;
		void *buf;

		r->size = pages * AG_PAGE;
		buf = alloc_pages_exact(r->size, GFP_KERNEL | __GFP_ZERO);
		if (!buf)
			goto fail;
		r->bytes = buf;
		r->iova = offsets[i] * AG_PAGE;
		for (unsigned int p = 0; p < pages; p++)
			r->physical[p] = virt_to_phys((u8 *)buf + p * AG_PAGE);
	}
	return 0;
fail:
	destroy(j);
	return err;
}

int ane_private_stage(struct ane_private *j, struct device *dev,
		      const u8 *text, u64 text_size, const u8 *input,
		      u64 input_size, u8 fill)
{
	u8 *cmd, *boot, *src;
	int err;

	if (!j || !dev || !text || !input || PAGE_SIZE != AG_PAGE ||
	    text_size != 2 * AG_PAGE || input_size != 128 ||
	    (fill != 0x55 && fill != 0xaa))
		return -EINVAL;
	if (j->guard.phase != AG_READY || j->dev || j->domain || j->uncertain)
		return -EBUSY;
	err = allocate_private(j, dev);
	if (err)
		return err;
	cmd = (u8 *)j->regions[AG_CMD].bytes;
	boot = (u8 *)j->regions[AG_BOOT].bytes;
	src = (u8 *)j->regions[AG_INPUT].bytes;
	memcpy(cmd, text, text_size);
	memcpy(boot, cmd, 504);
	boot[2] = 0x40;
	memset(src, 0x55, AG_PAGE);
	memcpy(src, input, input_size);
	memset((void *)j->regions[AG_OUTPUT].bytes, fill, AG_PAGE);
	/* Constants are all zero on this pinned task. Validate the copies. */
	err = ane_guard_validate(j->regions);
	if (err) {
		destroy(j);
		return err;
	}
	j->ops = private_ops;
	j->sealed = true;
	return 0;
}
