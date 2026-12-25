/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2017-2020 Oplus. All rights reserved.
 */
#ifndef _OPLUS_CUSTOM_H_
#define _OPLUS_CUSTOM_H_

#define D_OPLUS_CUST_PART_MAGIC_NUM		0x6F70706F
#define D_OPLUS_CUST_PART_CONFIG_MAGIC_NUM	0x636F6E66

#define PROJECT_BUF_SIZE	64
#define SENSOR_BUF_SIZE		256
#define DOWNLOADTIME_BUF_SIZE	256
#define OPLUSCAMERA_BUF_SIZE	25600

#define RPMB_ENABLE_MAGIC		0x9621
#define RPMB_KEY_PROVISIONED		0x594553
#define RPMB_KEY_NOT_PROVISIONED	0x4e4f

struct oplus_cust_config_inf {
	unsigned int nmagicnum1;
	unsigned int nmagicnum2;
	unsigned int nplusbenumenabled;
	unsigned int nusbautoswitch;
	unsigned char project[PROJECT_BUF_SIZE];
	unsigned char Sensor[SENSOR_BUF_SIZE];
	unsigned char DownloadTime[DOWNLOADTIME_BUF_SIZE];
	unsigned int rpmb_enable;
	unsigned int rpmb_key_provisioned;
	/* OplusCamera[25600] omitted: unused in read-only in-memory fallback */
};

typedef struct oplus_cust_config_inf TOplusCustConfigInf;

#endif /* _OPLUS_CUSTOM_H_ */
