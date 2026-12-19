/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Host-only backend: no MMIO, kernel calls or hardware submission. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../ane_guard.c"

struct fake {
	struct ane_sample sample;
	struct ane_event queue[4];
	unsigned int head, tail, maps, unmaps, starts, releases, reset;
	bool completed, dirty, bad_unmap, bad_sync, bad_domain, bad_read;
	bool fault_after_unmap, sync_after_unmap;
	unsigned int fail_reset, fail_map;
	u64 stack[7];
};

static u8 memory[7 * PAGE_BYTES];
static struct ane_region regions[AG_SLOTS];
static struct fake f;
static struct ane_guard g;

static int exclusive(void *ctx)
{
	struct fake *d = ctx;
	return d->dirty || d->maps != d->unmaps;
}

static int map_page(void *ctx, u64 addr, u64 phys, enum ane_access mode)
{
	struct fake *d = ctx;
	unsigned int i = d->maps;

	assert(i < 7 && addr == (i + 1) * PAGE_BYTES);
	assert(phys == (100 + i) * PAGE_BYTES);
	assert(mode == (i == 5 ? AG_WRITE : AG_READ));
	if (d->fail_map == i + 1)
		return -EIO;
	d->stack[d->maps++] = addr;
	return 0;
}

static int unmap_page(void *ctx, u64 addr)
{
	struct fake *d = ctx;

	assert(d->unmaps < d->maps);
	assert(d->stack[d->maps - d->unmaps - 1] == addr);
	if (d->bad_unmap)
		return -EIO;
	d->unmaps++;
	return 0;
}

static int sync_pages(void *ctx)
{
	struct fake *d = ctx;

	return d->bad_sync || (d->sync_after_unmap && d->unmaps);
}
static int domain(void *ctx) { return ((struct fake *)ctx)->bad_domain; }
static int sample(void *ctx, struct ane_sample *s)
{
	struct fake *d = ctx;

	*s = d->sample;
	if (d->fault_after_unmap && d->unmaps)
		s->fault = true;
	return 0;
}

static int next(void *ctx, struct ane_event *e)
{
	struct fake *d = ctx;

	if (d->bad_read)
		return -EIO;
	if (d->head == d->tail)
		return 0;
	*e = d->queue[d->head++];
	return 1;
}

static int start(void *ctx, const struct ane_region *r)
{
	struct fake *d = ctx;

	assert(!d->starts && d->maps == 7 && r[AG_INPUT].iova == 5 * PAGE_BYTES);
	d->starts++;
	d->sample.ticks += 10;
	return 0;
}

static int step(void *ctx, unsigned int n)
{
	struct fake *d = ctx;

	assert(++d->reset == n && !d->unmaps && !d->releases);
	return d->fail_reset == n;
}
static int down(void *ctx) { return step(ctx, 1); }
static int off(void *ctx) { return step(ctx, 2); }
static int up(void *ctx) { return step(ctx, 3); }
static int on(void *ctx) { return step(ctx, 4); }
static void release(void *ctx, bool completed)
{
	struct fake *d = ctx;

	assert(d->maps == d->unmaps && !d->releases);
	d->completed = completed;
	d->releases++;
}

static const struct ane_guard_ops ops = {
	.exclusive = exclusive, .map = map_page, .unmap = unmap_page,
	.sync = sync_pages, .sample = sample, .next = next, .start = start,
	.power_down = down, .verify_off = off, .power_up = up, .verify_on = on,
	.verify_domain = domain, .release = release,
};

static void setup(void)
{
	unsigned int page = 0;

	g = (struct ane_guard){0};
	f = (struct fake){ .sample = { .idle = true, .nid = 0x40, .qid = 4, .ticks = 100 } };
	memset(memory, 0, sizeof(memory));
	for (unsigned int i = 0; i < AG_SLOTS; i++) {
		unsigned int count = i == AG_CMD ? 3 : 1;

		regions[i] = (struct ane_region){
			.iova = (page + 1) * PAGE_BYTES, .size = count * PAGE_BYTES,
			.bytes = memory + page * PAGE_BYTES,
		};
		for (unsigned int j = 0; j < count; j++)
			regions[i].physical[j] = (100 + page++) * PAGE_BYTES;
	}
	memset(memory + 4 * PAGE_BYTES, 0x55, PAGE_BYTES);
	memset(memory + 5 * PAGE_BYTES, 0xaa, PAGE_BYTES);
	assert(!guard_regions(regions));
}

/* Exercise lifecycle independently of proprietary compiler bytes. */
static int mock_begin(void)
{
	g.phase = AG_HELD;
	g.ops = &ops;
	g.ctx = &f;
	memcpy(g.regions, regions, sizeof(regions));
	return guard_start(&g);
}

static void event(u32 line, u32 info, u64 tick)
{
	assert(f.tail < 4);
	f.queue[f.tail++] = (struct ane_event){ .line = line, .info = info, .ticks = tick };
}

static void pair(void)
{
	event(1, TERMINAL_INFO, 102);
	event(0, TERMINAL_INFO, 101);
}

static void held(void)
{
	assert(g.phase == AG_QUARANTINED && !f.releases && !f.unmaps);
	assert(ane_guard_poll(&g, false) == -EBUSY);
	assert(ane_guard_begin(&g, &ops, &f, regions) == -EBUSY);
}

static void bounds(void)
{
	for (unsigned int i = 0; i < AG_SLOTS; i++) {
		setup();
		regions[i].size--;
		assert(guard_regions(regions));
		setup();
		regions[i].iova = ~(u64)0 - PAGE_BYTES + 1;
		assert(guard_regions(regions));
		setup();
		regions[i].iova++;
		assert(guard_regions(regions));
		setup();
		regions[i].physical[0] = regions[AG_CMD].physical[2];
		assert(guard_regions(regions));
	}
	setup();
	regions[AG_OUTPUT].iova = regions[AG_CMD].iova + PAGE_BYTES;
	assert(guard_regions(regions));
	setup();
	assert(ane_guard_begin(&g, &ops, &f, regions) == -EINVAL);
	assert(!f.maps && !f.starts);
	setup();
	f.dirty = true;
	assert(ane_guard_begin(&g, &ops, &f, regions) == -EBUSY && !f.maps && !f.starts);
	assert(g.phase == AG_READY && ane_guard_retire(&g) == -EBUSY && !f.reset);
	for (int i = 1; i <= 7; i++) {
		setup();
		f.fail_map = i;
		assert(mock_begin() == -EIO && !f.starts);
		held();
		assert(ane_guard_retire(&g) == -EBUSY && !f.reset);
	}
	puts("DMA bounds, aliases, permissions, mapping uncertainty: PASS");
}

static void completions(void)
{
	setup();
	event(0, TERMINAL_INFO, 99);
	assert(mock_begin() == -EIO && !f.starts && !f.maps);
	held();
	for (int i = 0; i < 12; i++) {
		setup();
		assert(!mock_begin());
		switch (i) {
		case 0: event(0, TERMINAL_INFO, 100); break;
		case 1: event(0, TERMINAL_INFO, 99); break;
		case 2: event(0, TERMINAL_INFO ^ 0x10000, 105); break;
		case 3: event(1, TERMINAL_INFO + 1, 105); break;
		case 4: event(2, TERMINAL_INFO, 105); break;
		case 5: pair(); event(1, TERMINAL_INFO, 106); break;
		case 6: pair(); f.sample.fault = true; break;
		case 7: pair(); f.sample.nid++; break;
		case 8: pair(); f.sample.qid++; break;
		case 9: pair(); f.bad_read = true; break;
		case 10: event(1, TERMINAL_INFO, 111); break;
		case 11: pair(); memset(memory + 5 * PAGE_BYTES, 0, PAGE_BYTES); break;
		}
		assert(ane_guard_poll(&g, false) == -EIO);
		held();
	}
	setup();
	assert(!mock_begin());
	assert(!ane_guard_poll(&g, false)); /* idle alone */
	event(1, TERMINAL_INFO, 104);
	assert(!ane_guard_poll(&g, false)); /* one line */
	event(0, TERMINAL_INFO, 105);
	f.sample.pending = true;
	assert(!ane_guard_poll(&g, false));
	f.sample.pending = false;
	f.sample.idle = false;
	assert(!ane_guard_poll(&g, false));
	f.sample.idle = true;
	assert(ane_guard_poll(&g, false) == 1);
	assert(f.completed && f.releases == 1 && f.unmaps == 7 && g.phase == AG_READY);
	puts("Stale, duplicate, wrong-job and fault events; two-line completion: PASS");
}

static void recovery(void)
{
	for (int i = 0; i <= 8; i++) {
		setup();
		assert(!mock_begin());
		assert(ane_guard_poll(&g, true) == -ETIMEDOUT);
		held();
		f.fail_reset = i;
		if (i == 5) f.bad_domain = true;
		if (i == 6) f.sample.pending = true;
		if (i == 7) f.bad_unmap = true;
		if (i == 8) pair();
		if (i) {
			assert(ane_guard_retire(&g) == -EIO);
			held();
			if (i == 7)
				assert(ane_guard_retire(&g) == -EBUSY);
		} else {
			assert(!ane_guard_retire(&g));
			assert(f.reset == 4 && f.unmaps == 7 && f.releases == 1 && !f.completed);
			assert(g.phase == AG_RETIRED && ane_guard_retire(&g) == -EBUSY);
			assert(ane_guard_begin(&g, &ops, &f, regions) == -EBUSY);
		}
	}
	setup();
	assert(!mock_begin());
	pair();
	assert(ane_guard_poll(&g, true) == -ETIMEDOUT);
	held();
	struct ane_guard_ops missing = ops;
	missing.verify_off = NULL;
	g.ops = &missing;
	assert(ane_guard_retire(&g) == -EOPNOTSUPP && !f.reset);
	held();
	puts("Deadline, retained mappings, failed recovery and one-way retirement: PASS");
}

static void teardown(void)
{
	for (int i = 0; i < 2; i++) {
		setup();
		assert(!mock_begin());
		pair();
		f.fault_after_unmap = i == 0;
		f.sync_after_unmap = i == 1;
		assert(ane_guard_poll(&g, false) == -EIO);
		assert(f.unmaps == 7 && !f.releases && g.uncertain);
		assert(g.phase == AG_QUARANTINED && ane_guard_retire(&g) == -EBUSY);
	}
	setup();
	assert(!mock_begin());
	assert(!ane_guard_poll(&g, false));
	f.sample.ticks--;
	assert(ane_guard_poll(&g, false) == -EIO);
	held();
	puts("Late fault, failed translation sync and clock regression: PASS");
}

static void apple_fixture(const char *path)
{
	setup();
	FILE *fp = fopen(path, "rb");
	assert(fp && !fseek(fp, 16384, SEEK_SET));
	assert(fread(memory, 1, 32768, fp) == 32768 && fgetc(fp) == EOF);
	fclose(fp);
	memcpy(memory + 6 * PAGE_BYTES, memory, 504);
	memory[6 * PAGE_BYTES + 2] = 0x40;
	assert(!guard_payload(regions));
	unsigned int changes[] = { 32, 503, 504, 512, 3 * PAGE_BYTES, 4 * PAGE_BYTES + 128,
				   5 * PAGE_BYTES + 2, 6 * PAGE_BYTES + 2, 6 * PAGE_BYTES + 503 };
	for (unsigned int i = 0; i < sizeof(changes)/sizeof(changes[0]); i++) {
		memory[changes[i]] ^= 1;
		assert(ane_guard_begin(&g, &ops, &f, regions) == -EINVAL);
		assert(!f.starts && !f.maps);
		memory[changes[i]] ^= 1;
	}
	assert(!ane_guard_begin(&g, &ops, &f, regions));
	pair();
	assert(ane_guard_poll(&g, false) == 1);
	puts("Apple 504-byte task, NID-only bootstrap and tamper controls (mock backend): PASS");
}

int main(void)
{
	bounds();
	completions();
	recovery();
	teardown();
	const char *fixture = getenv("ANE_T2_HWX");
	if (fixture)
		apple_fixture(fixture);
	else
		puts("Optional Apple fixture: SKIP (set ANE_T2_HWX)");
}
