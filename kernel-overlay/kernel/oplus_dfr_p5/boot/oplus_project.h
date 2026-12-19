/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#ifndef _OPLUS_PROJECT_H_
#define _OPLUS_PROJECT_H_

#include <linux/types.h>
#include "oplus_project_data_ocdt.h"

#define MAX_CMDLINE_PARAM_LEN	128
#define OPLUS_DEFAULT_PRJNAME	"marble"
#define OPLUS_DEFAULT_PLATFORM	"SM7475"

struct pcb_match {
	enum PCB_VERSION version;
	const char *str;
};

/* Exported cmdline values (shared across merged TUs and external modules) */
extern char startup_mode[MAX_CMDLINE_PARAM_LEN];
extern char bootmode[MAX_CMDLINE_PARAM_LEN];
extern char serial_no[MAX_CMDLINE_PARAM_LEN];
extern char verified_bootstate[MAX_CMDLINE_PARAM_LEN];
extern char prj_name[MAX_CMDLINE_PARAM_LEN];
extern char stackup_pcb_absent_status[MAX_CMDLINE_PARAM_LEN];
extern char build_variant[MAX_CMDLINE_PARAM_LEN];
extern char cdt[MAX_CMDLINE_PARAM_LEN];
extern char charger_present[MAX_CMDLINE_PARAM_LEN];
extern char oplus_ftm_mode[MAX_CMDLINE_PARAM_LEN];
extern char saupwk_enable[MAX_CMDLINE_PARAM_LEN];
extern char hw_version[MAX_CMDLINE_PARAM_LEN];
extern char hw_region[MAX_CMDLINE_PARAM_LEN];
extern int sku;
extern int md_buffersize;
extern char *bootargs_ptr;

bool check_ftmaging_from_bootargs(void);

/* Exported project info getters */
unsigned int get_cdt_version(void);
unsigned int get_eng_version(void);
unsigned int is_new_cdt(void);
unsigned int get_serialID(void);
unsigned int get_project(void);
unsigned int is_project(int project);
unsigned int get_Oplus_Boot_Mode(void);
unsigned int get_PCB_Version(void);
unsigned int get_audio(void);
unsigned int get_dtsiNo(void);
unsigned char get_oplus_feature(OplusBoardFeatureMask feature_num);
unsigned char get_brand_name(void);
int32_t get_Modem_Version(void);
int32_t get_Operator_Version(void);
int rpmb_is_enable(void);
bool is_confidential(void);
bool oplus_is_confidential(void);
bool oplus_daily_build(void);

/* Internal init/exit helpers for merged oplus_bsp_boot_projectinfo module */
int oplus_cmdline_init(void);
void oplus_cmdline_exit(void);

#endif /* _OPLUS_PROJECT_H_ */
