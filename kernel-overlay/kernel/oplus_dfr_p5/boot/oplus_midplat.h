/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2024-2025 Oplus. All rights reserved.
 */
#ifndef __OPLUS_MID_PLAT_EXPORT_H__
#define __OPLUS_MID_PLAT_EXPORT_H__

#include <linux/types.h>

#define OPLUS_OMPDT_DATA_SIZE_MAX (OPLUS_FEATURE_MIDPLAT_MAX + 8)
#define MIDPLAT_INFO_NORMAL 0
#define MIDPLAT_INFO_CRC_ERR 0xFFFFFFFFU
#define MIDPLAT_INFO_UNSUPPORTED 0xFFFFFFFEU

enum oplus_mid_plat_feature {
	OPLUS_FEATURE_SKU_SUPPORTED,
	OPLUS_FEATURE_BAROMETER_INFO,
	OPLUS_FEATURE_MIDPLAT_MAX,
};

struct oplus_mid_plat_image_info {
	u32 nMagic;
	u32 nVersion;
	u32 nEncryption_offset;
	u32 nEncryption_len;
	u32 data_len;
	u32 nCrc;
	u8 infoMidPlat[OPLUS_OMPDT_DATA_SIZE_MAX];
};

typedef struct oplus_mid_plat_image_info ImageInfoMidPlat;

#endif /* __OPLUS_MID_PLAT_EXPORT_H__ */
