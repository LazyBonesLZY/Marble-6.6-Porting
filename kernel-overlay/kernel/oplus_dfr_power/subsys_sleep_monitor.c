// SPDX-License-Identifier: GPL-2.0-only
/*
 * Subsystem sleep monitor (proc subsys_sleepmon entries) backed by QCOM SMEM.
 * Gracefully reports "unsupported" when Marble firmware does not publish
 * OPlus custom SMEM sleep-voter items 590/591.
 */
#define pr_fmt(fmt) "oplus_subsys_sleepmon: " fmt

#include <asm/barrier.h>
#include <linux/err.h>
#include <linux/math64.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>

#include "oplus_dfr_power_internal.h"

#define SLEEPMONITOR_SMEM_ADSP_PID	2
#define SLEEPMONITOR_SMEM_SSC_PID	3
#define SLEEPMONITOR_SMEM_CDSP_PID	5

#define LPRINFO_SMEM_ID			590
#define SLEEPVOTERS_SMEM_ID		591

#define NUM_COMPONENT_MODES		15
#define NUM_LPRM_MAX			5
#define NUM_SYNTH_MODES			5
#define XO_VOTERS_NUM			4
#define NUM_CLIENT_NODES		2
#define NUM_NPA_NODES			3

#define SUBSYSTEM_MODE_REASON_ACTIVE_THREAD	0x1
#define SUBSYSTEM_MODE_REASON_LPRM		0x2
#define SUBSYSTEM_MODE_REASON_SLEEP_DURATION	0x4
#define SUBSYSTEM_MODE_REASON_LATENCY		0x8
#define SUBSYSTEM_MODE_REASON_CLOCK		0x10

struct oplus_xo_voters {
	char xoclks[XO_VOTERS_NUM][16];
};

struct oplus_latency_voters {
	u64 mode_latency[NUM_SYNTH_MODES];
	int normal_latency;
	char normal_latency_client[16];
	u64 island_latency;
	u8 islands;
	u64 latency_budget;
};

struct oplus_duration_voters {
	u64 mode_duration[NUM_SYNTH_MODES];
	u64 normal_timer_expiry;
	u64 normal_timer_expiry_abs;
	u32 normal_timer_tid;
	char normal_timer_tname[16];
	u64 island_timer_expiry;
	u64 island_timer_expiry_abs;
	u32 island_id;
	u64 min_timer_expiry;
	u32 soft_duration;
	u64 sleep_duration;
};

struct oplus_lprm {
	u8 num_lprm;
	bool mode_supt[NUM_LPRM_MAX];
};

struct oplus_lpr {
	u8 num_lpr;
	char lpr[NUM_COMPONENT_MODES][16];
	struct oplus_lprm lprm[NUM_COMPONENT_MODES];
	u8 num_synth_modes;
};

struct oplus_npa_voters {
	u8 lpr_index;
	char resource_name[16];
	char client_name[NUM_CLIENT_NODES][16];
};

struct oplus_lpr_voters {
	bool mode_enabled[NUM_LPRM_MAX];
};

struct oplus_synth_voters {
	struct oplus_lpr_voters lprmodes[NUM_COMPONENT_MODES];
	struct oplus_npa_voters lprnpavoters[NUM_NPA_NODES];
};

struct oplus_active_thread {
	u32 tid;
	char tname[16];
};

struct oplus_mode_skip_reason {
	u32 reason;
};

struct oplus_subsys_sleepmon {
	struct oplus_xo_voters xo_voters;
	struct oplus_latency_voters latency_voters;
	struct oplus_duration_voters duration_voters;
	struct oplus_synth_voters synth_mode_voters;
	struct oplus_active_thread active_thread;
	struct oplus_mode_skip_reason modeskip_reason[NUM_SYNTH_MODES];
};

struct subsys_desc {
	const char *name;
	unsigned int pid;
	struct oplus_lpr *lpr;
	struct oplus_subsys_sleepmon *mon;
	bool ready;
	bool unavailable;
};

static struct proc_dir_entry *subsys_proc_dir;

static struct subsys_desc subsys_list[] = {
	{ .name = "adsp", .pid = SLEEPMONITOR_SMEM_ADSP_PID },
	{ .name = "cdsp", .pid = SLEEPMONITOR_SMEM_CDSP_PID },
	{ .name = "slpi", .pid = SLEEPMONITOR_SMEM_SSC_PID },
};

static u64 ticks_to_us(u64 ticks)
{
	if (ticks != U32_MAX && ticks != U64_MAX)
		return mul_u64_u32_div(ticks, 10, 192);
	return ticks;
}

static bool subsys_ensure_smem(struct subsys_desc *desc)
{
	size_t lpr_sz = 0, mon_sz = 0;
	void *lpr, *mon;

	if (smp_load_acquire(&desc->ready))
		return true;
	if (READ_ONCE(desc->unavailable))
		return false;

	lpr = qcom_smem_get(desc->pid, LPRINFO_SMEM_ID, &lpr_sz);
	if (IS_ERR_OR_NULL(lpr) || lpr_sz < sizeof(*desc->lpr)) {
		WRITE_ONCE(desc->unavailable, true);
		return false;
	}

	mon = qcom_smem_get(desc->pid, SLEEPVOTERS_SMEM_ID, &mon_sz);
	if (IS_ERR_OR_NULL(mon) || mon_sz < sizeof(*desc->mon)) {
		WRITE_ONCE(desc->unavailable, true);
		return false;
	}

	WRITE_ONCE(desc->lpr, lpr);
	WRITE_ONCE(desc->mon, mon);
	smp_store_release(&desc->ready, true);
	return true;
}

static int subsys_sleepmon_render(struct seq_file *seq, struct subsys_desc *desc, bool details)
{
	struct oplus_lpr *lpr;
	struct oplus_subsys_sleepmon *mon;
	u8 num_lpr, num_synth, num_lprm;
	int i, j, reason = 0;

	if (!subsys_ensure_smem(desc)) {
		seq_puts(seq, "unsupported\n");
		return 0;
	}

	lpr = READ_ONCE(desc->lpr);
	mon = READ_ONCE(desc->mon);
	num_lpr = min_t(u8, lpr->num_lpr, NUM_COMPONENT_MODES);
	num_synth = min_t(u8, lpr->num_synth_modes, NUM_SYNTH_MODES);

	if (mon->active_thread.tid != 0)
		reason |= SUBSYSTEM_MODE_REASON_ACTIVE_THREAD;

	for (i = 0; i < num_lpr; i++) {
		num_lprm = min_t(u8, lpr->lprm[i].num_lprm, NUM_LPRM_MAX);
		for (j = 0; j < num_lprm; j++) {
			if (!mon->synth_mode_voters.lprmodes[i].mode_enabled[j] &&
			    lpr->lprm[i].mode_supt[j])
				reason |= SUBSYSTEM_MODE_REASON_LPRM;
		}
	}

	for (i = 0; i < num_synth; i++) {
		if (mon->duration_voters.sleep_duration < mon->duration_voters.mode_duration[i]) {
			reason |= SUBSYSTEM_MODE_REASON_SLEEP_DURATION;
			break;
		}
	}

	for (i = 0; i < num_synth; i++) {
		if (mon->latency_voters.latency_budget < mon->latency_voters.mode_latency[i]) {
			reason |= SUBSYSTEM_MODE_REASON_LATENCY;
			break;
		}
	}

	for (i = 0; i < XO_VOTERS_NUM; i++) {
		if (strnlen(mon->xo_voters.xoclks[i], sizeof(mon->xo_voters.xoclks[i]))) {
			reason |= SUBSYSTEM_MODE_REASON_CLOCK;
			break;
		}
	}

	seq_printf(seq, "subsys=%s reason=0x%x active_tid=%u active_name=%.16s\n",
		   desc->name, reason, mon->active_thread.tid, mon->active_thread.tname);

	if (details) {
		seq_puts(seq, "xo_voters:");
		for (i = 0; i < XO_VOTERS_NUM; i++) {
			if (strnlen(mon->xo_voters.xoclks[i], sizeof(mon->xo_voters.xoclks[i])))
				seq_printf(seq, " %.16s", mon->xo_voters.xoclks[i]);
		}
		seq_putc(seq, '\n');
		seq_printf(seq, "latency_budget_us=%llu sleep_duration_us=%llu\n",
			   ticks_to_us(mon->latency_voters.latency_budget),
			   ticks_to_us(mon->duration_voters.sleep_duration));
	}
	return 0;
}

static int subsys_show_full(struct seq_file *seq, void *v)
{
	return subsys_sleepmon_render(seq, seq->private, true);
}

static int subsys_show_compact(struct seq_file *seq, void *v)
{
	return subsys_sleepmon_render(seq, seq->private, false);
}

static int subsys_open_full(struct inode *inode, struct file *file)
{
	return single_open(file, subsys_show_full, pde_data(inode));
}

static int subsys_open_compact(struct inode *inode, struct file *file)
{
	return single_open(file, subsys_show_compact, pde_data(inode));
}

static const struct proc_ops subsys_full_fops = {
	.proc_open	= subsys_open_full,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static const struct proc_ops subsys_compact_fops = {
	.proc_open	= subsys_open_compact,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int pm_subsys_sleepmon_init(void)
{
	int i;
	char compact_name[32];

	subsys_proc_dir = proc_mkdir("subsys_sleepmon", NULL);
	if (!subsys_proc_dir)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(subsys_list); i++) {
		proc_create_data(subsys_list[i].name, 0444, subsys_proc_dir,
				 &subsys_full_fops, &subsys_list[i]);
		snprintf(compact_name, sizeof(compact_name), "%s_compact",
			 subsys_list[i].name);
		proc_create_data(compact_name, 0444, subsys_proc_dir,
				 &subsys_compact_fops, &subsys_list[i]);
	}
	return 0;
}

void pm_subsys_sleepmon_exit(void)
{
	proc_remove(subsys_proc_dir);
	subsys_proc_dir = NULL;
}
