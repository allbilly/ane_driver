// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* T2 guard core. No registered hardware backend or ioctl entry point.
 * Event hypothesis adapted from archive/ane-driver:silicon/guard/events.h.
 */
#include "ane_guard.h"
#ifdef __KERNEL__
#include <crypto/sha2.h>
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#include <openssl/sha.h>
#define sha256(p, n, out) SHA256(p, n, out)
#endif

#define PAGE_BYTES ANE_GUARD_PAGE
#define IOVA_END 0xe0000000ULL
#define TERMINAL_INFO 0x05400000U /* type 5, NID 0x40, task 0 */

static int guard_regions(const struct ane_region *r)
{
	u64 pages[7];
	unsigned int n = 0;

	for (unsigned int i = 0; i < AG_SLOTS; i++) {
		unsigned int count = i == AG_CMD ? 3 : 1;

		if (!r[i].bytes || r[i].size != count * PAGE_BYTES ||
		    r[i].iova < PAGE_BYTES || r[i].iova % PAGE_BYTES ||
		    r[i].iova > IOVA_END - r[i].size)
			return -EINVAL;
		for (unsigned int j = 0; j < i; j++)
			if (r[i].iova < r[j].iova + r[j].size &&
			    r[j].iova < r[i].iova + r[i].size)
				return -EINVAL;
		for (unsigned int j = 0; j < count; j++) {
			u64 addr = r[i].physical[j];

			if (!addr || addr % PAGE_BYTES || addr > ~(u64)0 - PAGE_BYTES)
				return -EINVAL;
			for (unsigned int k = 0; k < n; k++)
				if (addr == pages[k])
					return -EINVAL;
			pages[n++] = addr;
		}
	}
	return 0;
}

static bool filled(const u8 *p, u64 size, u8 value)
{
	for (u64 i = 0; i < size; i++)
		if (p[i] != value)
			return false;
	return true;
}

static int guard_payload(const struct ane_region *r)
{
	/* Run 50530535184: Apple width-64 sum only, x BAR4/y BAR5.
	 * This binds every register, packet, length and terminal selector.
	 */
	static const u8 task_hash[32] = {
		0x5f,0xac,0x96,0x60,0x45,0x7f,0xb3,0xfb,0x05,0x01,0xe2,0x00,0x49,0xcf,0x65,0x0e,
		0x01,0x8c,0xe3,0xb7,0xb8,0xbc,0x03,0xed,0x64,0xa3,0x3e,0x76,0x6d,0xfa,0xbb,0x6e
	};
	const u8 *cmd = r[AG_CMD].bytes, *boot = r[AG_BOOT].bytes;
	const u8 *out = r[AG_OUTPUT].bytes;
	u8 hash[32];

	sha256(cmd, 504, hash);
	if (memcmp(hash, task_hash, sizeof(hash)) ||
	    !filled(cmd + 504, r[AG_CMD].size - 504, 0) ||
	    !filled(r[AG_CONST].bytes, PAGE_BYTES, 0) ||
	    memcmp(boot, cmd, 2) || boot[2] != 0x40 ||
	    memcmp(boot + 3, cmd + 3, 501) ||
	    !filled(boot + 504, PAGE_BYTES - 504, 0) ||
	    !filled(r[AG_INPUT].bytes + 128, PAGE_BYTES - 128, 0x55) ||
	    (out[0] != 0x55 && out[0] != 0xaa) || !filled(out, PAGE_BYTES, out[0]))
		return -EINVAL;
	return 0;
}

static int quarantine(struct ane_guard *g, int error)
{
	g->phase = AG_QUARANTINED;
	return error;
}

static int release_pages(struct ane_guard *g, bool retire)
{
	struct ane_sample s;

	while (g->n) {
		if (g->ops->unmap(g->ctx, g->mapped[g->n - 1]))
			goto uncertain;
		g->n--;
	}
	if (g->ops->sync(g->ctx) || g->ops->exclusive(g->ctx) ||
	    g->ops->sample(g->ctx, &s) || s.fault || !s.idle || s.pending ||
	    (!retire && s.ticks < g->last_sample))
		goto uncertain;
	g->last_sample = s.ticks;
	g->ops->release(g->ctx, !retire);
	*g = (struct ane_guard){ .phase = retire ? AG_RETIRED : AG_READY,
				 .last_sample = g->last_sample };
	return 0;
uncertain:
	g->uncertain = true;
	return quarantine(g, -EIO);
}

static bool quiet(struct ane_guard *g, struct ane_sample *s)
{
	struct ane_event e;

	return !g->ops->next(g->ctx, &e) && !g->ops->sample(g->ctx, s) &&
		s->idle && !s->pending && !s->fault;
}

static int guard_start(struct ane_guard *g)
{
	struct ane_sample s;

	if (!quiet(g, &s) || s.ticks < g->last_sample)
		return quarantine(g, -EIO);
	g->last_sample = s.ticks;
	g->fill = g->regions[AG_OUTPUT].bytes[0];
	for (unsigned int i = 0; i < AG_SLOTS; i++) {
		const struct ane_region *r = &g->regions[i];
		enum ane_access access = i == AG_OUTPUT ? AG_WRITE : AG_READ;

		for (unsigned int j = 0; j < r->size / PAGE_BYTES; j++) {
			u64 addr = r->iova + j * PAGE_BYTES;

			int rc = g->ops->map(g->ctx, addr, r->physical[j], access);

			if (rc == -ECANCELED) {
				/* No launch. Roll back only proven mappings in reverse. */
				if (release_pages(g, true))
					return -EIO;
				return -ECANCELED;
			}
			if (rc) {
				g->uncertain = true;
				return quarantine(g, -EIO);
			}
			g->mapped[g->n++] = addr;
		}
	}
	if (g->ops->sync(g->ctx) || g->ops->verify_domain(g->ctx) ||
	    !quiet(g, &s) || !s.ticks || s.ticks < g->last_sample)
		return quarantine(g, -EIO);
	g->fence = s.ticks;
	g->last_sample = s.ticks;
	g->phase = AG_RUNNING;
	if (g->ops->start(g->ctx, g->regions))
		return quarantine(g, -EIO);
	return 0;
}

int ane_guard_validate(const struct ane_region *regions)
{
	if (!regions || guard_regions(regions))
		return -EINVAL;
	return guard_payload(regions);
}

int ane_guard_begin(struct ane_guard *g, const struct ane_guard_ops *ops,
		    void *ctx, const struct ane_region *regions)
{
	if (!g || !ops || !ctx || !regions || !ops->exclusive || !ops->map ||
	    !ops->unmap || !ops->sync || !ops->sample || !ops->next ||
	    !ops->start || !ops->verify_domain || !ops->release)
		return -EINVAL;
	if (g->phase != AG_READY || ops->exclusive(ctx))
		return -EBUSY;
	if (ane_guard_validate(regions))
		return -EINVAL;
	*g = (struct ane_guard){ .phase = AG_HELD, .ops = ops, .ctx = ctx,
				 .last_sample = g->last_sample };
	memcpy(g->regions, regions, sizeof(g->regions));
	return guard_start(g);
}

int ane_guard_poll(struct ane_guard *g, bool expired)
{
	struct ane_sample s;
	struct ane_event e;
	int rc;

	if (g->phase != AG_RUNNING)
		return -EBUSY;
	if (expired)
		return quarantine(g, -ETIMEDOUT);
	/* Exactly one terminal record on each line. Never drain indefinitely. */
	while ((rc = g->ops->next(g->ctx, &e)) == 1) {
		if (e.line > 1 || e.info != TERMINAL_INFO || e.ticks <= g->fence ||
		    (g->lines & (1U << e.line)))
			return quarantine(g, -EIO);
		g->lines |= 1U << e.line;
		if (e.ticks > g->latest)
			g->latest = e.ticks;
	}
	if (rc || g->ops->sample(g->ctx, &s) || s.fault || s.nid != 0x40 ||
	    s.qid != 4 || s.ticks < g->last_sample || s.ticks < g->latest)
		return quarantine(g, -EIO);
	g->last_sample = s.ticks;
	if (g->lines != 3 || !s.idle || s.pending)
		return 0;
	if (g->ops->sync(g->ctx) || g->ops->verify_domain(g->ctx) ||
	    !quiet(g, &s) || s.nid != 0x40 || s.qid != 4 || s.ticks < g->last_sample)
		return quarantine(g, -EIO);
	g->last_sample = s.ticks;
	/* Output is CPU-visible after sync. Only the destination row can change. */
	if (!filled(g->regions[AG_OUTPUT].bytes + 64, PAGE_BYTES - 64, g->fill))
		return quarantine(g, -EIO);
	rc = release_pages(g, false);
	return rc ? rc : 1;
}

int ane_guard_retire(struct ane_guard *g)
{
	const struct ane_guard_ops *ops = g->ops;
	struct ane_sample s;

	if (g->phase != AG_QUARANTINED || g->uncertain)
		return -EBUSY;
	if (!ops->power_down || !ops->verify_off || !ops->power_up || !ops->verify_on)
		return -EOPNOTSUPP;
	if (ops->power_down(g->ctx) || ops->verify_off(g->ctx) ||
	    ops->power_up(g->ctx) || ops->verify_on(g->ctx) ||
	    ops->verify_domain(g->ctx) || !quiet(g, &s)) {
		g->uncertain = true;
		return -EIO;
	}
	/* A witnessed reset permits retirement only, never automatic retry. */
	return release_pages(g, true);
}
