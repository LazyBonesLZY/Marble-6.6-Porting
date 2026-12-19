/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ZRAM_HYBRIDSWAP_H_
#define _ZRAM_HYBRIDSWAP_H_

#include <linux/types.h>

struct device;
struct device_attribute;
struct mem_cgroup;
struct zram;

#ifdef CONFIG_OPLUS_HYBRIDSWAP
int hybridswap_pre_init(void);
void hybridswap_exit(void);
int hybridswap_meta_alloc(struct zram *zram, size_t num_pages);
void hybridswap_meta_free(struct zram *zram);
void hybridswap_track(struct zram *zram, u32 index, struct mem_cgroup *memcg);
void hybridswap_untrack(struct zram *zram, u32 index);
void hybridswap_unbind(struct zram *zram);
bool hybridswap_core_enabled(void);
bool free_zram_is_ok(void);

ssize_t hybridswap_enable_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_enable_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_core_enable_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_core_enable_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_swapd_pause_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_swapd_pause_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_loop_device_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_loop_device_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_dev_life_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_dev_life_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_quota_day_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_quota_day_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_loglevel_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_loglevel_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_psi_stat_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_stat_snap_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_stored_wm_ratio_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_stored_wm_ratio_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_report_stat_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_report_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_meminfo_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_vmstat_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_zram_used_limit_mb_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_zram_used_limit_mb_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
ssize_t hybridswap_zram_increase_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t hybridswap_zram_increase_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len);
#else
static inline int hybridswap_pre_init(void) { return 0; }
static inline void hybridswap_exit(void) {}
static inline int hybridswap_meta_alloc(struct zram *zram, size_t num_pages) { return 0; }
static inline void hybridswap_meta_free(struct zram *zram) {}
static inline void hybridswap_track(struct zram *zram, u32 index, struct mem_cgroup *memcg) {}
static inline void hybridswap_untrack(struct zram *zram, u32 index) {}
static inline void hybridswap_unbind(struct zram *zram) {}
static inline bool hybridswap_core_enabled(void) { return false; }
static inline bool free_zram_is_ok(void) { return true; }
#endif

#endif /* _ZRAM_HYBRIDSWAP_H_ */
