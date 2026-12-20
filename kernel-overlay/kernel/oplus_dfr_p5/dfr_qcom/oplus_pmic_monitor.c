// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus PMIC monitor sysfs interface (/sys/kernel/pmic_info/).
 * Safely decodes Gen2/Gen3 PON history from NVMEM or SMEM item 134 with
 * strict bounds checks and graceful fallback when absent.
 */

#define pr_fmt(fmt) "oplus_pmic_info: " fmt

#include <linux/bitops.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "qcom_wdog_internal.h"

#define SMEM_PMIC_INFO		134
#define QPNP_WARM_SEQ		BIT(6)
#define PARSE_BUF_SIZE		128

enum pmic_pon_state {
	PMIC_PON_STATE_FAULT0		= 0x0,
	PMIC_PON_STATE_PON		= 0x1,
	PMIC_PON_STATE_POFF		= 0x2,
	PMIC_PON_STATE_ON		= 0x3,
	PMIC_PON_STATE_RESET		= 0x4,
	PMIC_PON_STATE_OFF		= 0x5,
	PMIC_PON_STATE_FAULT6		= 0x6,
	PMIC_PON_STATE_WARM_RESET	= 0x7,
	PMIC_PON_STATE_MAX		= 0x8,
};

enum pmic_pon_event {
	PMIC_PON_EVENT_PON_TRIGGER_RECEIVED	= 0x01,
	PMIC_PON_EVENT_OTP_COPY_COMPLETE	= 0x02,
	PMIC_PON_EVENT_TRIM_COMPLETE		= 0x03,
	PMIC_PON_EVENT_XVLO_CHECK_COMPLETE	= 0x04,
	PMIC_PON_EVENT_PMIC_CHECK_COMPLETE	= 0x05,
	PMIC_PON_EVENT_RESET_TRIGGER_RECEIVED	= 0x06,
	PMIC_PON_EVENT_RESET_TYPE		= 0x07,
	PMIC_PON_EVENT_WARM_RESET_COUNT		= 0x08,
	PMIC_PON_EVENT_FAULT_REASON_1_2		= 0x09,
	PMIC_PON_EVENT_FAULT_REASON_3		= 0x0A,
	PMIC_PON_EVENT_PBS_PC_DURING_FAULT	= 0x0B,
	PMIC_PON_EVENT_FUNDAMENTAL_RESET	= 0x0C,
	PMIC_PON_EVENT_PON_SEQ_START		= 0x0D,
	PMIC_PON_EVENT_PON_SUCCESS		= 0x0E,
	PMIC_PON_EVENT_WAITING_ON_PSHOLD	= 0x0F,
	PMIC_PON_EVENT_PMIC_SID1_FAULT		= 0x10,
	PMIC_PON_EVENT_PMIC_SID5_FAULT		= 0x14,
	PMIC_PON_EVENT_PMIC_VREG_READY_CHECK	= 0x15,
	PMIC_PON_EVENT_PMIC_MAX			= 0x16,
};

enum pmic_pon_reset_type {
	PMIC_PON_RESET_TYPE_WARM_RESET		= 0x1,
	PMIC_PON_RESET_TYPE_SHUTDOWN		= 0x4,
	PMIC_PON_RESET_TYPE_HARD_RESET		= 0x7,
};

struct pmic_pon_trigger_mapping {
	u16 code;
	const char *label;
};

static const char *const pon_poff_reason_str[] = {
	"POWER OFF by N/A 0 ",
	"POWER OFF by N/A 1 ",
	"POWER OFF by RAW_XVDD_RB_OCCURED ",
	"POWER OFF by RAW_DVDD_RB_OCCURED ",
	"POWER OFF by IMMEDIATE_XVDD_SHUTDOWN ",
	"POWER OFF by S3_RESET ",
	"POWER OFF by FAULT_SEQ ",
	"POWER OFF by POFF_SEQ ",
};

static const char *const pon_poff_reason1_str[] = {
	":SOFT (Software)",
	":PS_HOLD (PS_HOLD/MSM Controlled Shutdown)",
	":PMIC_WD (PMIC Watchdog)",
	":GP1 (Keypad_Reset1)",
	":GP2 (Keypad_Reset2)",
	":KPDPWR_AND_RESIN (Power Key and Reset Line)",
	":RESIN_N (Reset Line/Volume Down Key)",
	":KPDPWR_N (Long Power Key Hold)",
};

static const char *const pon_fault_reason_str[] = {
	":GP_FAULT0", ":GP_FAULT1", ":GP_FAULT2", ":GP_FAULT3",
	":MBG_FAULT", ":OVLO", ":UVLO", ":AVDD_RB",
	":N/A 8", ":N/A 9", ":N/A 10", ":FAULT_N",
	":PBS_WATCHDOG_TO", ":PBS_NACK", ":RESTART_PON", ":OTST3",
};

static const char *const pon_s3_reset_reason[] = {
	":N/A 0", ":N/A 1", ":N/A 2", ":N/A 3",
	":FAULT_N", ":PBS_WATCHDOG_TO", ":PBS_NACK", ":KPDPWR_ANDOR_RESIN",
};

static const char *const pon_pon_reason1_str[] = {
	"POWER ON by HARD_RESET",
	"POWER ON by SMPL",
	"POWER ON by RTC",
	"POWER ON by DC_CHG",
	"POWER ON by USB_CHG",
	"POWER ON by PON1",
	"POWER ON by CBLPWR_N",
	"POWER ON by KPDPWR_N",
};

static const char *const pon_warm_reset_reason1_str[] = {
	":SOFT", ":PS_HOLD", ":PMIC_WD", ":GP1",
	":GP2", ":KPDPWR_AND_RESIN", ":RESIN_N", ":KPDPWR_N",
};

static const char *const pmic_pon_reset_type_label[] = {
	[PMIC_PON_RESET_TYPE_WARM_RESET]	= "WARM_RESET",
	[PMIC_PON_RESET_TYPE_SHUTDOWN]		= "SHUTDOWN",
	[PMIC_PON_RESET_TYPE_HARD_RESET]	= "HARD_RESET",
};

static const char *const pmic_pon_fault_reason1[8] = {
	"GP_FAULT0", "GP_FAULT1", "GP_FAULT2", "GP_FAULT3",
	"MBG_FAULT", "OVLO", "UVLO", "AVDD_RB",
};

static const char *const pmic_pon_fault_reason2[8] = {
	"UNKNOWN(0)", "UNKNOWN(1)", "PMIC_RB", "FAULT_N",
	"FAULT_WATCHDOG", "PBS_NACK", "RESTART_PON", "OVERTEMP_STAGE3",
};

static const char *const pmic_pon_fault_reason3[8] = {
	"GP_FAULT4", "GP_FAULT5", "GP_FAULT6", "GP_FAULT7",
	"GP_FAULT8", "GP_FAULT9", "GP_FAULT10", "GP_FAULT11",
};

static const char *const pmic_pon_s3_reset_reason[8] = {
	"UNKNOWN(0)", "UNKNOWN(1)", "UNKNOWN(2)", "UNKNOWN(3)",
	"FAULT_N", "FAULT_WATCHDOG", "PBS_NACK", "KPDPWR_AND/OR_RESIN",
};

static const char *const pmic_pon_pbl_status[8] = {
	"UNKNOWN(0)", "UNKNOWN(1)", "UNKNOWN(2)", "UNKNOWN(3)",
	"UNKNOWN(4)", "UNKNOWN(5)", "XVDD", "DVDD",
};

static const struct pmic_pon_trigger_mapping pmic_pon_trigger_map[] = {
	{ 0x0084, "PS_HOLD" },
	{ 0x0085, "HARD_RESET" },
	{ 0x0086, "RESIN_N" },
	{ 0x0087, "KPDPWR_N" },
	{ 0x0202, "USB_CHARGER" },
	{ 0x0621, "RTC_ALARM" },
	{ 0x0640, "SMPL" },
	{ 0x18A0, "USB_CHARGER" },
	{ 0x18C0, "PMIC_SID1_GPIO5" },
	{ 0x2763, "USB_CHARGER" },
	{ 0x31C2, "USB_CHARGER" },
	{ 0x71C2, "USB_CHARGER" },
	{ 0x8732, "USB_CHARGER" },
};

static const struct pmic_pon_trigger_mapping pmic_reset_trigger_map[] = {
	{ 0x0080, "KPDPWR_N_S2" },
	{ 0x0081, "RESIN_N_S2" },
	{ 0x0082, "KPDPWR_N_AND_RESIN_N_S2" },
	{ 0x0083, "PMIC_WATCHDOG_S2" },
	{ 0x0084, "PS_HOLD" },
	{ 0x0085, "SW_RESET" },
	{ 0x0086, "RESIN_N_DEBOUNCE" },
	{ 0x0087, "KPDPWR_N_DEBOUNCE" },
	{ 0x21E3, "PMIC_SID2_BCL_ALARM" },
	{ 0x31F5, "PMIC_SID3_BCL_ALARM" },
	{ 0x11D0, "PMIC_SID1_OCP" },
	{ 0x21D0, "PMIC_SID2_OCP" },
	{ 0x41D0, "PMIC_SID4_OCP" },
	{ 0x51D0, "PMIC_SID5_OCP" },
};

static struct kobject *pmic_info_kobj;

static const void *get_pmic_history(bool *is_gen3,
				    struct PMICGen3HistoryKernelStruct *nvmem_buf)
{
	size_t smem_size = 0;
	const void *ptr = NULL;
	u64 magic;

	if (is_gen3)
		*is_gen3 = false;

	if (nvmem_buf && oplus_pmic_nvmem_get_history(nvmem_buf, &smem_size) &&
	    smem_size >= sizeof(*nvmem_buf)) {
		if (is_gen3)
			*is_gen3 = true;
		return nvmem_buf;
	}

#if IS_ENABLED(CONFIG_QCOM_SMEM)
	if (!qcom_smem_is_available())
		return NULL;

	ptr = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_PMIC_INFO, &smem_size);
	if (IS_ERR_OR_NULL(ptr) || smem_size < sizeof(u64))
		return NULL;

	memcpy(&magic, ptr, sizeof(magic));
	if (magic == PMIC_GEN3_INFO_MAGIC || magic == PMIC_GEN3_NVMEM_MAGIC) {
		if (smem_size < sizeof(struct PMICGen3HistoryKernelStruct)) {
			pr_warn_once("SMEM item %u Gen3 size %zu < %zu\n",
				     SMEM_PMIC_INFO, smem_size,
				     sizeof(struct PMICGen3HistoryKernelStruct));
			return NULL;
		}
		if (is_gen3)
			*is_gen3 = true;
		return ptr;
	}

	if (smem_size < sizeof(struct PMICHistoryKernelStruct)) {
		pr_warn_once("SMEM item %u Gen2 size %zu < %zu\n",
			     SMEM_PMIC_INFO, smem_size,
			     sizeof(struct PMICHistoryKernelStruct));
		return NULL;
	}
	return ptr;
#else
	return NULL;
#endif
}

static int print_reason_bits(char *buf, int buf_size, u8 data,
			     const char *const *reason)
{
	int pos = 0;
	int i;
	bool first = true;

	if (!data)
		return scnprintf(buf, buf_size, "None");

	for (i = 0; i < 8; i++) {
		if (data & BIT(i)) {
			pos += scnprintf(buf + pos, buf_size - pos, "%s%s",
					 first ? "" : ", ", reason[i]);
			first = false;
		}
	}
	return pos;
}

static int find_pon_log(u8 state, u8 event, int skip,
			const struct PMICGen3RecordKernelStruct *rec,
			struct PmicGen3PonStateStruct *out)
{
	int i;

	if (!rec || !out)
		return -1;

	for (i = 0; i < MAX_STATE_RECORDS; i++) {
		const struct PmicGen3PonStateStruct *entry =
			&rec->pmic_state_machine_log[i];

		if (!entry->state && !entry->event)
			return -1;

		if ((state == entry->state || state == PMIC_PON_STATE_MAX) &&
		    (event == entry->event || event == PMIC_PON_EVENT_PMIC_MAX)) {
			if (skip > 0) {
				skip--;
				continue;
			}
			*out = *entry;
			return i;
		}
	}

	return -1;
}

static const char *lookup_trigger(u16 code,
				  const struct pmic_pon_trigger_mapping *map,
				  size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		if (map[i].code == code)
			return map[i].label;
	}
	return NULL;
}

static void format_pon_log(const struct PmicGen3PonStateStruct *log,
			   char *out, int out_size)
{
	const char *label;
	int pos = 0;
	u16 data;

	if (!log || !out || out_size <= 0)
		return;

	out[0] = '\0';
	data = ((u16)log->data1 << 8) | log->data0;

	switch (log->event) {
	case PMIC_PON_EVENT_PON_TRIGGER_RECEIVED:
		label = lookup_trigger(data, pmic_pon_trigger_map,
				       ARRAY_SIZE(pmic_pon_trigger_map));
		if (label)
			scnprintf(out, out_size, "PON Trigger: %s", label);
		else
			scnprintf(out, out_size,
				  "PON Trigger: SID=0x%X, PID=0x%02X, IRQ=0x%X",
				  log->data1 >> 4, (data >> 4) & 0xFF,
				  log->data0 & 0x7);
		break;
	case PMIC_PON_EVENT_RESET_TRIGGER_RECEIVED:
		label = lookup_trigger(data, pmic_reset_trigger_map,
				       ARRAY_SIZE(pmic_reset_trigger_map));
		if (label)
			scnprintf(out, out_size, "Reset Trigger: %s", label);
		else
			scnprintf(out, out_size,
				  "Reset Trigger: SID=0x%X, PID=0x%02X, IRQ=0x%X",
				  log->data1 >> 4, (data >> 4) & 0xFF,
				  log->data0 & 0x7);
		break;
	case PMIC_PON_EVENT_RESET_TYPE:
		if (log->data0 < ARRAY_SIZE(pmic_pon_reset_type_label) &&
		    pmic_pon_reset_type_label[log->data0])
			scnprintf(out, out_size, "Reset Type: %s",
				  pmic_pon_reset_type_label[log->data0]);
		else
			scnprintf(out, out_size, "Reset Type: UNKNOWN (%u)",
				  log->data0);
		break;
	case PMIC_PON_EVENT_WARM_RESET_COUNT:
		scnprintf(out, out_size, "Warm Reset Count: %u", data);
		break;
	case PMIC_PON_EVENT_FAULT_REASON_1_2:
		if (log->data0) {
			pos += scnprintf(out + pos, out_size - pos,
					 "FAULT_REASON1=");
			pos += print_reason_bits(out + pos, out_size - pos,
						 log->data0,
						 pmic_pon_fault_reason1);
		}
		if (log->data1) {
			pos += scnprintf(out + pos, out_size - pos,
					 "%sFAULT_REASON2=",
					 log->data0 ? "; " : "");
			print_reason_bits(out + pos, out_size - pos,
					  log->data1, pmic_pon_fault_reason2);
		}
		break;
	case PMIC_PON_EVENT_FAULT_REASON_3:
		if (log->data0) {
			pos += scnprintf(out + pos, out_size - pos,
					 "FAULT_REASON3=");
			print_reason_bits(out + pos, out_size - pos,
					  log->data0, pmic_pon_fault_reason3);
		} else {
			scnprintf(out, out_size, "FAULT_REASON3=None");
		}
		break;
	case PMIC_PON_EVENT_FUNDAMENTAL_RESET:
		pos += scnprintf(out + pos, out_size - pos,
				 "Fundamental Reset: ");
		if (log->data1) {
			pos += scnprintf(out + pos, out_size - pos,
					 "PON_PBL_STATUS=");
			pos += print_reason_bits(out + pos, out_size - pos,
						 log->data1,
						 pmic_pon_pbl_status);
		}
		if (log->data0) {
			pos += scnprintf(out + pos, out_size - pos,
					 "%sS3_RESET_REASON=",
					 log->data1 ? "; " : "");
			print_reason_bits(out + pos, out_size - pos,
					  log->data0, pmic_pon_s3_reset_reason);
		}
		break;
	default:
		scnprintf(out, out_size, "Event (0x%02X): data=0x%04X",
			  log->event, data);
		break;
	}
}

static ssize_t pmic_history_magic_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	struct PMICGen3HistoryKernelStruct *nvmem_buf;
	bool is_gen3 = false;
	const void *ptr;
	ssize_t ret;

	nvmem_buf = kzalloc(sizeof(*nvmem_buf), GFP_KERNEL);
	ptr = get_pmic_history(&is_gen3, nvmem_buf);
	if (!ptr) {
		ret = sysfs_emit(buf, "NULL\n");
	} else if (is_gen3) {
		const struct PMICGen3HistoryKernelStruct *h = ptr;

		ret = sysfs_emit(buf, "%.8s\n", h->pmic_magic);
	} else {
		const struct PMICHistoryKernelStruct *h = ptr;

		ret = sysfs_emit(buf, "%.8s\n", h->pmic_magic);
	}
	kfree(nvmem_buf);
	return ret;
}
static struct kobj_attribute pmic_history_magic_attr = __ATTR_RO(pmic_history_magic);

static ssize_t pmic_history_count_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	struct PMICGen3HistoryKernelStruct *nvmem_buf;
	bool is_gen3 = false;
	const void *ptr;
	ssize_t ret;

	nvmem_buf = kzalloc(sizeof(*nvmem_buf), GFP_KERNEL);
	ptr = get_pmic_history(&is_gen3, nvmem_buf);
	if (!ptr) {
		ret = sysfs_emit(buf, "NULL\n");
	} else if (is_gen3) {
		const struct PMICGen3HistoryKernelStruct *h = ptr;

		ret = sysfs_emit(buf, "%llu\n", h->log_count);
	} else {
		const struct PMICHistoryKernelStruct *h = ptr;

		ret = sysfs_emit(buf, "%llu\n", h->log_count);
	}
	kfree(nvmem_buf);
	return ret;
}
static struct kobj_attribute pmic_history_count_attr = __ATTR_RO(pmic_history_count);

static ssize_t poff_reason_gen2_show(const struct PMICHistoryKernelStruct *h,
				     char *buf)
{
	const struct PMICRecordKernelStruct *rec = &h->pmic_record[0];
	int len = 0;
	u8 i;

	for (i = 0; i < PMIC_MAX_NUM; i++) {
		const struct PMICRegKernelStruct *r = &rec->pmic_pon_poff_reason[i];
		const char *l1_str = ":UNKNOWN REASON";
		const char *l2_str = ":UNKNOWN REASON";
		int l1_idx;
		int l2_idx = 0;

		if (r->data_is_valid != DATA_VALID_FLAG)
			continue;

		l1_idx = ffs(r->PON_OFF_REASON);
		switch (l1_idx) {
		case INDEX_RAW_XVDD_RB_OCCURED:
		case INDEX_RAW_DVDD_RB_OCCURED:
		case INDEX_IMMEDIATE_XVDD_SHUTDOWN:
			l1_str = pon_poff_reason_str[l1_idx - 1];
			l2_str = ":no L2 reason";
			break;
		case INDEX_S3_RESET:
			l1_str = pon_poff_reason_str[l1_idx - 1];
			l2_idx = ffs(r->PON_S3_RESET_REASON);
			if (l2_idx >= 1 && l2_idx <= 8)
				l2_str = pon_s3_reset_reason[l2_idx - 1];
			break;
		case INDEX_FAULT_SEQ:
			l1_str = pon_poff_reason_str[l1_idx - 1];
			l2_idx = ffs(((unsigned int)r->PON_FAULT_REASON1 << 8) |
				     r->PON_FAULT_REASON2);
			if (l2_idx >= 1 && l2_idx <= 16)
				l2_str = pon_fault_reason_str[l2_idx - 1];
			break;
		case INDEX_POFF_SEQ:
			l1_str = pon_poff_reason_str[l1_idx - 1];
			l2_idx = ffs(r->PON_POFF_REASON1);
			if (l2_idx >= 1 && l2_idx <= 8)
				l2_str = pon_poff_reason1_str[l2_idx - 1];
			break;
		default:
			l1_idx = 0;
			break;
		}

		len += sysfs_emit_at(buf, len,
				     "PMIC|%u|0x%02X|0x%04X|%s %s (1/%llu)\n",
				     i, l1_idx ? (1U << (l1_idx - 1)) : 0U,
				     l2_idx ? (1U << (l2_idx - 1)) : 0U,
				     l1_str, l2_str, h->log_count);
	}

	return len ? len : sysfs_emit(buf, "PMIC|0|0x00|0x0000|NULL\n");
}

static ssize_t poff_reason_gen3_emit(const struct PMICGen3HistoryKernelStruct *h,
				     char *buf)
{
	char line[PARSE_BUF_SIZE];
	struct PmicGen3PonStateStruct log;
	u64 count = h->log_count;
	int len = 0;
	u64 idx;

	if (!count || count > MAX_HISTORY_COUNT)
		return sysfs_emit(buf, "PMIC|0|0x00|0x0000|NULL\n");

	for (idx = 0; idx < count; idx++) {
		const struct PMICGen3RecordKernelStruct *rec = &h->pmic_record[idx];

		if (find_pon_log(PMIC_PON_STATE_MAX,
				 PMIC_PON_EVENT_FUNDAMENTAL_RESET, 0, rec,
				 &log) != -1) {
			u16 l2 = ((u16)log.data1 << 8) | log.data0;

			format_pon_log(&log, line, sizeof(line));
			len += sysfs_emit_at(buf, len,
					     "PMIC|%llu|0x08|0x%04X|%s (%llu)\n",
					     idx, l2, line, count);
		} else if (find_pon_log(PMIC_PON_STATE_FAULT6,
					PMIC_PON_EVENT_FAULT_REASON_1_2, 0, rec,
					&log) != -1) {
			u16 l2 = ((u16)log.data1 << 8) | log.data0;

			format_pon_log(&log, line, sizeof(line));
			len += sysfs_emit_at(buf, len,
					     "PMIC|%llu|0x40|0x%04X|%s,",
					     idx, l2, line);
			if (find_pon_log(PMIC_PON_STATE_FAULT6,
					 PMIC_PON_EVENT_FAULT_REASON_3, 0, rec,
					 &log) != -1)
				format_pon_log(&log, line, sizeof(line));
			else
				strscpy(line, "Can't find FAULT_REASON3",
					sizeof(line));
			len += sysfs_emit_at(buf, len, "%s (%llu)\n", line, count);
		} else if (find_pon_log(PMIC_PON_STATE_RESET,
					PMIC_PON_EVENT_RESET_TYPE, 0, rec,
					&log) != -1) {
			int skip = 0;
			u16 l2 = 0;
			u8 rtype = log.data0;
			bool found_trigger = false;

			format_pon_log(&log, line, sizeof(line));
			len += sysfs_emit_at(buf, len,
					     "PMIC|%llu|0x80|", idx);
			if (rtype == PMIC_PON_RESET_TYPE_WARM_RESET) {
				struct PmicGen3PonStateStruct wlog;

				if (find_pon_log(PMIC_PON_STATE_WARM_RESET,
						 PMIC_PON_EVENT_WARM_RESET_COUNT,
						 0, rec, &wlog) != -1) {
					int wcnt = ((int)wlog.data1 << 8) | wlog.data0;

					skip = wcnt > 0 ? wcnt - 1 : 0;
				} else {
					skip = 2;
				}
			}
			if (find_pon_log(PMIC_PON_STATE_RESET,
					 PMIC_PON_EVENT_RESET_TRIGGER_RECEIVED,
					 skip, rec, &log) != -1) {
				l2 = ((u16)log.data1 << 8) | log.data0;
				found_trigger = true;
			}
			len += sysfs_emit_at(buf, len, "0x%04X|%s,", l2, line);
			if (found_trigger)
				format_pon_log(&log, line, sizeof(line));
			else
				strscpy(line, "can't find RESET_TRIGGER",
					sizeof(line));
			len += sysfs_emit_at(buf, len, "%s (%llu)\n", line, count);
		} else {
			len += sysfs_emit_at(buf, len,
					     "PMIC|%llu|0x00|0x0000|Can't parse poff reason (%llu)\n",
					     idx, count);
		}
	}

	return len;
}

static ssize_t poff_reason_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	struct PMICGen3HistoryKernelStruct *nvmem_buf;
	bool is_gen3 = false;
	const void *ptr;
	ssize_t ret;

	nvmem_buf = kzalloc(sizeof(*nvmem_buf), GFP_KERNEL);
	ptr = get_pmic_history(&is_gen3, nvmem_buf);
	if (!ptr)
		ret = sysfs_emit(buf, "PMIC|0|0x00|0x0000|NULL\n");
	else if (is_gen3)
		ret = poff_reason_gen3_emit(ptr, buf);
	else
		ret = poff_reason_gen2_show(ptr, buf);

	kfree(nvmem_buf);
	return ret;
}
static struct kobj_attribute poff_reason_attr = __ATTR_RO(poff_reason);

static ssize_t pon_reason_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	struct PMICGen3HistoryKernelStruct *nvmem_buf;
	bool is_gen3 = false;
	const void *ptr;
	int len = 0;
	ssize_t ret;

	nvmem_buf = kzalloc(sizeof(*nvmem_buf), GFP_KERNEL);
	ptr = get_pmic_history(&is_gen3, nvmem_buf);
	if (!ptr) {
		ret = sysfs_emit(buf, "PMIC|0|0x000000000000\n");
		goto out;
	}

	if (is_gen3) {
		const struct PMICGen3HistoryKernelStruct *h = ptr;
		char line[PARSE_BUF_SIZE];
		struct PmicGen3PonStateStruct log;
		u64 count = h->log_count;
		u64 idx;

		if (!count || count > MAX_HISTORY_COUNT) {
			ret = sysfs_emit(buf, "PMIC|0|0x000000000000\n");
			goto out;
		}

		for (idx = 0; idx < count; idx++) {
			if (find_pon_log(PMIC_PON_STATE_OFF,
					 PMIC_PON_EVENT_PON_TRIGGER_RECEIVED,
					 0, &h->pmic_record[idx], &log) != -1) {
				u16 code = ((u16)log.data1 << 8) | log.data0;

				format_pon_log(&log, line, sizeof(line));
				len += sysfs_emit_at(buf, len,
						     "PMIC|%llu|0x%04X|%s (%llu)\n",
						     idx, code, line, count);
			} else {
				len += sysfs_emit_at(buf, len,
						     "PMIC|%llu|0x00|Can't parse pon reason (%llu)\n",
						     idx, count);
			}
		}
		ret = len;
	} else {
		const struct PMICHistoryKernelStruct *h = ptr;
		const struct PMICRecordKernelStruct *rec = &h->pmic_record[0];
		u8 i;

		for (i = 0; i < PMIC_MAX_NUM; i++) {
			const struct PMICRegKernelStruct *r = &rec->pmic_pon_poff_reason[i];
			int pon_idx;

			if (r->data_is_valid != DATA_VALID_FLAG)
				continue;

			pon_idx = ffs(r->PON_PON_REASON1);
			if (!pon_idx) {
				len += sysfs_emit_at(buf, len,
						     "PMIC|%u|0x00|UNKNOWN PON REASON\n", i);
				continue;
			}
			if (r->PON_ON_REASON & QPNP_WARM_SEQ) {
				int w_idx = ffs(r->PON_WARM_RESET_REASON1);

				len += sysfs_emit_at(buf, len,
						     "PMIC|%u|0x%02X|WARM_SEQ:%s %s (1/%llu)\n",
						     i, r->PON_PON_REASON1,
						     pon_pon_reason1_str[pon_idx - 1],
						     w_idx ? pon_warm_reset_reason1_str[w_idx - 1] : "NULL",
						     h->log_count);
			} else {
				len += sysfs_emit_at(buf, len,
						     "PMIC|%u|0x%02X|PON_SEQ:%s (1/%llu)\n",
						     i, r->PON_PON_REASON1,
						     pon_pon_reason1_str[pon_idx - 1],
						     h->log_count);
			}
		}
		ret = len ? len : sysfs_emit(buf, "PMIC|0|0x000000000000\n");
	}
out:
	kfree(nvmem_buf);
	return ret;
}
static struct kobj_attribute pon_reason_attr = __ATTR_RO(pon_reason);

static ssize_t ocp_status_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	struct PMICGen3HistoryKernelStruct *nvmem_buf;
	struct PMICOcplogRecordStruct *ocp;
	bool is_gen3 = false;
	const void *ptr;
	int len = 0;
	ssize_t ret;
	u8 i;

	if (oplus_pmic_nvmem_has_ocp()) {
		ocp = kzalloc(sizeof(*ocp), GFP_KERNEL);
		if (!ocp || !oplus_pmic_nvmem_get_ocp(ocp)) {
			kfree(ocp);
			return sysfs_emit(buf, "PMIC|0|0x000000000000\n");
		}

		for (i = 0; i < OCP_MAX_RECORDS; i++) {
			len += sysfs_emit_at(buf, len,
					     "PMIC|%u|ppid=0x%03X, mode=%u\n",
					     i, ocp->ocp_record[i].ppid,
					     ocp->ocp_record[i].mode_at_ocp);
		}
		kfree(ocp);
		return len;
	}

	nvmem_buf = kzalloc(sizeof(*nvmem_buf), GFP_KERNEL);
	ptr = get_pmic_history(&is_gen3, nvmem_buf);
	if (!ptr) {
		kfree(nvmem_buf);
		return sysfs_emit(buf, "PMIC|0|0x000000000000\n");
	}

	if (is_gen3) {
		const struct PMICGen3HistoryKernelStruct *h = ptr;
		const struct PMICGen3RecordKernelStruct *rec = &h->pmic_record[0];

		for (i = 0; i < PMIC_MAX_NUM; i++) {
			const struct PMICOcpKernelStruct *o = &rec->pmic_ocp_record[i];

			if (o->data_is_valid != DATA_VALID_FLAG)
				continue;
			len += sysfs_emit_at(buf, len, "PMIC|%u|0x%08X%02X%02X\n",
					     i, o->ldo_ocp_status,
					     o->spms_ocp_status,
					     o->bob_ocp_status);
		}
	} else {
		const struct PMICHistoryKernelStruct *h = ptr;
		const struct PMICRecordKernelStruct *rec = &h->pmic_record[0];

		for (i = 0; i < PMIC_MAX_NUM; i++) {
			const struct PMICRegKernelStruct *r = &rec->pmic_pon_poff_reason[i];

			if (r->data_is_valid != DATA_VALID_FLAG)
				continue;
			len += sysfs_emit_at(buf, len, "PMIC|%u|0x%08X%02X%02X\n",
					     i, r->ldo_ocp_status,
					     r->spms_ocp_status,
					     r->bob_ocp_status);
		}
	}

	ret = len ? len : sysfs_emit(buf, "PMIC|0|0x000000000000\n");
	kfree(nvmem_buf);
	return ret;
}
static struct kobj_attribute ocp_status_attr = __ATTR_RO(ocp_status);

static ssize_t batt_remove_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	struct PMICGen3HistoryKernelStruct *nvmem_buf;
	const struct PMICGen3HistoryKernelStruct *h;
	struct PmicGen3PonStateStruct log;
	bool is_gen3 = false;
	bool xvdd = false;
	bool s3_reset = false;
	ssize_t ret;
	u64 i;

	nvmem_buf = kzalloc(sizeof(*nvmem_buf), GFP_KERNEL);
	h = get_pmic_history(&is_gen3, nvmem_buf);
	if (!h || !is_gen3 || h->log_count > MAX_HISTORY_COUNT) {
		kfree(nvmem_buf);
		return sysfs_emit(buf, "0\n");
	}

	for (i = 0; i < h->log_count; i++) {
		if (find_pon_log(PMIC_PON_STATE_MAX,
				 PMIC_PON_EVENT_FUNDAMENTAL_RESET, 0,
				 &h->pmic_record[i], &log) != -1) {
			if (log.data1 & BIT(6))
				xvdd = true;
			if (log.data0)
				s3_reset = true;
		}
	}

	ret = sysfs_emit(buf, "%x\n", (xvdd && !s3_reset) ? 1U : 0U);
	kfree(nvmem_buf);
	return ret;
}
static struct kobj_attribute batt_remove_attr = __ATTR_RO(batt_remove);

static struct attribute *pmic_info_attrs[] = {
	&pmic_history_magic_attr.attr,
	&pmic_history_count_attr.attr,
	&poff_reason_attr.attr,
	&pon_reason_attr.attr,
	&ocp_status_attr.attr,
	&batt_remove_attr.attr,
	NULL,
};

static const struct attribute_group pmic_info_attr_group = {
	.attrs = pmic_info_attrs,
};

int oplus_pmic_monitor_init(void)
{
	int ret;

	pmic_info_kobj = kobject_create_and_add("pmic_info", kernel_kobj);
	if (!pmic_info_kobj)
		return -ENOMEM;

	ret = sysfs_create_group(pmic_info_kobj, &pmic_info_attr_group);
	if (ret) {
		kobject_put(pmic_info_kobj);
		pmic_info_kobj = NULL;
		return ret;
	}

	return 0;
}

void oplus_pmic_monitor_exit(void)
{
	if (pmic_info_kobj) {
		sysfs_remove_group(pmic_info_kobj, &pmic_info_attr_group);
		kobject_put(pmic_info_kobj);
		pmic_info_kobj = NULL;
	}
}
