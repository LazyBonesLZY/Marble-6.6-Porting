/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_FREQQOS_INTERNAL_H
#define _MARBLE_FREQQOS_INTERNAL_H

#include <linux/cpufreq.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>

#define MARBLE_MAX_CLUSTERS	3U

bool fqm_privileged(void);

/* freqqos_arbiter.c */
int freqqos_arbiter_init(void);
void freqqos_arbiter_exit(void);
void freqqos_arbiter_remove_policy(struct cpufreq_policy *p);
int oplus_add_freq_qos_request(struct freq_constraints *qos,
			       struct freq_qos_request *req,
			       enum freq_qos_req_type type, s32 value);
int oplus_update_freq_qos_request(struct freq_qos_request *req, s32 new_value);
int oplus_remove_freq_qos_request(struct freq_qos_request *req);
int oplus_restore_freq_qos_request(struct freq_qos_request *req);
int sbe_notify_event(unsigned long val, void *v);

/* freqqos_omrg.c */
int freqqos_omrg_init(void);
void freqqos_omrg_exit(void);
int omrg_cpufreq_check_limit(int cpu, unsigned int *min_freq, unsigned int *max_freq);
void omrg_ceiling_free(bool enable);

#endif /* _MARBLE_FREQQOS_INTERNAL_H */
