// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus RPMh / subsystem sleep statistics exporter for Marble SM7475 (6.6.165).
 * Reads SoC sleep stats safely via of_iomap() (no request_mem_region collision
 * with qcom_stats.ko, no get_drvdata() dependency) and subsystem master stats
 * via qcom_smem_get() with strict size checks. Gracefully reports "unsupported".
 */
#define pr_fmt(fmt) "oplus_rpmh_statics: " fmt

#include <asm/arch_timer.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#define STAT_TYPE_OFFSET	0x0
#define COUNT_OFFSET		0x4
#define LAST_ENTERED_AT_OFFSET	0x8
#define LAST_EXITED_AT_OFFSET	0x10
#define ACCUMULATED_OFFSET	0x18
#define MSM_ARCH_TIMER_FREQ	19200000ULL

struct rpmh_sleep_stats {
	u32 stat_type;
	u32 count;
	u64 last_entered_at;
	u64 last_exited_at;
	u64 accumulated;
};

struct rpmh_subsys_item {
	const char *name;
	u32 smem_item;
	u32 pid;
};

struct rpmh_cfg {
	size_t stats_offset;
	size_t num_records;
};

static const struct rpmh_cfg rpmh_cfg_v1 = {
	.stats_offset = 0x48,
	.num_records = 3,
};

static const struct rpmh_cfg rpmh_cfg_sdm845 = {
	.stats_offset = 0x48,
	.num_records = 2,
};

static const struct of_device_id rpmh_match_table[] = {
	{ .compatible = "qcom,rpmh-stats", .data = &rpmh_cfg_v1 },
	{ .compatible = "qcom,rpmh-stats-v2", .data = &rpmh_cfg_v1 },
	{ .compatible = "qcom,rpmh-stats-v3", .data = &rpmh_cfg_v1 },
	{ .compatible = "qcom,rpmh-stats-v4", .data = &rpmh_cfg_v1 },
	{ .compatible = "qcom,sdm845-rpmh-stats", .data = &rpmh_cfg_sdm845 },
	{ }
};

static const struct rpmh_subsys_item subsys_items[] = {
	{ "modem", 605, 1 },
	{ "wpss", 605, 13 },
	{ "adsp", 606, 2 },
	{ "cdsp", 607, 5 },
	{ "slpi", 608, 3 },
	{ "gpu", 609, 0 },
	{ "display", 610, 0 },
	{ "adsp_island", 613, 2 },
	{ "slpi_island", 613, 3 },
	{ "apss", 631, QCOM_SMEM_HOST_ANY },
};

static void __iomem *rpmh_base;
static resource_size_t rpmh_res_size;
static const struct rpmh_cfg *active_cfg;
static struct kobject *soc_sleep_kobj;
static struct kobject *master_stats_kobj;

static u64 ticks_to_ms(u64 counter)
{
	return div64_u64(counter, MSM_ARCH_TIMER_FREQ / MSEC_PER_SEC);
}

static ssize_t oplus_rpmh_stats_show(struct kobject *kobj,
				     struct kobj_attribute *attr, char *buf)
{
	size_t i, pos = 0;

	if (!rpmh_base || !active_cfg)
		return sysfs_emit(buf, "unsupported\n");

	for (i = 0; i < active_cfg->num_records; i++) {
		size_t off = active_cfg->stats_offset + i * sizeof(struct rpmh_sleep_stats);
		void __iomem *reg;
		u32 count;
		u64 accum;

		if (rpmh_res_size && off + sizeof(struct rpmh_sleep_stats) > rpmh_res_size)
			break;
		reg = rpmh_base + off;
		count = le32_to_cpu(readl_relaxed(reg + COUNT_OFFSET));
		accum = ticks_to_ms(le64_to_cpu(readq(reg + ACCUMULATED_OFFSET)));

		if (i == 0)
			pos += sysfs_emit_at(buf, pos, "vlow:%x:%llx\n", count, accum);
		else if (i == 1)
			pos += sysfs_emit_at(buf, pos, "vmin:%x:%llx\n", count, accum);
	}
	return pos ? (ssize_t)pos : sysfs_emit(buf, "empty\n");
}

static ssize_t oplus_rpmh_master_stats_show(struct kobject *kobj,
					    struct kobj_attribute *attr, char *buf)
{
	size_t i, pos = 0;

	for (i = 0; i < ARRAY_SIZE(subsys_items); i++) {
		size_t sz = 0;
		const struct rpmh_sleep_stats *st;
		u64 accum;

		st = qcom_smem_get(subsys_items[i].pid, subsys_items[i].smem_item, &sz);
		if (IS_ERR_OR_NULL(st) || sz < sizeof(*st))
			continue;

		accum = st->accumulated;
		if (st->last_entered_at > st->last_exited_at)
			accum += __arch_counter_get_cntvct() - st->last_entered_at;

		pos += sysfs_emit_at(buf, pos,
				     "%s\n  Count:%u\n  Last Entered At:%llu\n"
				     "  Last Exited At:%llu\n  Accumulated Duration:%llu\n",
				     subsys_items[i].name, st->count,
				     ticks_to_ms(st->last_entered_at),
				     ticks_to_ms(st->last_exited_at),
				     ticks_to_ms(accum));
	}
	return pos ? (ssize_t)pos : sysfs_emit(buf, "unsupported\n");
}

static struct kobj_attribute ka_stat_oplus = __ATTR_RO(oplus_rpmh_stats);
static struct kobj_attribute ka_master_oplus = __ATTR_RO(oplus_rpmh_master_stats);

static int __init oplus_rpmh_statics_init(void)
{
	const struct of_device_id *match = NULL;
	struct device_node *np;
	struct resource res;
	int ret;

	np = of_find_matching_node_and_match(NULL, rpmh_match_table, &match);
	if (np) {
		if (match && match->data)
			active_cfg = match->data;
		if (!of_address_to_resource(np, 0, &res))
			rpmh_res_size = resource_size(&res);
		rpmh_base = of_iomap(np, 0);
		of_node_put(np);
		if (!rpmh_base)
			pr_info("of_iomap failed; falling back to SMEM/unsupported\n");
	} else {
		pr_info("no rpmh-stats DT node found; exporting SMEM/unsupported fallback\n");
	}

	soc_sleep_kobj = kobject_create_and_add("soc_sleep", &THIS_MODULE->mkobj.kobj);
	if (!soc_sleep_kobj) {
		ret = -ENOMEM;
		goto err_unmap;
	}
	ret = sysfs_create_file(soc_sleep_kobj, &ka_stat_oplus.attr);
	if (ret)
		goto err_soc;

	master_stats_kobj = kobject_create_and_add("rpmh_stats", &THIS_MODULE->mkobj.kobj);
	if (!master_stats_kobj) {
		ret = -ENOMEM;
		goto err_soc_file;
	}
	ret = sysfs_create_file(master_stats_kobj, &ka_master_oplus.attr);
	if (ret)
		goto err_master;

	return 0;

err_master:
	kobject_put(master_stats_kobj);
	master_stats_kobj = NULL;
err_soc_file:
	sysfs_remove_file(soc_sleep_kobj, &ka_stat_oplus.attr);
err_soc:
	kobject_put(soc_sleep_kobj);
	soc_sleep_kobj = NULL;
err_unmap:
	if (rpmh_base) {
		iounmap(rpmh_base);
		rpmh_base = NULL;
	}
	return ret;
}

static void __exit oplus_rpmh_statics_exit(void)
{
	if (master_stats_kobj) {
		sysfs_remove_file(master_stats_kobj, &ka_master_oplus.attr);
		kobject_put(master_stats_kobj);
		master_stats_kobj = NULL;
	}
	if (soc_sleep_kobj) {
		sysfs_remove_file(soc_sleep_kobj, &ka_stat_oplus.attr);
		kobject_put(soc_sleep_kobj);
		soc_sleep_kobj = NULL;
	}
	if (rpmh_base) {
		iounmap(rpmh_base);
		rpmh_base = NULL;
	}
}

module_init(oplus_rpmh_statics_init);
module_exit(oplus_rpmh_statics_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus RPMh sleep statistics exporter (Marble 6.6)");
