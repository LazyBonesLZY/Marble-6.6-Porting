// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble SM7475 (4+3+1: CPUs 0-3 / 4-6 / 7) game frame_detect prediction
 * and dynamic OPP refinement helper for oplus_bsp_game_opt.ko.
 *
 * Reads real cpufreq_policy frequency tables and Energy Model states at
 * runtime. Never hardcodes SM8850 OPP/voltage/thermal tables and never
 * raises ceilings above policy->max or thermal-pressure limits.
 */
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include "game_opt_internal.h"

#define FD_RING_SIZE		16U
#define FD_MAX_CLUSTERS		3U

struct fd_cluster_info {
	bool valid;
	unsigned int first_cpu;
	cpumask_t cpus;
	unsigned long cap_orig;
	unsigned int min_khz;
	unsigned int max_khz;
	unsigned int cur_khz;
	unsigned int rec_khz;
	unsigned int nr_opps;
};

static DEFINE_MUTEX(fd_lock);
static struct proc_dir_entry *fd_dir;
static struct proc_dir_entry *fd_entries[4];
static bool fd_enabled = true;
static bool fd_opp_refine = true;
static pid_t fd_game_tgid;
static pid_t fd_render_tid;
static u64 fd_last_frame_ns;
static u64 fd_ewma_ns;
static u64 fd_jitter_ns;
static u64 fd_pred_period_ns;
static u64 fd_ring[FD_RING_SIZE];
static unsigned int fd_ring_idx;
static unsigned int fd_ring_cnt;
static u64 fd_total_frames;
static u64 fd_late_frames;
static u64 fd_pred_misses;
static bool fd_last_pred_miss;
static struct fd_cluster_info fd_clusters[FD_MAX_CLUSTERS];
static unsigned int fd_nr_clusters;

enum fd_node {
	FD_ENABLE = 0,
	FD_OPP_REFINE,
	FD_STATUS,
	FD_PREDICT_INFO,
};

static void fd_probe_clusters_locked(void)
{
	cpumask_t seen;
	int cpu;

	cpumask_clear(&seen);
	memset(fd_clusters, 0, sizeof(fd_clusters));
	fd_nr_clusters = 0;

	for_each_online_cpu(cpu) {
		struct cpufreq_policy *pol;
		struct fd_cluster_info *c;
		const struct cpufreq_frequency_table *pos;
		unsigned int nr = 0;

		if (cpumask_test_cpu(cpu, &seen) || fd_nr_clusters >= FD_MAX_CLUSTERS)
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		down_read(&pol->rwsem);
		c = &fd_clusters[fd_nr_clusters];
		c->valid = true;
		c->first_cpu = cpumask_first(pol->related_cpus);
		cpumask_copy(&c->cpus, pol->related_cpus);
		cpumask_or(&seen, &seen, pol->related_cpus);
		c->cap_orig = arch_scale_cpu_capacity(c->first_cpu);
		c->min_khz = pol->cpuinfo.min_freq;
		c->max_khz = pol->max;
		c->cur_khz = pol->cur;
		if (pol->freq_table) {
			cpufreq_for_each_valid_entry(pos, pol->freq_table)
				nr++;
		}
		up_read(&pol->rwsem);
		c->nr_opps = nr;
		cpufreq_cpu_put(pol);
		fd_nr_clusters++;
	}
}

static void fd_refine_opps_locked(u64 target_period_ns, bool late)
{
	unsigned int i;
	u64 ratio_q10 = 1024;

	if (!fd_nr_clusters)
		fd_probe_clusters_locked();
	if (!target_period_ns)
		return;
	if (fd_ewma_ns) {
		ratio_q10 = div64_u64((fd_ewma_ns + (fd_jitter_ns >> 1)) << 10,
				      target_period_ns);
		ratio_q10 = clamp_t(u64, ratio_q10, 512ULL, 1400ULL);
	}
	if (late && ratio_q10 < 1152ULL)
		ratio_q10 = 1152ULL;

	for (i = 0; i < fd_nr_clusters; i++) {
		struct fd_cluster_info *c = &fd_clusters[i];
		struct cpufreq_policy *pol;
		unsigned long therm, eff_max_khz;
		unsigned int desired_khz, resolved_khz;
		unsigned int pol_cur, pol_max, cpuinfo_max;
		int idx;

		if (!c->valid)
			continue;
		pol = cpufreq_cpu_get(c->first_cpu);
		if (!pol)
			continue;
		down_read(&pol->rwsem);
		pol_cur = pol->cur;
		pol_max = pol->max;
		cpuinfo_max = pol->cpuinfo.max_freq;
		c->cur_khz = pol_cur;
		c->max_khz = pol_max;
		therm = arch_scale_thermal_pressure(c->first_cpu);
		if (therm >= c->cap_orig)
			eff_max_khz = c->min_khz;
		else if (c->cap_orig)
			eff_max_khz = div_u64((u64)cpuinfo_max *
					      (c->cap_orig - therm),
					      c->cap_orig);
		else
			eff_max_khz = pol_max;
		/* Never exceed policy->max or thermal headroom. */
		eff_max_khz = min_t(unsigned long, eff_max_khz, pol_max);
		eff_max_khz = max_t(unsigned long, eff_max_khz, c->min_khz);

		/* Cluster scaling tailored gently for 4+3+1: Silver/Gold/Prime. */
		desired_khz = (unsigned int)div64_u64((u64)c->cur_khz * ratio_q10, 1024ULL);
		if (late && i >= 1)
			desired_khz = max(desired_khz,
					  (unsigned int)div_u64((u64)eff_max_khz * (i == 2 ? 90 : 80), 100));
		desired_khz = clamp_t(unsigned int, desired_khz, c->min_khz, (unsigned int)eff_max_khz);
		resolved_khz = desired_khz;
		if (pol->freq_table) {
			idx = cpufreq_frequency_table_target(pol, desired_khz,
							     CPUFREQ_RELATION_LE);
			if (idx >= 0)
				resolved_khz = pol->freq_table[idx].frequency;
		}
		up_read(&pol->rwsem);
		c->rec_khz = clamp_t(unsigned int, resolved_khz, c->min_khz, (unsigned int)eff_max_khz);
		cpufreq_cpu_put(pol);
	}
}

void game_frame_detect_reset(void)
{
	mutex_lock(&fd_lock);
	fd_last_frame_ns = 0;
	fd_ewma_ns = 0;
	fd_jitter_ns = 0;
	fd_pred_period_ns = 0;
	fd_ring_idx = 0;
	fd_ring_cnt = 0;
	fd_last_pred_miss = false;
	memset(fd_ring, 0, sizeof(fd_ring));
	mutex_unlock(&fd_lock);
}

void game_frame_detect_on_bind(pid_t game_tgid, pid_t render_tid)
{
	mutex_lock(&fd_lock);
	fd_game_tgid = game_tgid;
	fd_render_tid = render_tid;
	fd_last_frame_ns = 0;
	fd_ewma_ns = 0;
	fd_jitter_ns = 0;
	fd_pred_period_ns = 0;
	fd_ring_idx = 0;
	fd_ring_cnt = 0;
	fd_total_frames = 0;
	fd_late_frames = 0;
	fd_pred_misses = 0;
	fd_last_pred_miss = false;
	memset(fd_ring, 0, sizeof(fd_ring));
	fd_probe_clusters_locked();
	mutex_unlock(&fd_lock);
}

void game_frame_detect_on_frame(u64 now_ns, u64 period_ns, bool late)
{
	u64 delta, abs_err;

	mutex_lock(&fd_lock);
	if (!fd_enabled) {
		mutex_unlock(&fd_lock);
		return;
	}
	fd_total_frames++;
	if (late)
		fd_late_frames++;
	if (fd_last_frame_ns && now_ns > fd_last_frame_ns) {
		delta = now_ns - fd_last_frame_ns;
		if (delta <= 250ULL * NSEC_PER_MSEC) {
			fd_ring[fd_ring_idx] = delta;
			fd_ring_idx = (fd_ring_idx + 1) % FD_RING_SIZE;
			if (fd_ring_cnt < FD_RING_SIZE)
				fd_ring_cnt++;
			if (!fd_ewma_ns) {
				fd_ewma_ns = delta;
				fd_jitter_ns = 0;
			} else {
				abs_err = delta > fd_ewma_ns ?
					  delta - fd_ewma_ns : fd_ewma_ns - delta;
				fd_ewma_ns = ((fd_ewma_ns * 7ULL) + delta) >> 3;
				fd_jitter_ns = ((fd_jitter_ns * 3ULL) + abs_err) >> 2;
			}
			fd_pred_period_ns = fd_ewma_ns + (fd_jitter_ns >> 1);
			fd_last_pred_miss = fd_pred_period_ns > period_ns + (period_ns >> 3);
			if (fd_last_pred_miss)
				fd_pred_misses++;
		}
	}
	fd_last_frame_ns = now_ns;
	if (fd_opp_refine)
		fd_refine_opps_locked(period_ns, late || fd_last_pred_miss);
	mutex_unlock(&fd_lock);
}

static int fd_show(struct seq_file *m, void *unused)
{
	enum fd_node node = (unsigned long)m->private;
	unsigned int i;

	if (!game_opt_privileged())
		return -EPERM;
	mutex_lock(&fd_lock);
	switch (node) {
	case FD_ENABLE:
		seq_printf(m, "%u\n", fd_enabled);
		break;
	case FD_OPP_REFINE:
		seq_printf(m, "%u\n", fd_opp_refine);
		break;
	case FD_STATUS:
		seq_printf(m, "enabled=%u opp_refine=%u tgid=%d render=%d clusters=%u frames=%llu late=%llu pred_misses=%llu\n",
			   fd_enabled, fd_opp_refine, fd_game_tgid, fd_render_tid,
			   fd_nr_clusters, fd_total_frames, fd_late_frames, fd_pred_misses);
		break;
	case FD_PREDICT_INFO:
		seq_printf(m, "ewma_us=%llu jitter_us=%llu pred_us=%llu miss=%u samples=%u\n",
			   div_u64(fd_ewma_ns, 1000), div_u64(fd_jitter_ns, 1000),
			   div_u64(fd_pred_period_ns, 1000), fd_last_pred_miss, fd_ring_cnt);
		for (i = 0; i < fd_nr_clusters; i++) {
			const struct fd_cluster_info *c = &fd_clusters[i];

			seq_printf(m, "cluster=%u cpus=%*pbl cap=%lu opps=%u cur_khz=%u max_khz=%u rec_khz=%u\n",
				   i, cpumask_pr_args(&c->cpus), c->cap_orig,
				   c->nr_opps, c->cur_khz, c->max_khz, c->rec_khz);
		}
		break;
	}
	mutex_unlock(&fd_lock);
	return 0;
}

static int fd_open(struct inode *inode, struct file *file)
{
	return single_open(file, fd_show, pde_data(inode));
}

static ssize_t fd_write(struct file *f, const char __user *buf, size_t n, loff_t *pos)
{
	enum fd_node node = (unsigned long)pde_data(file_inode(f));
	char text[16];
	unsigned int val;

	if (!game_opt_privileged())
		return -EPERM;
	if (node != FD_ENABLE && node != FD_OPP_REFINE)
		return -EPERM;
	if (!n || n >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, n))
		return -EFAULT;
	if (memchr(text, 0, n))
		return -EINVAL;
	text[n] = '\0';
	if (kstrtouint(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	mutex_lock(&fd_lock);
	if (node == FD_ENABLE) {
		fd_enabled = val;
		if (!val) {
			fd_last_frame_ns = 0;
			fd_last_pred_miss = false;
		}
	} else {
		fd_opp_refine = val;
	}
	mutex_unlock(&fd_lock);
	return n;
}

static const struct proc_ops fd_ops = {
	.proc_open = fd_open,
	.proc_read = seq_read,
	.proc_write = fd_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int game_frame_detect_init(struct proc_dir_entry *root)
{
	static const char * const names[4] = {
		[FD_ENABLE] = "enable",
		[FD_OPP_REFINE] = "opp_refine",
		[FD_STATUS] = "status",
		[FD_PREDICT_INFO] = "predict_info",
	};
	unsigned long i;

	if (!root)
		return -EINVAL;
	fd_dir = proc_mkdir("frame_detect", root);
	if (!fd_dir)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		umode_t mode = i <= FD_OPP_REFINE ? 0660 : 0440;

		fd_entries[i] = proc_create_data(names[i], mode, fd_dir, &fd_ops, (void *)i);
		if (!fd_entries[i]) {
			proc_remove(fd_dir);
			fd_dir = NULL;
			memset(fd_entries, 0, sizeof(fd_entries));
			return -ENOMEM;
		}
		proc_set_user(fd_entries[i], GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}
	mutex_lock(&fd_lock);
	fd_probe_clusters_locked();
	mutex_unlock(&fd_lock);
	return 0;
}

void game_frame_detect_exit(void)
{
	/* Parent /proc/game_opt root is already recursively removed by game_remove_root() */
	memset(fd_entries, 0, sizeof(fd_entries));
	fd_dir = NULL;
}
