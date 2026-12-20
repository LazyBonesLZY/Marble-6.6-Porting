/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_DFR_QCOM_WDOG_INTERNAL_H
#define _OPLUS_DFR_QCOM_WDOG_INTERNAL_H

#include <linux/cpumask.h>
#include <linux/types.h>

struct task_struct;

/* Watchdog diagnostic helpers (oplus_enhance_watchdog.c) */
int oplus_enhance_wdog_init(void);
void oplus_enhance_wdog_exit(void);
void oplus_dump_cpu_online_smp_call(void);
void oplus_get_cpu_ping_mask(cpumask_t *pmask, int *cpu_idle_pc_state);
void oplus_dump_wdog_cpu(struct task_struct *w_task);
void oplus_show_utc_time(void);

/* PMIC watchdog safe observer (oplus_pmicwd.c) */
int oplus_pmicwd_init(void);
void oplus_pmicwd_exit(void);
void set_pmicWd_state(int enable);

/* PMIC monitor shared definitions (oplus_pmic_monitor.c / oplus_pmic_nvmem.c) */
#define PMIC_INFO_MAGIC			0x43494D504F50504FULL
#define PMIC_GEN3_INFO_MAGIC		0x43494d50334e4547ULL /* GEN3PMIC */
#define PMIC_GEN3_NVMEM_MAGIC		0x43494d504d454d56ULL /* VMEMPMIC */

#define DATA_VALID_FLAG			0xCC
#define MAX_HISTORY_COUNT		4
#define MAX_STATE_RECORDS		25
#define PMIC_MAX_NUM			8
#define OCP_MAX_RECORDS			3

#define INDEX_RAW_XVDD_RB_OCCURED	3
#define INDEX_RAW_DVDD_RB_OCCURED	4
#define INDEX_IMMEDIATE_XVDD_SHUTDOWN	5
#define INDEX_S3_RESET			6
#define INDEX_FAULT_SEQ			7
#define INDEX_POFF_SEQ			8

struct PMICRegKernelStruct {
	u8 PON_PON_REASON1;
	u8 PON_RESERVE1;
	u8 PON_WARM_RESET_REASON1;
	u8 PON_RESERVE2;
	u8 PON_ON_REASON;
	u8 PON_POFF_REASON1;
	u8 PON_RESERVE3;
	u8 PON_OFF_REASON;
	u8 PON_FAULT_REASON1;
	u8 PON_FAULT_REASON2;
	u8 PON_S3_RESET_REASON;
	u8 PON_SOFT_RESET_REASON1;
	u8 PON_RESERVE4;
	u8 PON_RESERVE5;
	u8 PON_RESERVE6;
	u8 PON_RESERVE7;
	u32 ldo_ocp_status;
	u8 spms_ocp_status;
	u8 bob_ocp_status;
	u16 data_is_valid;
};

struct PMICRecordKernelStruct {
	struct PMICRegKernelStruct pmic_pon_poff_reason[PMIC_MAX_NUM];
};

struct PMICHistoryKernelStruct {
	char pmic_magic[8];
	u64 log_count;
	struct PMICRecordKernelStruct pmic_record[MAX_HISTORY_COUNT];
};

struct PmicGen3PonStateStruct {
	u8 state;
	u8 event;
	u8 data1;
	u8 data0;
};

struct PMICOcpKernelStruct {
	u32 ldo_ocp_status;
	u8 spms_ocp_status;
	u8 bob_ocp_status;
	u16 data_is_valid;
};

struct PMICGen3RecordKernelStruct {
	struct PmicGen3PonStateStruct pmic_state_machine_log[MAX_STATE_RECORDS];
	struct PMICOcpKernelStruct pmic_ocp_record[PMIC_MAX_NUM];
};

struct PMICGen3HistoryKernelStruct {
	char pmic_magic[8];
	u64 log_count;
	struct PMICGen3RecordKernelStruct pmic_record[MAX_HISTORY_COUNT];
};

struct PMICOcplogStruct {
	u16 ppid;
	u8 mode_at_ocp;
};

struct PMICOcplogRecordStruct {
	struct PMICOcplogStruct ocp_record[OCP_MAX_RECORDS];
};

int oplus_pmic_monitor_init(void);
void oplus_pmic_monitor_exit(void);

int oplus_pmic_nvmem_init(void);
void oplus_pmic_nvmem_exit(void);
bool oplus_pmic_nvmem_has_history(void);
bool oplus_pmic_nvmem_get_history(struct PMICGen3HistoryKernelStruct *out,
				  size_t *out_size);
bool oplus_pmic_nvmem_has_ocp(void);
bool oplus_pmic_nvmem_get_ocp(struct PMICOcplogRecordStruct *out);

#endif /* _OPLUS_DFR_QCOM_WDOG_INTERNAL_H */
