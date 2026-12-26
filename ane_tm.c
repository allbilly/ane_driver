// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2022 Eileen Yoon <eyn@gmx.com>
 * Latch-first DART fault polling, two-line completion matching and
 * fail-closed wedge protection ported from omacom/linux-aurora
 * aurora-7.3.0-6 drivers/accel/ane/ane_tm.c.
 */

#include <linux/iopoll.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/pm_runtime.h>
#include "ane_dart.h"
#include "ane_tm.h"

static bool profile_submit;
static bool reuse_bars;
module_param(reuse_bars, bool, 0644);
MODULE_PARM_DESC(reuse_bars, "Skip unchanged queue BAR writes between successful jobs");
static bool stats;
module_param(stats, bool, 0444);
MODULE_PARM_DESC(stats, "Publish host submit-to-completion time and jobs for Coreglass");
static bool profile_events;
module_param(profile_events, bool, 0600);
MODULE_PARM_DESC(profile_events, "Record raw TM events for profiled submissions in debugfs");
module_param(profile_submit, bool, 0644);
MODULE_PARM_DESC(profile_submit, "Expose submission stage wall times and drained IRQ event counts");

static unsigned int poll_sleep_us = 1;
static unsigned int poll_spin_us;

static int poll_interval_set(const char *value, const struct kernel_param *param)
{
	unsigned int interval;
	int err = kstrtouint(value, 0, &interval);

	if (err)
		return err;
	if (interval > (param->arg == &poll_spin_us ? 100 : 1000))
		return -ERANGE;
	WRITE_ONCE(*(unsigned int *)param->arg, interval);
	return 0;
}

static const struct kernel_param_ops poll_interval_ops = {
	.set = poll_interval_set,
	.get = param_get_uint,
};
module_param_cb(poll_sleep_us, &poll_interval_ops, &poll_sleep_us, 0644);
MODULE_PARM_DESC(poll_sleep_us, "Completion poll sleep in microseconds (0 busy polls, 1 default, max 1000)");
module_param_cb(poll_spin_us, &poll_interval_ops, &poll_spin_us, 0644);
MODULE_PARM_DESC(poll_spin_us, "Initial busy poll budget before sleeping (microseconds, default 0, max 100)");

static bool perf_snapshot;
module_param(perf_snapshot, bool, 0600);
MODULE_PARM_DESC(perf_snapshot, "Capture raw H13 counters per traced submission (needs profile_submit=Y and profile_events=Y)");

static unsigned int perf_mask = (1u << ANE_PERF_DESCRIPTORS) - 1;

static int perf_mask_set(const char *value, const struct kernel_param *param)
{
	unsigned int mask;
	int err = kstrtouint(value, 0, &mask);

	if (err)
		return err;
	if (mask & ~((1u << ANE_PERF_DESCRIPTORS) - 1))
		return -EINVAL;
	WRITE_ONCE(*(unsigned int *)param->arg, mask);
	return 0;
}

static const struct kernel_param_ops perf_mask_ops = {
	.set = perf_mask_set,
	.get = param_get_uint,
};
module_param_cb(perf_mask, &perf_mask_ops, &perf_mask, 0600);
MODULE_PARM_DESC(perf_mask, "Descriptor bitmask for counter snapshots (default all ten)");

static DEFINE_MUTEX(profile_lock);
static char profile_last[384] = "no submissions profiled\n";
static char profile_setup_last[384] = "no submissions profiled\n";

bool ane_tm_profiling(void)
{
	return READ_ONCE(profile_submit);
}

static int profile_last_get(char *buffer, const struct kernel_param *param)
{
	int length;

	mutex_lock(&profile_lock);
	length = scnprintf(buffer, sizeof(profile_last), "%s", (char *)param->arg);
	mutex_unlock(&profile_lock);
	return length;
}

static const struct kernel_param_ops profile_last_ops = {
	.get = profile_last_get,
};
module_param_cb(profile_last, &profile_last_ops, profile_last, 0444);
module_param_cb(profile_setup_last, &profile_last_ops, profile_setup_last, 0444);
MODULE_PARM_DESC(profile_setup_last, "Last profiled submission: lookup, engine lock and DART wall times");
MODULE_PARM_DESC(profile_last, "Last profiled submission: stage nanoseconds, IRQ counts and result");

#define ANE_TQ_COUNT 8
static const int TQ_PRTY_TABLE[ANE_TQ_COUNT] = { 0x1, 0x2, 0x3,	 0x4,
						 0x5, 0x6, 0x1e, 0x1f };

#define ANE_TM_BASE		  0x20000
#define ANE_TQ_BASE		  0x21000

#define TM_ADDR			  0x0
#define TM_INFO			  0x4
#define TM_PUSH			  0x8
#define TM_TQ_EN		  0xc

#define TM_IRQ_EVTC(line)	  (0x14 + ((line) * 0x14))
#define TM_IRQ_INFO(line)	  (0x18 + ((line) * 0x14))
#define TM_IRQ_UNK1(line)	  (0x1c + ((line) * 0x14))
#define TM_IRQ_TMST(line)	  (0x20 + ((line) * 0x14))
#define TM_IRQ_UNK2(line)	  (0x24 + ((line) * 0x14))

#define TM_COMMITTED		  0x44
#define TM_STATUS		  0x54
#define TM_ERROR1		  0x58
#define TM_ERROR2		  0x5c
#define TM_ERROR3		  0x60
#define TM_IRQ_EN1		  0x68
#define TM_IRQ_ACK		  0x6c
#define TM_IRQ_EN2		  0x70

#define TQ_STATUS(qid)		  (0x000 + ((qid) * 0x148))
#define TQ_PRTY(qid)		  (0x010 + ((qid) * 0x148))
#define TQ_VACANT(qid)		  (0x014 + ((qid) * 0x148))
#define TQ_INFO(qid)		  (0x01c + ((qid) * 0x148))

#define TQ_BAR1(qid, bdx)	  (0x020 + ((qid) * 0x148) + ((bdx) * 0x4))
#define TQ_NID1(qid)		  (0x0a0 + ((qid) * 0x148))
#define TQ_SIZE2(qid)		  (0x0a4 + ((qid) * 0x148))
#define TQ_ADDR2(qid)		  (0x0a8 + ((qid) * 0x148))

#define TQ_BAR2(qid, bdx)	  (0x0ac + ((qid) * 0x148) + ((bdx) * 0x4))
#define TQ_NID2(qid)		  (0x12c + ((qid) * 0x148))
#define TQ_SIZE1(qid)		  (0x130 + ((qid) * 0x148))
#define TQ_ADDR1(qid)		  (0x134 + ((qid) * 0x148))

#define TM_IS_IDLE		  0x1
#define ANE_TM_EVENTS_MAX	  0x1000

#define tm_read32(ane, off)	  (readl((ane)->engine + ANE_TM_BASE + (off)))
#define tq_read32(ane, off)	  (readl((ane)->engine + ANE_TQ_BASE + (off)))
#define tm_write32(ane, off, val) (writel(val, (ane)->engine + ANE_TM_BASE + (off)))
#define tq_write32(ane, off, val) (writel(val, (ane)->engine + ANE_TQ_BASE + (off)))

void ane_tm_enable(struct ane_device *ane)
{
	ane->bars_valid = false;
	tm_write32(ane, TM_TQ_EN, tm_read32(ane, TM_TQ_EN) | 0x1000);

	for (int qid = 0; qid < ANE_TQ_COUNT; qid++)
		tq_write32(ane, TQ_PRTY(qid), TQ_PRTY_TABLE[qid]);

	tm_write32(ane, TM_IRQ_EN1, 0x4000000);
	tm_write32(ane, TM_IRQ_EN2, 0x6);
}

void ane_tm_disable(struct ane_device *ane)
{
	tm_write32(ane, TM_IRQ_EN1, 0);
	tm_write32(ane, TM_IRQ_EN2, 0);
	tm_write32(ane, TM_TQ_EN, tm_read32(ane, TM_TQ_EN) & ~0x1000);
}

int ane_tm_enqueue(struct ane_device *ane, struct ane_request *req)
{
	int qid = req->qid;
	bool reuse = READ_ONCE(reuse_bars);
	bool cached = reuse && ane->bars_valid && ane->bars_qid == qid;
	u64 start = 0;

	lockdep_assert_held(&ane->engine_lock);
	ane->bars_valid = false;
	if (req->profile_submit)
		start = ktime_get_ns();

	tq_write32(ane, TQ_STATUS(qid), 0x1);

	for (int bdx = 0; bdx < ANE_TILE_COUNT; bdx++) {
		if (!cached || ane->bars[bdx] != req->bar[bdx])
			tq_write32(ane, TQ_BAR1(qid, bdx), req->bar[bdx]);
	}
	if (reuse) {
		memcpy(ane->bars, req->bar, sizeof(ane->bars));
		ane->bars_qid = qid;
		ane->bars_valid = true;
	}

	tq_write32(ane, TQ_SIZE1(qid), ((req->td_size >> 2) - 1) << 0x10);
	tq_write32(ane, TQ_ADDR1(qid), req->btsp_iova);
	tq_write32(ane, TQ_NID1(qid), (req->nid & 0xff) << 8 | 1);
	if (req->profile_submit)
		req->enqueue_ns = ktime_get_ns() - start;

	return 0;
}

static void ane_tm_push_tq(struct ane_device *ane, struct ane_request *req)
{
	int qid = req->qid;

	tm_write32(ane, TM_ADDR, tq_read32(ane, TQ_ADDR1(qid)));
	tm_write32(ane, TM_INFO, tq_read32(ane, TQ_SIZE1(qid)) | req->td_count);
	tm_write32(ane, TM_PUSH, TQ_PRTY_TABLE[qid] | (qid & 7) << 8);
}

/* Writers and snapshot readers serialize on engine_lock. Only the reader
 * allocates a snapshot; no allocation or formatting in the event drain. */
#define TM_SLOTS 256
struct tm_record {
	u64 id, ns;
	u32 nid, tasks, info, tick;
	int line, rc;
	char kind;
};

struct ane_timeline {
	u64 head, id;
	struct ane_request *active;
	struct tm_record slots[TM_SLOTS];
};

static void tm_record(struct ane_device *ane, char kind, int line,
		      u32 info, u32 tick, int rc)
{
	struct ane_timeline *t = ane->timeline;
	struct ane_request *r;

	if (!t || !t->active)
		return;
	r = t->active;
	t->slots[t->head++ % TM_SLOTS] = (struct tm_record) {
		.id = t->id, .ns = ktime_get_ns(), .nid = r->nid,
		.tasks = r->td_count, .kind = kind, .line = line,
		.info = info, .tick = tick, .rc = rc,
	};
}

static int ane_timeline_show(struct seq_file *s, void *unused)
{
	struct ane_device *ane = s->private;
	struct ane_timeline *copy = kvmalloc(sizeof(*copy), GFP_KERNEL);
	u64 first;

	if (!copy)
		return -ENOMEM;
	mutex_lock(&ane->engine_lock);
	memcpy(copy, ane->timeline, sizeof(*copy));
	mutex_unlock(&ane->engine_lock);
	first = copy->head > TM_SLOTS ? copy->head - TM_SLOTS : 0;
	seq_printf(s, "# overwritten=%llu head=%llu\n", first, copy->head);
	seq_puts(s, "# seq id ns nid tasks kind line info tick rc\n");
	for (u64 i = first; i < copy->head; i++) {
		struct tm_record *r = &copy->slots[i % TM_SLOTS];

		seq_printf(s, "%llu %llu %llu %u %u %c %d %u %u %d\n",
			   i, r->id, r->ns, r->nid, r->tasks, r->kind,
			   r->line, r->info, r->tick, r->rc);
	}
	kvfree(copy);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ane_timeline);

/* engine_lock serializes submissions. Readers can sample an open interval
 * without waiting for the engine or triggering a runtime-PM transition. */
static u64 ane_busy_ns(struct ane_device *ane, u64 now)
{
	return ane->busy_ns + (ane->busy_since ? now - ane->busy_since : 0);
}

static void ane_stats_update(struct ane_device *ane, bool begin)
{
	u64 now;

	spin_lock(&ane->stats_lock);
	now = ktime_get_ns();
	if (begin) {
		ane->busy_since = now;
	} else {
		ane->busy_ns = ane_busy_ns(ane, now);
		ane->busy_since = 0;
		ane->completed_jobs++;
	}
	spin_unlock(&ane->stats_lock);
}

static ssize_t ane_stats_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct ane_device *ane = dev_get_drvdata(dev);
	u64 busy, jobs;
	bool active;

	spin_lock(&ane->stats_lock);
	busy = ane_busy_ns(ane, ktime_get_ns());
	jobs = ane->completed_jobs;
	active = !!ane->busy_since;
	spin_unlock(&ane->stats_lock);
	return sysfs_emit(buf, "busy_ns %llu\njobs %llu\nin_flight %u\n",
			  busy, jobs, (unsigned int)active);
}
static DEVICE_ATTR_RO(ane_stats);

#define ANE_PERF_SLOTS		  64

/* Keep MMIO disabled until the offline counter-access review is approved
 * and its predictions are recorded. No runtime parameter bypasses this.
 * The engine mapping is only 0x24000 bytes, so these offsets are not even
 * mapped by this driver today. */
#define ANE_PERF_MMIO_VERIFIED 0

static bool ane_perf_ready(void *ctx)
{
	struct ane_device *ane = ctx;

	if (!ANE_PERF_MMIO_VERIFIED || !READ_ONCE(perf_snapshot) ||
	    !ane->perf_base || ane->removed || atomic_read(&ane->wedged))
		return false;
	return pm_runtime_active(ane->dev);
}

/* The static M1 table selects Apple's plain 64-bit read (0x92bbd8c), not the
 * high-word-agreement helper, so mirror that. Descriptor offsets are
 * aperture-relative; translate them into the mapped counter window first. */
static bool ane_perf_mmio_read(void *ctx, u32 offset, u64 *value)
{
	struct ane_device *ane = ctx;
	u32 window;

	if (!ane->perf_base || !value ||
	    !ane_perf_window_offset(offset, &window))
		return false;
	*value = readq(ane->perf_base + window);
	return true;
}

/* No overflow or reset status register has been identified, so the counter
 * width and reset behavior stay unverified until calibration establishes
 * them. */
static u32 ane_perf_status(void *ctx)
{
	return ANE_PERF_UNVERIFIED;
}

static const struct ane_perf_ops ane_perf_ops = {
	.ready = ane_perf_ready,
	.read = ane_perf_mmio_read,
	.status = ane_perf_status,
};

static int ane_perf_show(struct seq_file *s, void *unused)
{
	struct ane_device *ane = s->private;
	struct ane_perf_sample *samples;
	struct ane_perf_ring ring;
	u64 n, first;

	if (!ane->perf.slots || !ane->perf.capacity)
		return 0;
	samples = kvmalloc_array(ane->perf.capacity, sizeof(*samples), GFP_KERNEL);
	if (!samples)
		return -ENOMEM;
	mutex_lock(&ane->engine_lock);
	ring = ane->perf;
	memcpy(samples, ring.slots, ring.capacity * sizeof(*samples));
	mutex_unlock(&ane->engine_lock);
	seq_printf(s, "# captured=%llu lost=%llu capacity=%u head=%llu\n",
		   ring.captured, ring.lost, ring.capacity, ring.head);
	first = ring.head > ring.capacity ? ring.head - ring.capacity : 0;
	for (n = first; n < ring.head; n++) {
		const struct ane_perf_sample *sample = &samples[n % ring.capacity];

		seq_printf(s, "sample %llu id %llu ns %llu mask %#x status %#x paired %u\n",
			   sample->seq, sample->id, sample->ns,
			   sample->mask, sample->status, sample->paired);
		for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++) {
			if (!(sample->mask & (1u << d)))
				continue;
			seq_printf(s, "s%d %s %llx\n", d, ane_perf_descriptors[d].name,
				   sample->start[d]);
			if (sample->paired)
				seq_printf(s, "d%d %s %llx\n", d,
					   ane_perf_descriptors[d].name,
					   sample->raw[d]);
		}
	}
	kvfree(samples);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ane_perf);

/* Idle calibration: two reads of each descriptor with no intervening work.
 * Equal nonzero values indicate a persistent counter; a value followed by
 * zero indicates a counter that clears on read. Two zeros are inconclusive. */
static int ane_perf_pair_show(struct seq_file *s, void *unused)
{
	struct ane_device *ane = s->private;
	u64 first[ANE_PERF_DESCRIPTORS], second[ANE_PERF_DESCRIPTORS], config = 0;
	u32 mask, status = 0;
	bool ready;
	int err;

	if (!ANE_PERF_MMIO_VERIFIED) {
		seq_puts(s, "# MMIO not verified\n");
		return 0;
	}
	if (!READ_ONCE(perf_snapshot)) {
		seq_puts(s, "# snapshot disabled\n");
		return 0;
	}
	/* Hold a runtime-PM reference for both reads: active-by-luck is not a
	 * guarantee that the counter page stays powered and clocked. */
	err = pm_runtime_resume_and_get(ane->dev);
	if (err < 0) {
		seq_puts(s, "# not ready\n");
		return 0;
	}
	mutex_lock(&ane->engine_lock);
	mask = READ_ONCE(perf_mask);
	/* ane_perf_pair checks readiness before any access and reads config
	 * before any descriptor, so perf_mask=0 does exactly one MMIO read.
	 * The engine lock keeps the device state used by that check stable. */
	ready = ane_perf_pair(&ane_perf_ops, ane, mask, first, second, &config,
			      &status);
	mutex_unlock(&ane->engine_lock);
	pm_runtime_mark_last_busy(ane->dev);
	pm_runtime_put_autosuspend(ane->dev);
	seq_printf(s, "# mask=%#x status=%#x\n", mask, status);
	/* Read-only config state: separates disabled counters from enabled
	 * counters that read zero. Never write it without a new access review.
	 * Start and Stop both leave the low 0xfff bits set; only bits 32-43
	 * differ, so the low bits are not evidence of enablement. */
	if (ready)
		seq_printf(s, "cfg ANE_PERF_CONFIG %llx\n", config);
	if (!ready) {
		seq_puts(s, "# not ready\n");
		return 0;
	}
	for (int d = 0; d < ANE_PERF_DESCRIPTORS; d++) {
		if (!(mask & (1u << d)))
			continue;
		seq_printf(s, "a%d %s %llx\n", d, ane_perf_descriptors[d].name,
			   first[d]);
		seq_printf(s, "b%d %s %llx\n", d, ane_perf_descriptors[d].name,
			   second[d]);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ane_perf_pair);

void ane_timeline_init(struct ane_device *ane)
{
	char name[96];

	if (stats) {
		spin_lock_init(&ane->stats_lock);
		ane->stats_registered = !device_create_file(ane->dev, &dev_attr_ane_stats);
		if (!ane->stats_registered)
			dev_warn(ane->dev, "ane_stats unavailable\n");
	}
	ane->timeline = devm_kzalloc(ane->dev, sizeof(*ane->timeline), GFP_KERNEL);
	if (!ane->timeline)
		return;
	snprintf(name, sizeof(name), "ane_tm_%s", dev_name(ane->dev));
	ane->timeline_file = debugfs_create_file(name, 0400, NULL, ane,
						 &ane_timeline_fops);
	ane->perf.slots = devm_kcalloc(ane->dev, ANE_PERF_SLOTS,
				      sizeof(*ane->perf.slots), GFP_KERNEL);
	if (!ane->perf.slots) {
		dev_warn(ane->dev, "ane_perf unavailable\n");
		return;
	}
	ane->perf.capacity = ANE_PERF_SLOTS;
	snprintf(name, sizeof(name), "ane_perf_%s", dev_name(ane->dev));
	ane->perf_file = debugfs_create_file(name, 0400, NULL, ane, &ane_perf_fops);
	snprintf(name, sizeof(name), "ane_perf_pair_%s", dev_name(ane->dev));
	ane->perf_pair_file = debugfs_create_file(name, 0400, NULL, ane,
						 &ane_perf_pair_fops);
}

void ane_timeline_remove(struct ane_device *ane)
{
	if (ane->stats_registered)
		device_remove_file(ane->dev, &dev_attr_ane_stats);
	debugfs_remove(ane->timeline_file);
	debugfs_remove(ane->perf_file);
	debugfs_remove(ane->perf_pair_file);
}

static int ane_tm_collect_events(struct ane_device *ane,
				 struct ane_request *req, u32 *finished,
				 u32 *counts, u32 *last_info)
{
	for (unsigned int line = 0; line < 2; line++) {
		u32 count = tm_read32(ane, TM_IRQ_EVTC(line));

		if (count > ANE_TM_EVENTS_MAX) {
			tm_record(ane, 'X', line, count, 0, -EIO);
			return -EIO;
		}
		for (u32 n = 0; n < count; n++) {
			u32 info = tm_read32(ane, TM_IRQ_INFO(line));
			u32 tick;

			tm_read32(ane, TM_IRQ_UNK1(line));
			tick = tm_read32(ane, TM_IRQ_TMST(line));
			tm_read32(ane, TM_IRQ_UNK2(line));
			tm_record(ane, req ? 'E' : 'S', line, info, tick, 0);
			if (counts)
				counts[line]++;
			if (last_info)
				last_info[line] = info;
			if (req && info == (0x05000000 | (req->nid << 16) |
					    (req->td_count - 1)))
				*finished |= BIT(line);
		}
	}
	tm_write32(ane, TM_IRQ_ACK, tm_read32(ane, TM_IRQ_ACK) | 2);
	return *finished == 3 && (tm_read32(ane, TM_STATUS) & TM_IS_IDLE);
}

static int ane_tm_poll_step(struct ane_device *ane, struct ane_request *req,
			    u32 *finished, u32 *counts, u32 *last_info)
{
	if (ane_dart_faulted(ane, NULL, NULL, NULL))
		return -EIO;
	return ane_tm_collect_events(ane, req, finished, counts, last_info);
}

static void ane_tm_wedge(struct ane_device *ane, struct ane_request *req,
			 int err, u32 finished, const u32 *last_info)
{
	if (atomic_xchg(&ane->wedged, 1) == 0) {
		__module_get(THIS_MODULE);
		dev_err(ane->dev,
			"tm wedged: err=%d finish=0x%x last_info=[0x%x,0x%x] (q%d nid=0x%x tasks=%u); mappings retained until reboot\n",
			err, finished, last_info[0], last_info[1],
			req->qid, req->nid, req->td_count);
	}
}

static int ane_tm_run(struct ane_device *ane, struct ane_request *req)
{
	u32 finished = 0;
	u32 counts[2] = {};
	u32 last_info[2] = {};
	u32 fault_status = 0;
	u64 fault_iova = 0;
	int fault_bank = -1;
	bool faulted = false;
	unsigned int sleep_us = READ_ONCE(poll_sleep_us);
	unsigned int spin_us = READ_ONCE(poll_spin_us);
	u64 start = 0, pushed = 0, idle = 0, drained = 0, released;
	ktime_t deadline = ktime_add_ms(ktime_get(), 1000);
	int err, status;

	lockdep_assert_held(&ane->engine_lock);

	if (ane_dart_faulted(ane, &fault_iova, &fault_status, &fault_bank)) {
		dev_err(ane->dev,
			"pre-launch DART fault latched on bank %d status=%#x iova=%#llx\n",
			fault_bank, fault_status, fault_iova);
		err = -EIO;
		ane_tm_wedge(ane, req, err, finished, last_info);
		return err;
	}

	err = ane_tm_collect_events(ane, NULL, &finished, NULL, NULL);
	if (err < 0) {
		ane_tm_wedge(ane, req, err, finished, last_info);
		return err;
	}

	tm_record(ane, 'P', -1, 0, 0, 0);
	if (req->profile_submit)
		start = ktime_get_ns();

	wmb();
	ane_tm_push_tq(ane, req);
	if (req->profile_submit)
		pushed = ktime_get_ns();

	/* Spend the spin budget only once, including on a DART fault retry.
	 * Keep the same completion matcher, timeout and post-poll fault checks.
	 */
	for (;;) {
		if (ktime_compare(ktime_get(), deadline) >= 0) {
			err = -ETIMEDOUT;
			break;
		}
		status = 0;
		if (sleep_us && spin_us) {
			ktime_t until = ktime_add_us(ktime_get(), spin_us);

			spin_us = 0;
			do {
				status = ane_tm_poll_step(ane, req, &finished, counts, last_info);
				if (status)
					break;
				cpu_relax();
			} while (ktime_before(ktime_get(), until) &&
				 ktime_before(ktime_get(), deadline) && !need_resched());
		}
		err = 0;
		if (!status)
			err = read_poll_timeout(ane_tm_poll_step, status,
						status != 0 || ktime_compare(ktime_get(), deadline) >= 0,
						sleep_us, 1000000, false,
						ane, req, &finished, counts, last_info);
		if (!err && status < 0)
			err = status;
		if (!err && !status)
			err = -ETIMEDOUT;
		if (ane_dart_faulted(ane, &fault_iova, &fault_status, &fault_bank)) {
			faulted = true;
			/* Only SID 0 belongs to the ANE domain. Never install a
			 * scratch mapping in response to another stream's fault.
			 */
			if (fault_status & GENMASK(27, 24)) {
				err = -EIO;
				break;
			}
			err = ane_dart_drain_fault(ane, fault_iova);
			if (err)
				break;
			continue;
		}
		break;
	}

	if (req->profile_submit)
		idle = ktime_get_ns();

	if (faulted) {
		if (err || ane_dart_faulted(ane, NULL, NULL, NULL)) {
			err = err ?: -EIO;
			ane_tm_wedge(ane, req, err, finished, last_info);
			return err;
		}
		status = tq_read32(ane, TQ_NID1(req->qid));
		tq_write32(ane, TQ_NID1(req->qid), status & ~1U);
		rmb();
		tq_write32(ane, TQ_STATUS(req->qid), 0x0);
		ane_dart_release_scratch(ane, ane->scratch, ane->scratch_pages);
		dev_err(ane->dev,
			"DART fault contained: bank=%d status=%#x iova=%#llx scratch=%d\n",
			fault_bank, fault_status, fault_iova, ane->scratch_pages);
		ane->scratch_pages = 0;
		return -EIO;
	}

	if (err) {
		ane_tm_wedge(ane, req, err, finished, last_info);
		return err;
	}

	status = tq_read32(ane, TQ_NID1(req->qid));
	if (((status >> 8) & 0xff) != req->nid) {
		err = -EIO;
		ane_tm_wedge(ane, req, err, finished, last_info);
		return err;
	}
	/* The post-submission snapshot runs in ane_tm_execute, still inside the
	 * ioctl's powered window, so it is recorded on every return path. */
	tq_write32(ane, TQ_NID1(req->qid), status & ~1U);
	rmb();
	if (req->profile_submit)
		drained = ktime_get_ns();
	tq_write32(ane, TQ_STATUS(req->qid), 0x0);

	if (req->profile_submit) {
		released = ktime_get_ns();
		mutex_lock(&profile_lock);
		scnprintf(profile_setup_last, sizeof(profile_setup_last),
			  "lookup_ns=%llu lock_ns=%llu confine_ns=%llu\n",
			  req->lookup_ns, req->lock_ns, req->confine_ns);
		scnprintf(profile_last, sizeof(profile_last),
			  "tasks=%u poll_sleep_us=%u enqueue_ns=%llu push_ns=%llu wait_ns=%llu irq_ns=%llu release_ns=%llu irq0=%u irq1=%u result=%d\n",
			  req->td_count, sleep_us, req->enqueue_ns, pushed - start,
			  idle - pushed, drained - idle, released - drained,
			  counts[0], counts[1], 0);
		mutex_unlock(&profile_lock);
	}

	return 0;
}

int ane_tm_execute(struct ane_device *ane, struct ane_request *req)
{
	struct ane_timeline *t = ane->timeline;
	bool record = req->profile_submit && t && READ_ONCE(profile_events);
	bool perf = false;
	int rc;

	if (ane->stats_registered)
		ane_stats_update(ane, true);
	if (record) {
		t->id++;
		t->active = req;
		tm_record(ane, 'B', -1, 0, 0, 0);
		if (READ_ONCE(perf_snapshot))
			perf = ane_perf_begin(&ane->perf, &ane_perf_ops, ane,
					      t->id, READ_ONCE(perf_mask));
	}
	rc = ane_tm_run(ane, req);
	if (record) {
		/* End snapshot before the F marker so its timestamp stays
		 * inside [B, F] for the telemetry join. The snapshot cost is
		 * part of the interval only in profiling runs and is measured
		 * by the trial's recording-off control. */
		if (perf)
			ane_perf_end(&ane->perf, &ane_perf_ops, ane, ktime_get_ns());
		tm_record(ane, 'F', -1, 0, 0, rc);
		t->active = NULL;
	}
	if (ane->stats_registered)
		ane_stats_update(ane, false);
	return rc;
}
