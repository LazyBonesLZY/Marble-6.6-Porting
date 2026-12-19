/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_OPLUS_OLC_H_
#define _MARBLE_OPLUS_OLC_H_

#include <linux/types.h>

#define LOG_KERNEL		(0x1UL)
#define LOG_SYSTEM		(0x1UL << 1)
#define LOG_MAIN		(0x1UL << 2)
#define LOG_EVENTS		(0x1UL << 3)
#define LOG_RADIO		(0x1UL << 4)
#define LOG_ANDROID		(0x1UL << 5)
#define LOG_THEIA		(0x1UL << 6)
#define LOG_ADSP		(0x1UL << 7)
#define LOG_OBRAIN		(0x1UL << 8)
#define LOG_AUDIO		(0x1UL << 9)
#define LOG_BTHCI		(0x1UL << 10)
#define LOG_SYSTRACE		(0x1UL << 11)
#define LOG_HPROF		(0x1UL << 12)
#define LOG_QUALITYPROTECT	(0x1UL << 13)
#define LOG_OTRTA		(0x1UL << 14)
#define LOG_BATTERYSTATS	(0x1UL << 15)
#define LOG_NWATCHCALL		(0x1UL << 16)
#define LOG_VIDEO		(0x1UL << 17)
#define LOG_WIFI		(0x1UL << 18)
#define LOG_TCPDUMP		(0x1UL << 19)
#define LOG_MODEM		(0x1UL << 20)
#define LOG_WIFIMINIDUMP	(0x1UL << 21)
#define LOG_GPS			(0x1UL << 22)
#define LOG_SHUTDOWN_DETECT	(0x1UL << 23)
#define LOG_BTSSRDUMP		(0x1UL << 24)
#define LOG_BTSWITCH		(0x1UL << 25)
#define LOG_PHOENIX		(0x1UL << 26)
#define LOG_QCOM_MINIDUMP	(0x1UL << 27)
#define LOG_STORAGE		(0x1ULL << 41)
#define LOG_CHARGER		(0x1ULL << 42)
#define LOG_DISPLAYUNDERRUN	(0x1ULL << 48)

#define EXP_LEVEL_CRITICAL	1
#define EXP_LEVEL_IMPORTANT	2
#define EXP_LEVEL_GENERAL	3
#define EXP_LEVEL_INFO		4
#define EXP_LEVEL_DEBUG		5

enum exception_type {
	EXCEPTION_KERNEL,
	EXCEPTION_NATIVE,
	EXCEPTION_FRAMEWORK,
	EXCEPTION_APP,
};

struct exception_info {
	u64 time;
	u32 exceptionId;
	u32 exceptionType;
	u32 level;
	u64 atomicLogs;
	char logParams[256];
};

struct olc_stats {
	int enabled;
	u32 user_pid;
	u64 raised;
	u64 dropped;
	u64 sent;
	u32 tracked_nodes;
};

int olc_raise_exception(struct exception_info *exp);
void olc_get_stats(struct olc_stats *out);
int olc_proc_debug_init(void);
void olc_proc_debug_done(void);

#endif /* _MARBLE_OPLUS_OLC_H_ */
