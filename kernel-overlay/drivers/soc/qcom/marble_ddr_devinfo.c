// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P3 DDR hardware devinfo provider (/proc/devinfo/ddr & /proc/devinfo/ddr_type).
 *
 * Uses Marble 6.6 native hardware sources (no cmdline hacks):
 * - DDR type: /memory ddr_device_type via of_fdt_get_ddrtype()
 * - Manufacturer (JEDEC MR5): QCOM SMEM item 603 (SMEM_DDR_DETAILS)
 * - Physical DRAM size: sum of /memory DT reg resources (works as =m)
 */
#include <linux/marble_devinfo.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/soc/qcom/smem.h>
#include <soc/qcom/of_common.h>

#define SMEM_DDR_DETAILS	603

struct marble_ddr_smem_hdr {
	u8 manufacturer_id;
	u8 device_type;
};

static char ddr_ver[16] = "unknown";
static char ddr_mfg[64] = "Unknown|NA|0G";
static struct proc_dir_entry *ddr_entry;
static struct proc_dir_entry *ddr_type_entry;

static const char *ddr_type_str(int dtype)
{
	switch (dtype) {
	case 6:
	case 7:
		return "DDR4";
	case 8:
	case 9:
		return "DDR5";
	default:
		return "unknown";
	}
}

static const char *ddr_vendor_str(u8 mr5)
{
	switch (mr5) {
	case 0x01:
		return "Samsung";
	case 0x06:
		return "Hynix";
	case 0xFF:
		return "Micron";
	case 0x13:
		return "Cxmt";
	case 0x1A:
		return "Cxsh";
	default:
		return "Unknown";
	}
}

static u64 marble_ddr_size_gb(void)
{
	struct device_node *np;
	u64 total = 0;

	for_each_node_by_type(np, "memory") {
		struct resource r;
		int idx = 0;

		while (of_address_to_resource(np, idx++, &r) == 0)
			total += resource_size(&r);
	}
	if (!total)
		return 0;
	return DIV_ROUND_UP_ULL(total, SZ_1G);
}

static int ddr_show(struct seq_file *m, void *unused)
{
	marble_devinfo_print(m, ddr_ver, ddr_mfg, NULL);
	return 0;
}

static int ddr_type_show(struct seq_file *m, void *unused)
{
	marble_devinfo_print(m, ddr_ver, NULL, NULL);
	return 0;
}

static int __init marble_ddr_devinfo_init(void)
{
	const struct marble_ddr_smem_hdr *hdr;
	size_t smem_size = 0;
	const char *vendor = "Unknown";
	int dtype;
	u64 gb;

	dtype = of_fdt_get_ddrtype();
	hdr = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_DDR_DETAILS, &smem_size);
	if (!IS_ERR_OR_NULL(hdr) && smem_size >= sizeof(*hdr)) {
		vendor = ddr_vendor_str(hdr->manufacturer_id);
		if (dtype < 0)
			dtype = hdr->device_type;
	}
	strscpy(ddr_ver, ddr_type_str(dtype), sizeof(ddr_ver));
	gb = marble_ddr_size_gb();
	scnprintf(ddr_mfg, sizeof(ddr_mfg), "%s|NA|%lluG", vendor, gb);

	ddr_entry = marble_devinfo_register(MARBLE_DEVINFO_DDR, ddr_show, NULL);
	ddr_type_entry = marble_devinfo_register(MARBLE_DEVINFO_DDR_TYPE, ddr_type_show, NULL);
	return 0;
}

static void __exit marble_ddr_devinfo_exit(void)
{
	marble_devinfo_unregister(ddr_type_entry);
	marble_devinfo_unregister(ddr_entry);
	ddr_type_entry = NULL;
	ddr_entry = NULL;
}

module_init(marble_ddr_devinfo_init);
module_exit(marble_ddr_devinfo_exit);
MODULE_SOFTDEP("pre: smem");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Marble ColorOS /proc/devinfo/{ddr,ddr_type} provider");
