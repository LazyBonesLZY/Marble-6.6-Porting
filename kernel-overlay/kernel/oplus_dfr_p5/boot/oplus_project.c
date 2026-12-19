// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 * OPlus project info module for Marble (SM7475, Linux 6.6).
 */
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>
#include <linux/types.h>

#include "boot_mode.h"
#include "oplus_project.h"

#define SMEM_PROJECT	135

#define PROJECT_VERSION		0x1
#define PCB_VERSION		0x2
#define RF_INFO			0x3
#define MODEM_TYPE		0x4
#define OPLUS_BOOTMODE		0x5
#define OCP_NUMBER		0x8
#define SERIAL_NUMBER		0x9
#define ENG_VERSION		0xA
#define CONFIDENTIAL_STATUS	0xB
#define CDT_INTEGRITY		0xC
#define OPLUS_FEATURE		0xD
#define OPERATOR_NAME		0xE
#define PROJECT_PLATFORM	0x10
#define PROJECT_HW_VERSION	0x11
#define PROJECT_HW_REGION	0x12

static ProjectInfoOCDT g_project_cache;
static bool g_has_smem;
static bool g_cdt_integrity;
static struct proc_dir_entry *g_oplus_info;

static const struct pcb_match pcb_str[] = {
	{ .version = PRE_T0, .str = "PRE_T0" },
	{ .version = PRE_T1, .str = "PRE_T1" },
	{ .version = EVB1, .str = "EVB1" },
	{ .version = EVB2, .str = "EVB2" },
	{ .version = EVB3, .str = "EVB3" },
	{ .version = EVB4, .str = "EVB4" },
	{ .version = EVB5, .str = "EVB5" },
	{ .version = EVB6, .str = "EVB6" },
	{ .version = T0, .str = "T0" },
	{ .version = T1, .str = "T1" },
	{ .version = T2, .str = "T2" },
	{ .version = T3, .str = "T3" },
	{ .version = T4, .str = "T4" },
	{ .version = T5, .str = "T5" },
	{ .version = T6, .str = "T6" },
	{ .version = EVT1, .str = "EVT1" },
	{ .version = EVT2, .str = "EVT2" },
	{ .version = EVT3, .str = "EVT3" },
	{ .version = EVT4, .str = "EVT4" },
	{ .version = EVT5, .str = "EVT5" },
	{ .version = EVT6, .str = "EVT6" },
	{ .version = DVT1, .str = "DVT1" },
	{ .version = DVT2, .str = "DVT2" },
	{ .version = DVT3, .str = "DVT3" },
	{ .version = DVT4, .str = "DVT4" },
	{ .version = DVT5, .str = "DVT5" },
	{ .version = DVT6, .str = "DVT6" },
	{ .version = PVT1, .str = "PVT1" },
	{ .version = PVT2, .str = "PVT2" },
	{ .version = PVT3, .str = "PVT3" },
	{ .version = PVT4, .str = "PVT4" },
	{ .version = PVT5, .str = "PVT5" },
	{ .version = PVT6, .str = "PVT6" },
	{ .version = MP1, .str = "MP1" },
	{ .version = MP2, .str = "MP2" },
	{ .version = MP3, .str = "MP3" },
	{ .version = MP4, .str = "MP4" },
	{ .version = MP5, .str = "MP5" },
	{ .version = MP6, .str = "MP6" },
};

static const char *lookup_pcb_name(unsigned int version)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(pcb_str); i++) {
		if ((unsigned int)pcb_str[i].version == version)
			return pcb_str[i].str;
	}
	return "UNKNOWN";
}

static unsigned int parse_hw_version_pcb(const char *hwv)
{
	unsigned int major = 0;

	if (!hwv || !hwv[0])
		return MP1;

	/* Xiaomi androidboot.hwversion is typically "<major>.<minor>.<rev>" */
	if (sscanf(hwv, "%u", &major) == 1 && major > 0 && major < PCB_MAX)
		return major;

	return MP1;
}

static unsigned char parse_hw_region_operator(const char *hwc)
{
	if (!hwc || !hwc[0])
		return 0;
	if (strcasecmp(hwc, "CN") == 0)
		return 1;
	if (strcasecmp(hwc, "GL") == 0 || strcasecmp(hwc, "GLOBAL") == 0)
		return 2;
	if (strcasecmp(hwc, "IN") == 0 || strcasecmp(hwc, "INDIA") == 0)
		return 3;
	return 0;
}

static void init_project_version(void)
{
	unsigned int parsed_proj = 0;

	memset(&g_project_cache, 0, sizeof(g_project_cache));
	g_has_smem = false;

#if IS_ENABLED(CONFIG_QCOM_SMEM)
	{
		size_t smem_size = 0;
		void *smem_addr = qcom_smem_get(QCOM_SMEM_HOST_ANY,
						SMEM_PROJECT, &smem_size);

		if (!IS_ERR_OR_NULL(smem_addr) &&
		    smem_size >= offsetof(ProjectInfoOCDT, nDataMidPlat)) {
			size_t copy_len = min(smem_size,
					      sizeof(g_project_cache));
			ProjectInfoOCDT tmp;

			memset(&tmp, 0, sizeof(tmp));
			memcpy(&tmp, smem_addr, copy_len);

			if ((tmp.Version == OCDT_VERSION_1_0 ||
			     tmp.Version == OCDT_VERSION_2_0) &&
			    tmp.nDataBCDT.ProjectNo != 0) {
				g_project_cache = tmp;
				g_has_smem = true;
				pr_info("oplus_project: loaded SMEM OCDT v%u proj=%u PCB=%s\n",
					g_project_cache.Version,
					g_project_cache.nDataBCDT.ProjectNo,
					lookup_pcb_name(g_project_cache.nDataSCDT.PCB));
				return;
			}
			pr_info("oplus_project: SMEM item %d size=%zu not valid OPlus OCDT (ver=%u), using Marble defaults\n",
				SMEM_PROJECT, smem_size, tmp.Version);
		} else {
			pr_info("oplus_project: SMEM item %d unavailable (err=%ld size=%zu), using Marble defaults\n",
				SMEM_PROJECT,
				IS_ERR(smem_addr) ? PTR_ERR(smem_addr) : 0L,
				smem_size);
		}
	}
#endif

	/* Populate safe Marble (SM7475) fallback metadata from cmdline */
	if (prj_name[0] && kstrtouint(prj_name, 0, &parsed_proj) == 0)
		g_project_cache.nDataBCDT.ProjectNo = parsed_proj;

	g_project_cache.nDataSCDT.PCB = parse_hw_version_pcb(hw_version);
	g_project_cache.nDataSCDT.Operator =
		parse_hw_region_operator(hw_region);
	g_project_cache.nDataSCDT.OplusBootMode = get_boot_mode();
	g_project_cache.nDataECDT.Version = OEM_RELEASE;
	g_project_cache.nDataECDT.Is_confidential = 0;

	pr_info("oplus_project: fallback prj=%s platform=%s pcb=%u(%s) hwc=%s operator=%u\n",
		prj_name[0] ? prj_name : OPLUS_DEFAULT_PRJNAME,
		OPLUS_DEFAULT_PLATFORM,
		g_project_cache.nDataSCDT.PCB,
		lookup_pcb_name(g_project_cache.nDataSCDT.PCB),
		hw_region[0] ? hw_region : "unknown",
		g_project_cache.nDataSCDT.Operator);
}

unsigned int get_cdt_version(void)
{
	return g_has_smem ? g_project_cache.Version : 0;
}
EXPORT_SYMBOL_GPL(get_cdt_version);

unsigned int is_new_cdt(void)
{
	return get_cdt_version() == OCDT_VERSION_1_0 ? 1 : 0;
}
EXPORT_SYMBOL_GPL(is_new_cdt);

unsigned int get_project(void)
{
	return g_project_cache.nDataBCDT.ProjectNo;
}
EXPORT_SYMBOL_GPL(get_project);

unsigned int is_project(int project)
{
	if (project < 0)
		return 0;
	return get_project() == (unsigned int)project ? 1 : 0;
}
EXPORT_SYMBOL_GPL(is_project);

unsigned int get_PCB_Version(void)
{
	return g_project_cache.nDataSCDT.PCB;
}
EXPORT_SYMBOL_GPL(get_PCB_Version);

unsigned int get_Oplus_Boot_Mode(void)
{
	return g_project_cache.nDataSCDT.OplusBootMode;
}
EXPORT_SYMBOL_GPL(get_Oplus_Boot_Mode);

int32_t get_Modem_Version(void)
{
	return (int32_t)g_project_cache.nDataSCDT.RF;
}
EXPORT_SYMBOL_GPL(get_Modem_Version);

int32_t get_Operator_Version(void)
{
	return (int32_t)g_project_cache.nDataSCDT.Operator;
}
EXPORT_SYMBOL_GPL(get_Operator_Version);

unsigned int get_dtsiNo(void)
{
	return (g_has_smem && is_new_cdt()) ?
		g_project_cache.nDataBCDT.DtsiNo : 0;
}
EXPORT_SYMBOL_GPL(get_dtsiNo);

unsigned int get_audio(void)
{
	return (g_has_smem && is_new_cdt()) ?
		g_project_cache.nDataBCDT.AudioIdx : 0;
}
EXPORT_SYMBOL_GPL(get_audio);

int rpmb_is_enable(void)
{
	/* Do not touch hardcoded foreign SoC QFPROM physical addresses. */
	return 0;
}
EXPORT_SYMBOL_GPL(rpmb_is_enable);

unsigned int get_eng_version(void)
{
	return g_project_cache.nDataECDT.Version;
}
EXPORT_SYMBOL_GPL(get_eng_version);

bool oplus_daily_build(void)
{
	unsigned int eng_version;
	bool daily = false;

	if (strstr(build_variant, "userdebug") ||
	    strstr(build_variant, "eng"))
		daily = true;

	eng_version = get_eng_version();
	if (eng_version == ALL_NET_CMCC_TEST ||
	    eng_version == ALL_NET_CMCC_FIELD ||
	    eng_version == ALL_NET_CU_TEST ||
	    eng_version == ALL_NET_CU_FIELD ||
	    eng_version == ALL_NET_CT_TEST ||
	    eng_version == ALL_NET_CT_FIELD)
		daily = false;

	return daily;
}
EXPORT_SYMBOL_GPL(oplus_daily_build);

bool is_confidential(void)
{
	return g_has_smem ? (g_project_cache.nDataECDT.Is_confidential != 0) :
			    false;
}
EXPORT_SYMBOL_GPL(is_confidential);

bool oplus_is_confidential(void)
{
	return is_confidential();
}
EXPORT_SYMBOL_GPL(oplus_is_confidential);

unsigned char get_oplus_feature(OplusBoardFeatureMask feature_num)
{
	if (!g_has_smem || !is_new_cdt())
		return 0;
	if ((unsigned int)feature_num >= FEATURE_COUNT)
		return 0;
	return g_project_cache.nDataBCDT.Feature[feature_num];
}
EXPORT_SYMBOL_GPL(get_oplus_feature);

unsigned char get_brand_name(void)
{
	unsigned char brand = get_oplus_feature(OPLUS_BOARD_FEATURE_BRAND_FLAG);

	if (brand < OPLUS_BRAND_OPPO || brand > OPLUS_BRAND_REALME)
		return 0;
	return brand;
}
EXPORT_SYMBOL_GPL(get_brand_name);

unsigned int get_serialID(void)
{
	unsigned int serial_id = 0xFFFFFFFFU;

	if (serial_no[0])
		(void)kstrtouint(serial_no, 16, &serial_id);
	return serial_id;
}
EXPORT_SYMBOL_GPL(get_serialID);

static void dump_ocp_info(struct seq_file *s)
{
	seq_printf(s, "ocp: %u 0x%x %u 0x%x %u %u\n",
		   g_project_cache.nDataSCDT.PmicOcp[0],
		   g_project_cache.nDataSCDT.PmicOcp[1],
		   g_project_cache.nDataSCDT.PmicOcp[2],
		   g_project_cache.nDataSCDT.PmicOcp[3],
		   g_project_cache.nDataSCDT.PmicOcp[4],
		   g_project_cache.nDataSCDT.PmicOcp[5]);
}

static void dump_oplus_feature(struct seq_file *s)
{
	int i;

	for (i = 0; i < FEATURE_COUNT; i++)
		seq_printf(s, "%u\t", g_project_cache.nDataBCDT.Feature[i]);
	seq_puts(s, "\n");
}

static int project_read_func(struct seq_file *s, void *v)
{
	uintptr_t id = (uintptr_t)s->private;
	unsigned int proj;

	switch (id) {
	case PROJECT_VERSION:
		proj = get_project();
		if (proj > 0x20000U)
			seq_printf(s, "%X\n", proj);
		else if (proj > 0)
			seq_printf(s, "%u\n", proj);
		else
			seq_printf(s, "%s\n",
				   prj_name[0] ? prj_name :
						 OPLUS_DEFAULT_PRJNAME);
		break;
	case PCB_VERSION:
		seq_printf(s, "%u\n", get_PCB_Version());
		break;
	case OPLUS_BOOTMODE:
		seq_printf(s, "%u\n", get_Oplus_Boot_Mode());
		break;
	case MODEM_TYPE:
	case RF_INFO:
		seq_printf(s, "%d\n", get_Modem_Version());
		break;
	case OCP_NUMBER:
		dump_ocp_info(s);
		break;
	case SERIAL_NUMBER:
		seq_printf(s, "0x%x\n", get_serialID());
		break;
	case ENG_VERSION:
		seq_printf(s, "%u\n", get_eng_version());
		break;
	case CONFIDENTIAL_STATUS:
		seq_printf(s, "%d\n", is_confidential() ? 1 : 0);
		break;
	case CDT_INTEGRITY:
		seq_printf(s, "%d\n", g_cdt_integrity ? 1 : 0);
		break;
	case OPLUS_FEATURE:
		dump_oplus_feature(s);
		break;
	case OPERATOR_NAME:
		seq_printf(s, "%d\n", get_Operator_Version());
		break;
	case PROJECT_PLATFORM:
		seq_printf(s, "%s\n", OPLUS_DEFAULT_PLATFORM);
		break;
	case PROJECT_HW_VERSION:
		seq_printf(s, "%s\n", hw_version[0] ? hw_version : "unknown");
		break;
	case PROJECT_HW_REGION:
		seq_printf(s, "%s\n", hw_region[0] ? hw_region : "unknown");
		break;
	default:
		seq_puts(s, "not support\n");
		break;
	}

	return 0;
}

static int projects_open(struct inode *inode, struct file *file)
{
	return single_open(file, project_read_func, pde_data(inode));
}

static const struct proc_ops project_info_fops = {
	.proc_open	= projects_open,
	.proc_read	= seq_read,
	.proc_release	= single_release,
	.proc_lseek	= seq_lseek,
};

struct oplus_proc_entry_spec {
	const char *name;
	uintptr_t id;
};

static const struct oplus_proc_entry_spec oplus_version_entries[] = {
	{ "prjName",		PROJECT_VERSION },
	{ "pcbVersion",		PCB_VERSION },
	{ "oplusBootmode",	OPLUS_BOOTMODE },
	{ "RFType",		RF_INFO },
	{ "modemType",		MODEM_TYPE },
	{ "operatorName",	OPERATOR_NAME },
	{ "ocp",		OCP_NUMBER },
	{ "serialID",		SERIAL_NUMBER },
	{ "engVersion",		ENG_VERSION },
	{ "isConfidential",	CONFIDENTIAL_STATUS },
	{ "cdt",		CDT_INTEGRITY },
	{ "feature",		OPLUS_FEATURE },
	{ "platform",		PROJECT_PLATFORM },
	{ "hwVersion",		PROJECT_HW_VERSION },
	{ "hwc",		PROJECT_HW_REGION },
};

static int __init oplus_project_init(void)
{
	size_t i;
	int ret;

	ret = oplus_cmdline_init();
	if (ret)
		return ret;

	ret = oplus_boot_mode_init();
	if (ret) {
		oplus_cmdline_exit();
		return ret;
	}

	init_project_version();

	if (cdt[0] == '1')
		g_cdt_integrity = true;
	else if (cdt[0] == '0')
		g_cdt_integrity = false;
	else
		g_cdt_integrity = g_has_smem;

	g_oplus_info = proc_mkdir("oplusVersion", NULL);
	if (!g_oplus_info) {
		ret = -ENOMEM;
		goto err_boot_mode;
	}

	for (i = 0; i < ARRAY_SIZE(oplus_version_entries); i++) {
		if (!proc_create_data(oplus_version_entries[i].name, 0444,
				      g_oplus_info, &project_info_fops,
				      (void *)oplus_version_entries[i].id)) {
			ret = -ENOMEM;
			goto err_proc;
		}
	}

	return 0;

err_proc:
	proc_remove(g_oplus_info);
	g_oplus_info = NULL;
err_boot_mode:
	oplus_boot_mode_exit();
	oplus_cmdline_exit();
	return ret;
}

static void __exit oplus_project_exit(void)
{
	proc_remove(g_oplus_info);
	g_oplus_info = NULL;
	oplus_boot_mode_exit();
	oplus_cmdline_exit();
}

module_init(oplus_project_init);
module_exit(oplus_project_exit);

MODULE_SOFTDEP("pre: smem");
MODULE_DESCRIPTION("OPlus project info, cmdline parser and boot mode");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("OPlus / Marble Linux 6.6 port");
