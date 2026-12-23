/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Original GEAS ABI and candidate maps: Copyright (C) 2020 Oplus. All rights reserved.
 * Marble adaptation based on OnePlusOSS SM8850 4c03af1d6d46, game_opt/geas_assist.c and
 * geas/cpu/geas_cpu_external.h. The ioctl size describes only the load, but
 * arg points to a base + load + type envelope. Leave unused donor fields in
 * userspace, in particular the 19,200 bytes of non-Marble power tables.
 */
#ifndef _MARBLE_GEAS_ASSIST_H
#define _MARBLE_GEAS_ASSIST_H

#define GEAS_TASKS 3
#define GEAS_MAPS 10
#define GEAS_CPUS 8

struct geas_maps {
	u8 count;
	u8 mem_ratio[GEAS_MAPS];
	u8 cpu[GEAS_MAPS][GEAS_TASKS];
};

struct geas_base {
	s32 tid[GEAS_TASKS];
	u8 exclusive_mask;
	u16 em_type[GEAS_TASKS];
	u32 threads;
	s32 em_mask;
	u8 em_para[8][4][50][12];
	struct geas_maps maps;
	u16 targetload[10][5][3];
	u8 dyn_enable, def_em_type, map_mask, ctr_mode[4];
	__aligned_u64 reserved[2];
};

struct geas_result {
	u32 khz[4];
	u8 map, cpu[GEAS_TASKS];
};

struct geas_load {
	u8 mask[4];
	u32 prev_khz[10], load[10];
	u8 prev_cpu[GEAS_TASKS], last_map;
	u16 util[GEAS_TASKS], clamp_min[GEAS_TASKS], clamp_max[GEAS_TASKS], pad;
	u32 soft_max[4], soft_min[4];
	__aligned_u64 reserved[2];
	struct geas_result out;
};

struct geas_msg {
	struct geas_base base;
	struct geas_load load;
	s32 type;
};

#define GEAS_SET_BASE _IOWR(0xdd, 0, struct geas_load)
#define GEAS_UPDATE_LOAD _IOWR(0xdd, 1, struct geas_load)
static_assert(sizeof(struct geas_load) == 184);
static_assert(offsetof(struct geas_base, maps) == 19228);
static_assert(offsetof(struct geas_base, map_mask) == 19572);
static_assert(offsetof(struct geas_msg, load) == 19600);
static_assert(offsetof(struct geas_msg, load.out) == 19760);
static_assert(sizeof(struct geas_result) == 20);

struct geas_pipeline {
	struct pid *pid[GEAS_TASKS];
	u32 threads;
	struct geas_maps maps;
	u8 mask;
};

/* Only used inside the EM read-side critical section. */
struct geas_domain {
	const struct em_perf_state *states;
	int nr;
	u32 min, max, targetload;
};

/* Retain donor pipeline indices, but the last three-thread map uses all
 * three Gold cores on Marble instead of putting a task on Silver CPU3.
 */
static const struct geas_maps geas_default_maps[] = {
	{ .count = 2, .cpu = { {7}, {6} } },
	{ .count = 4, .cpu = { {7, 6}, {7, 5}, {5, 7}, {5, 4} } },
	{ .count = 7, .cpu = { {7, 6, 5}, {7, 5, 6}, {5, 6, 7}, {7, 5, 4},
			       {5, 7, 4}, {5, 4, 7}, {6, 5, 4} } },
};

/* A legal recommendation must be a real state, even between two caps. */
static const struct em_perf_state *geas_pick_state(const struct geas_domain *d, u32 util)
{
	const struct em_perf_state *best = NULL;
	u32 demand = DIV_ROUND_UP(util * 100U, d->targetload);
	int i;

	for (i = 0; i < d->nr; i++) {
		const struct em_perf_state *ps = &d->states[i];

		if (ps->frequency > d->max)
			break;
		if (ps->frequency < d->min || !ps->performance || !ps->power)
			continue;
		best = ps;
		if (ps->performance >= demand)
			break;
	}
	return best;
}

static unsigned int geas_cluster(unsigned int cpu)
{
	return cpu < 4 ? 0 : cpu < 7 ? 1 : 2;
}

/* Compare at most ten placements. Prefer meeting the work budget, then
 * lower dynamic energy. Keep the previous map for differences below 2%.
 * No affinity change, cross-cluster voltage model or cpufreq write here.
 */
static bool geas_choose(const struct geas_pipeline *pipe, struct geas_load *load,
			const struct geas_domain *domains, const u8 *allowed, u8 online)
{
	struct geas_result best = {}, prev = {};
	u64 best_cost = U64_MAX, prev_cost = U64_MAX;
	u32 best_short = U32_MAX, prev_short = U32_MAX;
	u32 base[GEAS_CPUS] = {}, task[GEAS_TASKS];
	unsigned int i, j, cpu;

	if (!pipe->threads || pipe->threads > GEAS_TASKS || pipe->maps.count > GEAS_MAPS ||
	    load->last_map >= GEAS_MAPS)
		return false;
	for (cpu = 0; cpu < GEAS_CPUS; cpu++) {
		if (load->load[cpu] > SCHED_CAPACITY_SCALE)
			return false;
		if (online & BIT(cpu))
			base[cpu] = load->load[cpu];
	}
	for (j = 0; j < pipe->threads; j++) {
		u32 hi = load->clamp_max[j] ?: SCHED_CAPACITY_SCALE;

		cpu = load->prev_cpu[j];
		if (cpu >= GEAS_CPUS || load->util[j] > SCHED_CAPACITY_SCALE ||
		    hi > SCHED_CAPACITY_SCALE || load->clamp_min[j] > hi)
			return false;
		/* Don't count the migrating thread twice, or lose other work. */
		base[cpu] -= min_t(u32, base[cpu], load->util[j]);
		task[j] = clamp_t(u32, load->util[j], load->clamp_min[j], hi);
	}
	for (i = 0; i < pipe->maps.count; i++) {
		struct geas_result candidate = { .map = i };
		u32 busy[GEAS_CPUS], peak[GEAS_CLUSTER_NR] = {}, sum[GEAS_CLUSTER_NR] = {};
		u32 shortage = 0;
		u64 cost = 0;
		u8 used = 0;

		if (!(pipe->mask & BIT(i)))
			continue;
		memcpy(busy, base, sizeof(busy));
		for (j = 0; j < pipe->threads; j++) {
			cpu = pipe->maps.cpu[i][j];
			if (cpu >= GEAS_CPUS || !(online & allowed[j] & BIT(cpu)) ||
			    (used & BIT(cpu)))
				break;
			used |= BIT(cpu);
			busy[cpu] += task[j];
			candidate.cpu[j] = cpu;
		}
		if (j != pipe->threads)
			continue;
		for (cpu = 0; cpu < GEAS_CPUS; cpu++) {
			j = geas_cluster(cpu);
			peak[j] = max(peak[j], busy[cpu]);
			sum[j] += busy[cpu];
		}
		for (j = 0; j < GEAS_CLUSTER_NR; j++) {
			const struct em_perf_state *ps = geas_pick_state(&domains[j], peak[j]);

			if (!ps)
				return false;
			candidate.khz[j] = ps->frequency;
			if (peak[j] > ps->performance)
				shortage += peak[j] - ps->performance;
			cost += div64_u64((u64)ps->power * sum[j], ps->performance);
		}
		if (i == load->last_map) {
			prev = candidate;
			prev_cost = cost;
			prev_short = shortage;
		}
		if (shortage < best_short || (shortage == best_short && cost < best_cost)) {
			best = candidate;
			best_cost = cost;
			best_short = shortage;
		}
	}
	if (best_cost == U64_MAX)
		return false;
	load->out = prev_short == best_short && prev_cost <= best_cost + div_u64(best_cost, 50) ?
		prev : best;
	return true;
}
#endif
