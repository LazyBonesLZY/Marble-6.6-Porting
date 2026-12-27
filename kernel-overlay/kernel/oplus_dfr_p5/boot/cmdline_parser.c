// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 * Consolidated cmdline parser for Marble (Linux 6.6).
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "oplus_project.h"

char startup_mode[MAX_CMDLINE_PARAM_LEN];
char bootmode[MAX_CMDLINE_PARAM_LEN];
char serial_no[MAX_CMDLINE_PARAM_LEN];
char verified_bootstate[MAX_CMDLINE_PARAM_LEN];
char prj_name[MAX_CMDLINE_PARAM_LEN];
char stackup_pcb_absent_status[MAX_CMDLINE_PARAM_LEN];
char build_variant[MAX_CMDLINE_PARAM_LEN];
char cdt[MAX_CMDLINE_PARAM_LEN];
char charger_present[MAX_CMDLINE_PARAM_LEN];
char oplus_ftm_mode[MAX_CMDLINE_PARAM_LEN];
char saupwk_enable[MAX_CMDLINE_PARAM_LEN];
char hw_version[MAX_CMDLINE_PARAM_LEN];
char hw_region[MAX_CMDLINE_PARAM_LEN];
int sku;
int md_buffersize;
char *bootargs_ptr;

EXPORT_SYMBOL_GPL(startup_mode);
EXPORT_SYMBOL_GPL(bootmode);
EXPORT_SYMBOL_GPL(serial_no);
EXPORT_SYMBOL_GPL(verified_bootstate);
EXPORT_SYMBOL_GPL(prj_name);
EXPORT_SYMBOL_GPL(stackup_pcb_absent_status);
EXPORT_SYMBOL_GPL(build_variant);
EXPORT_SYMBOL_GPL(cdt);
EXPORT_SYMBOL_GPL(charger_present);
EXPORT_SYMBOL_GPL(oplus_ftm_mode);
EXPORT_SYMBOL_GPL(saupwk_enable);
EXPORT_SYMBOL_GPL(hw_version);
EXPORT_SYMBOL_GPL(hw_region);
EXPORT_SYMBOL_GPL(sku);
EXPORT_SYMBOL_GPL(md_buffersize);
EXPORT_SYMBOL_GPL(bootargs_ptr);

module_param_string(startupmode, startup_mode, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(startupmode, "oplusboot.startupmode=<startupmode>");

module_param_string(mode, bootmode, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(mode, "oplusboot.mode=<mode>");

module_param_string(serialno, serial_no, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(serialno, "oplusboot.serialno=<serialno>");

module_param_string(verifiedbootstate, verified_bootstate,
		    MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(verifiedbootstate,
		 "oplusboot.verifiedbootstate=<verifiedbootstate>");

module_param_string(prjname, prj_name, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(prjname, "oplusboot.prjname=<prjname>");

module_param_string(stackup_pcb_absent, stackup_pcb_absent_status,
		    MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(stackup_pcb_absent,
		 "oplusboot.stackup_pcb_absent=<status>");

module_param_string(buildvariant, build_variant, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(buildvariant, "buildvariant=<buildvariant>");

module_param_string(cdt_integrity, cdt, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(cdt_integrity, "cdt_integrity=<0|1>");

module_param_string(oplus_charger_present, charger_present,
		    MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(oplus_charger_present, "oplus_charger_present=<0|1>");

module_param_string(oplus_ftm_mode, oplus_ftm_mode, MAX_CMDLINE_PARAM_LEN,
		    0444);
MODULE_PARM_DESC(oplus_ftm_mode, "oplus_ftm_mode=<mode>");

module_param_string(saupwk_en, saupwk_enable, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(saupwk_en, "saupwk.en=<en>");

module_param_string(hwversion, hw_version, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(hwversion, "androidboot.hwversion=<version>");

module_param_string(hwc, hw_region, MAX_CMDLINE_PARAM_LEN, 0444);
MODULE_PARM_DESC(hwc, "androidboot.hwc=<region>");

module_param(sku, int, 0444);
MODULE_PARM_DESC(sku, "oplusboot.sku=<sku>");

module_param(md_buffersize, int, 0444);
MODULE_PARM_DESC(md_buffersize, "oplusboot.md_buffersize=<size>");

static bool cmdline_is_sep(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static bool cmdline_find_value(const char *cmdline, const char *key,
			       char *out, size_t out_len)
{
	size_t key_len;
	const char *p;

	if (!cmdline || !key || !out || out_len < 2)
		return false;

	key_len = strlen(key);
	p = cmdline;
	while ((p = strstr(p, key)) != NULL) {
		if ((p == cmdline || cmdline_is_sep(p[-1])) &&
		    p[key_len] == '=') {
			const char *val = p + key_len + 1;
			size_t i = 0;

			while (val[i] && !cmdline_is_sep(val[i]) &&
			       i + 1 < out_len) {
				out[i] = val[i];
				i++;
			}
			out[i] = '\0';
			return i > 0;
		}
		p += key_len;
	}

	return false;
}

static void cmdline_fill_str(const char *cmdline, const char *key1,
			     const char *key2, char *dst, size_t dst_len)
{
	if (dst[0] != '\0')
		return;

	if (cmdline_find_value(cmdline, key1, dst, dst_len))
		return;

	if (key2)
		cmdline_find_value(cmdline, key2, dst, dst_len);
}

static void cmdline_fill_int(const char *cmdline, const char *key1,
			     const char *key2, int *dst)
{
	char tmp[32];
	int val;

	if (*dst != 0)
		return;

	if (!cmdline_find_value(cmdline, key1, tmp, sizeof(tmp)) &&
	    (!key2 || !cmdline_find_value(cmdline, key2, tmp, sizeof(tmp))))
		return;

	if (kstrtoint(tmp, 0, &val) == 0)
		*dst = val;
}

bool check_ftmaging_from_bootargs(void)
{
	if (oplus_ftm_mode[0] && strcmp(oplus_ftm_mode, "ftmaging") == 0)
		return true;

	if (bootargs_ptr && strstr(bootargs_ptr, "oplus_ftm_mode=ftmaging"))
		return true;

	return false;
}
EXPORT_SYMBOL_GPL(check_ftmaging_from_bootargs);

int oplus_cmdline_init(void)
{
	struct device_node *of_chosen;
	const char *raw_bootargs = NULL;

	of_chosen = of_find_node_by_path("/chosen");
	if (!of_chosen)
		of_chosen = of_find_node_by_path("/chosen@0");

	if (of_chosen) {
		if (of_property_read_string(of_chosen, "bootargs",
					    &raw_bootargs) == 0 &&
		    raw_bootargs) {
			bootargs_ptr = kstrdup(raw_bootargs, GFP_KERNEL);
			if (!bootargs_ptr) {
				of_node_put(of_chosen);
				return -ENOMEM;
			}
		}
		of_node_put(of_chosen);
	}

	if (bootargs_ptr) {
		cmdline_fill_str(bootargs_ptr, "oplusboot.startupmode",
				 "androidboot.startupmode",
				 startup_mode, sizeof(startup_mode));
		cmdline_fill_str(bootargs_ptr, "oplusboot.mode",
				 "androidboot.mode",
				 bootmode, sizeof(bootmode));
		cmdline_fill_str(bootargs_ptr, "oplusboot.serialno",
				 "androidboot.serialno",
				 serial_no, sizeof(serial_no));
		cmdline_fill_str(bootargs_ptr, "oplusboot.verifiedbootstate",
				 "androidboot.verifiedbootstate",
				 verified_bootstate,
				 sizeof(verified_bootstate));
		cmdline_fill_str(bootargs_ptr, "oplusboot.prjname",
				 "androidboot.prjname",
				 prj_name, sizeof(prj_name));
		cmdline_fill_str(bootargs_ptr, "oplusboot.stackup_pcb_absent",
				 NULL, stackup_pcb_absent_status,
				 sizeof(stackup_pcb_absent_status));
		cmdline_fill_str(bootargs_ptr, "buildvariant",
				 "androidboot.buildvariant",
				 build_variant, sizeof(build_variant));
		cmdline_fill_str(bootargs_ptr, "cdt_integrity",
				 "cdt_intergrity", cdt, sizeof(cdt));
		cmdline_fill_str(bootargs_ptr, "oplus_charger_present",
				 "androidboot.charger_present",
				 charger_present, sizeof(charger_present));
		cmdline_fill_str(bootargs_ptr, "oplus_ftm_mode",
				 "androidboot.ftm_mode",
				 oplus_ftm_mode, sizeof(oplus_ftm_mode));
		cmdline_fill_str(bootargs_ptr, "saupwk.en", NULL,
				 saupwk_enable, sizeof(saupwk_enable));
		cmdline_fill_str(bootargs_ptr, "androidboot.hwversion", NULL,
				 hw_version, sizeof(hw_version));
		cmdline_fill_str(bootargs_ptr, "androidboot.hwc", NULL,
				 hw_region, sizeof(hw_region));
		cmdline_fill_int(bootargs_ptr, "oplusboot.sku",
				 "androidboot.sku", &sku);
		cmdline_fill_int(bootargs_ptr, "oplusboot.md_buffersize",
				 NULL, &md_buffersize);
	}

	/* Safe Marble defaults when cmdline keys are absent */
	if (bootmode[0] == '\0')
		strscpy(bootmode, "normal", sizeof(bootmode));
	if (verified_bootstate[0] == '\0' ||
	    strcmp(verified_bootstate, "orange") == 0)
		strscpy(verified_bootstate, "green", sizeof(verified_bootstate));
	if (prj_name[0] == '\0')
		strscpy(prj_name, OPLUS_DEFAULT_PRJNAME, sizeof(prj_name));
	if (build_variant[0] == '\0')
		strscpy(build_variant, "user", sizeof(build_variant));

	return 0;
}

void oplus_cmdline_exit(void)
{
	kfree(bootargs_ptr);
	bootargs_ptr = NULL;
}
