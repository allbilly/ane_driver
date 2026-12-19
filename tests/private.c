/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Use the production staging and mapping code with a host page table. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../ane_guard.c"

#define PAGE_SIZE ANE_GUARD_PAGE
#define GFP_KERNEL 0
#define __GFP_ZERO 1
#define IOMMU_READ 1
#define IOMMU_WRITE 2
#define IS_ERR_OR_NULL(ptr) (!(ptr))
#define PTR_ERR(ptr) (-ENOMEM)
#define memzero_explicit(p, n) memset(p, 0, n)
#define virt_to_phys(p) ((uintptr_t)(p))

struct iommu_domain {
	u64 pgsize_bitmap, page[13];
	int mode[13];
	unsigned int mapped, attempts, removed, flushes;
};
struct device {
	struct iommu_domain live;
	unsigned int refs, domains, allocations, starts, event;
	int fail_alloc, fail_map, fail_unmap;
	bool partial, shared, wrong_page;
};

static struct device dev;
static u8 text[32768], input[128];
static bool fixture;

static struct device *get_device(struct device *d) { d->refs++; return d; }
static void put_device(struct device *d) { assert(d->refs); d->refs--; }
static struct iommu_domain *iommu_get_domain_for_dev(struct device *d) { return &d->live; }
static struct iommu_domain *iommu_paging_domain_alloc(struct device *d)
{
	if (d->shared)
		return &d->live;
	struct iommu_domain *dom = calloc(1, sizeof(*dom));
	assert(dom);
	dom->pgsize_bitmap = d->wrong_page ? 4096 : PAGE_SIZE;
	d->domains++;
	return dom;
}
static void iommu_domain_free(struct iommu_domain *d)
{
	assert(d != &dev.live && !d->mapped && dev.domains);
	dev.domains--;
	free(d);
}
static void *alloc_pages_exact(size_t n, int flags)
{
	assert(flags & __GFP_ZERO);
	if ((int)dev.allocations + 1 == dev.fail_alloc)
		return NULL;
	void *p = aligned_alloc(PAGE_SIZE, n);
	assert(p);
	dev.allocations++;
	return memset(p, 0, n);
}
static void free_pages_exact(void *p, size_t n)
{
	assert(dev.allocations && filled(p, n, 0));
	dev.allocations--;
	free(p);
}
static u64 iommu_iova_to_phys(struct iommu_domain *d, u64 va)
{
	assert(va / PAGE_SIZE < 13);
	u64 base = d->page[va / PAGE_SIZE];
	return base ? base + va % PAGE_SIZE : 0;
}
static int iommu_map(struct iommu_domain *d, u64 va, u64 pa, u64 n, int mode, int flags)
{
	unsigned int idx = va / PAGE_SIZE;
	assert(d != &dev.live && !flags && n == PAGE_SIZE && idx < 13);
	assert(!(va % PAGE_SIZE) && !(pa % PAGE_SIZE) && !d->page[idx]);
	bool fail = (int)++d->attempts == dev.fail_map;
	if (!fail || dev.partial) {
		d->page[idx] = pa;
		d->mode[idx] = mode;
		d->mapped++;
	}
	return fail ? -ENOMEM : 0;
}
static size_t iommu_unmap(struct iommu_domain *d, u64 va, u64 n)
{
	static const unsigned int order[] = { 1, 2, 3, 5, 7, 9, 11 };
	unsigned int idx = va / PAGE_SIZE;
	assert(d != &dev.live && d->mapped && idx == order[d->mapped-1]);
	assert(d->page[idx] && n == PAGE_SIZE);
	if ((int)++d->removed == dev.fail_unmap)
		return 0;
	d->page[idx] = 0;
	d->mode[idx] = 0;
	d->mapped--;
	return n;
}
static void iommu_flush_iotlb_all(struct iommu_domain *d) { d->flushes++; }
static int mock_verify_permissions(struct iommu_domain *d)
{
	for (int i = 0; i < 13; i++)
		if (d->page[i] && d->mode[i] != (i == 9 ? IOMMU_WRITE : IOMMU_READ))
			return -EIO;
	return d->mapped == 7 && d->flushes ? 0 : -EIO;
}
#include "../ane_private.c"

static int sample(void *ctx, struct ane_sample *s)
{
	(void)ctx;
	*s = (struct ane_sample){ .idle = true, .nid = 0x40, .qid = 4,
				  .ticks = dev.starts ? 110 : 100 };
	return 0;
}
static int next(void *ctx, struct ane_event *e)
{
	(void)ctx;
	if (!dev.starts || dev.event == 2)
		return 0;
	*e = (struct ane_event){ .line = dev.event++, .info = TERMINAL_INFO, .ticks = 105 };
	return 1;
}
static int mock_start(void *ctx, const struct ane_region *r)
{
	struct ane_private *j = ctx;
	assert(!mock_verify_permissions(j->domain));
	assert(r[AG_OUTPUT].physical[0] == j->domain->page[9]);
	dev.starts++;
	((u8 *)(uintptr_t)j->domain->page[9])[0] = 0x31;
	return 0;
}
static void clean(void)
{
	assert(!dev.allocations && !dev.domains && !dev.refs && !dev.live.mapped);
	dev = (struct device){0};
}
static void stage(struct ane_private *j)
{
	if (fixture) {
		assert(!ane_private_stage(j, &dev, text, sizeof(text), input, sizeof(input), 0xaa));
	} else {
		/* Without the external fixture exercise only the detached memory layer. */
		assert(!allocate_private(j, &dev));
		j->sealed = true;
		j->ops = private_ops;
	}
	assert(!j->ops.start && !j->ops.sample && !j->ops.next);
	assert(ane_guard_begin(&j->guard, &j->ops, j, j->regions) == -EINVAL);
	j->ops.start = mock_start;
	j->ops.sample = sample;
	j->ops.next = next;
}
static int begin(struct ane_private *j)
{
	if (fixture)
		return ane_guard_begin(&j->guard, &j->ops, j, j->regions);
	j->guard = (struct ane_guard){ .phase = AG_HELD, .ops = &j->ops, .ctx = j };
	memcpy(j->guard.regions, j->regions, sizeof(j->regions));
	return guard_start(&j->guard);
}

/* Dispose the fake process model after testing permanent retention.
 * No equivalent escape hatch exists in the kernel backend. */
static void end_simulation(struct ane_private *j)
{
	assert(j->guard.phase == AG_QUARANTINED && !j->completed);
	assert(ane_private_discard(j) == -EBUSY);
	assert(dev.refs == 1 && dev.domains == 1 && dev.allocations == 5);
	j->domain->mapped = 0;
	destroy(j);
	clean();
}

static void allocation_tests(void)
{
	struct ane_private j = {0};
	for (int i = 1; i <= 5; i++) {
		dev.fail_alloc = i;
		assert(allocate_private(&j, &dev) == -ENOMEM);
		clean();
	}
	dev.shared = true;
	assert(allocate_private(&j, &dev) == -EBUSY);
	clean();
	dev.wrong_page = true;
	assert(allocate_private(&j, &dev) == -EOPNOTSUPP);
	clean();
	assert(ane_private_stage(&j, &dev, text, 504, input, 128, 85) == -EINVAL);
	assert(ane_private_stage(&j, &dev, text, 32768, input, 127, 85) == -EINVAL);
	text[32] ^= 1;
	assert(ane_private_stage(&j, &dev, text, 32768, input, 128, 85) == -EINVAL);
	text[32] ^= 1;
	clean();
	puts("Allocation failure, shared domain, wrong granule and invalid payload: PASS");
}

static void isolation_tests(void)
{
	struct ane_private a = {0}, b = {0};
	stage(&a);
	stage(&b);
	assert(a.domain != b.domain && dev.domains == 2 && dev.allocations == 10);
	if (fixture) {
		text[0] ^= 1;
		input[0] ^= 1;
		assert(a.regions[AG_CMD].bytes[0] != text[0]);
		assert(a.regions[AG_INPUT].bytes[0] != input[0]);
		text[0] ^= 1;
		input[0] ^= 1;
	}
	assert(!begin(&a));
	assert(!b.domain->mapped && !dev.live.mapped && a.domain->mapped == 7);
	for (int i = 0; i < AG_SLOTS; i++)
		assert(a.regions[i].physical[0] != b.regions[i].physical[0]);
	assert(ane_private_discard(&a) == -EBUSY);
	assert(!ane_private_discard(&b));
	assert(ane_guard_poll(&a.guard, false) == 1);
	assert(a.completed && a.output[0] == 0x31 && !a.domain && !a.dev);
	clean();
	puts("Distinct domains, guard gaps, read/write permissions and output copy: PASS");
}

static void rollback_tests(void)
{
	for (int i = 1; i <= 7; i++) {
		struct ane_private j = {0};
		stage(&j);
		dev.fail_map = i;
		assert(begin(&j) == -ECANCELED);
		assert(!dev.starts && !j.completed && j.guard.phase == AG_RETIRED);
		clean();
	}
	for (int i = 0; i < 2; i++) {
		struct ane_private j = {0};
		stage(&j);
		dev.fail_map = 4;
		dev.partial = i == 0;
		dev.fail_unmap = i == 1 ? 2 : 0;
		assert(begin(&j) == -EIO && !dev.starts);
		assert(j.guard.uncertain && j.domain->mapped == (i ? 2U : 4U));
		end_simulation(&j);
	}
	puts("All seven clean map rollbacks, partial map and short unmap retention: PASS");
}

static void retention_tests(void)
{
	for (int i = 0; i < 4; i++) {
		struct ane_private j = {0};
		stage(&j);
		assert(!begin(&j));
		if (i == 1) j.domain->mode[7] = IOMMU_WRITE;
		if (i == 2) j.domain->page[8] = j.domain->page[7];
		if (i == 3) j.domain->page[1] = j.domain->page[7];
		assert(ane_guard_poll(&j.guard, i == 0) == (i ? -EIO : -ETIMEDOUT));
		assert(j.domain->mapped == 7 && !j.domain->removed);
		assert(ane_guard_retire(&j.guard) == -EOPNOTSUPP);
		assert(ane_private_stage(&j, &dev, text, sizeof(text), input, 128, 85) == -EBUSY);
		end_simulation(&j);
	}
	puts("Timeout, permission change, guard-page mapping and translation corruption: PASS");
}

int main(void)
{
	const char *path = getenv("ANE_T2_HWX");
	if (path) {
		FILE *fp = fopen(path, "rb");
		assert(fp && !fseek(fp, PAGE_SIZE, SEEK_SET));
		assert(fread(text, 1, sizeof(text), fp) == sizeof(text) && fgetc(fp) == EOF);
		fclose(fp);
		fixture = true;
	}
	allocation_tests();
	isolation_tests();
	rollback_tests();
	retention_tests();
	puts(fixture ? "Pinned T2 staging and host guard integration: PASS" :
	     "Optional pinned T2 staging: SKIP (set ANE_T2_HWX)");
}
