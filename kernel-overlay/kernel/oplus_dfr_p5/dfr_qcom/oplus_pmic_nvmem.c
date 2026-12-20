// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus PMIC PON log and OCP NVMEM observers (read-only safe mode).
 * Performs NO writes to PMIC registers (ocp_reg_clear omitted).
 */

#define pr_fmt(fmt) "oplus_pmic_nvmem: " fmt

#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "qcom_wdog_internal.h"

#define REG_SDAM_COUNT		0x45
#define REG_PUSH_PTR		0x46
#define REG_PUSH_SDAM_NUM	0x47
#define REG_FIFO_DATA_START	0x4B
#define REG_FIFO_DATA_END	0xBF

#define FIFO_SIZE		(REG_FIFO_DATA_END - REG_FIFO_DATA_START + 1)
#define OCP_LOG_ENTRY_SIZE	2

struct pmic_pon_log_entry {
	u8 state;
	u8 event;
	u8 data1;
	u8 data0;
};

#define FIFO_ENTRY_SIZE		sizeof(struct pmic_pon_log_entry)

enum pmic_nvmem_pon_event {
	NVMEM_EVENT_WARM_RESET_COUNT	= 0x08,
	NVMEM_EVENT_FUNDAMENTAL_RESET	= 0x0C,
	NVMEM_EVENT_PON_SUCCESS		= 0x0E,
};

struct pmic_pon_log_dev {
	struct device *dev;
	struct pmic_pon_log_entry *log;
	int log_len;
	int log_max_entries;
	struct nvmem_device **nvmem;
	int nvmem_count;
	int sdam_fifo_count;
};

static DEFINE_MUTEX(nvmem_data_lock);
static struct PMICGen3HistoryKernelStruct pmic_nvmem_history;
static bool nvmem_history_valid;
static struct PMICOcplogRecordStruct pmic_ocp_state;
static bool nvmem_ocp_valid;

static bool pon_log_drv_registered;
static bool ocp_state_drv_registered;

bool oplus_pmic_nvmem_has_history(void)
{
	bool valid;

	mutex_lock(&nvmem_data_lock);
	valid = nvmem_history_valid;
	mutex_unlock(&nvmem_data_lock);
	return valid;
}

bool oplus_pmic_nvmem_get_history(struct PMICGen3HistoryKernelStruct *out,
				  size_t *out_size)
{
	bool valid;

	if (!out)
		return false;

	mutex_lock(&nvmem_data_lock);
	valid = nvmem_history_valid;
	if (valid) {
		*out = pmic_nvmem_history;
		if (out_size)
			*out_size = sizeof(pmic_nvmem_history);
	}
	mutex_unlock(&nvmem_data_lock);
	return valid;
}

bool oplus_pmic_nvmem_has_ocp(void)
{
	bool valid;

	mutex_lock(&nvmem_data_lock);
	valid = nvmem_ocp_valid;
	mutex_unlock(&nvmem_data_lock);
	return valid;
}

bool oplus_pmic_nvmem_get_ocp(struct PMICOcplogRecordStruct *out)
{
	bool valid;

	if (!out)
		return false;

	mutex_lock(&nvmem_data_lock);
	valid = nvmem_ocp_valid;
	if (valid)
		*out = pmic_ocp_state;
	mutex_unlock(&nvmem_data_lock);
	return valid;
}

static int pmic_pon_log_read_entry(struct pmic_pon_log_dev *pon_dev,
				   u32 entry_start_index,
				   struct pmic_pon_log_entry *entry)
{
	u8 *buf = (u8 *)entry;
	int fifo_total_size;
	int entry_start_sdam;
	int entry_start_addr;
	int ret;

	if (pon_dev->sdam_fifo_count <= 0)
		return -EINVAL;

	fifo_total_size = FIFO_SIZE * pon_dev->sdam_fifo_count;
	entry_start_index %= fifo_total_size;
	entry_start_sdam = entry_start_index / FIFO_SIZE;
	entry_start_addr = (entry_start_index % FIFO_SIZE) + REG_FIFO_DATA_START;

	if (entry_start_addr + (int)FIFO_ENTRY_SIZE - 1 > REG_FIFO_DATA_END) {
		int len = FIFO_SIZE - (entry_start_index % FIFO_SIZE);
		int next_sdam = (entry_start_sdam + 1) % pon_dev->sdam_fifo_count;

		ret = nvmem_device_read(pon_dev->nvmem[entry_start_sdam],
					entry_start_addr, len, buf);
		if (ret < 0)
			return ret;
		return nvmem_device_read(pon_dev->nvmem[next_sdam],
					 REG_FIFO_DATA_START,
					 FIFO_ENTRY_SIZE - len, &buf[len]);
	}

	return nvmem_device_read(pon_dev->nvmem[entry_start_sdam],
				 entry_start_addr, FIFO_ENTRY_SIZE, buf);
}

static int sort_and_push_machine_state(struct pmic_pon_log_dev *pon_dev)
{
	struct PMICGen3RecordKernelStruct *rec;
	int pmic_record_count = 0;
	int machine_state_ptr = 0;
	int warm_reset_count = 0;
	int i;

	rec = kzalloc(sizeof(*rec), GFP_KERNEL);
	if (!rec)
		return -ENOMEM;

	mutex_lock(&nvmem_data_lock);
	memset(&pmic_nvmem_history, 0, sizeof(pmic_nvmem_history));

	for (i = 1; i < pon_dev->log_len; i++) {
		struct pmic_pon_log_entry cur = pon_dev->log[(pon_dev->log_len - 1) - i];

		if (machine_state_ptr < MAX_STATE_RECORDS) {
			rec->pmic_state_machine_log[machine_state_ptr].state = cur.state;
			rec->pmic_state_machine_log[machine_state_ptr].event = cur.event;
			rec->pmic_state_machine_log[machine_state_ptr].data1 = cur.data1;
			rec->pmic_state_machine_log[machine_state_ptr].data0 = cur.data0;
			machine_state_ptr++;
		}

		if (cur.event == NVMEM_EVENT_WARM_RESET_COUNT) {
			warm_reset_count = cur.data0;
		} else if ((cur.event == NVMEM_EVENT_PON_SUCCESS &&
			    (warm_reset_count == 0 || warm_reset_count == 1)) ||
			   cur.event == NVMEM_EVENT_FUNDAMENTAL_RESET) {
			if (pmic_record_count < MAX_HISTORY_COUNT) {
				pmic_nvmem_history.pmic_record[pmic_record_count] = *rec;
				memcpy(pmic_nvmem_history.pmic_magic, "VMEMPMIC", 8);
				pmic_nvmem_history.log_count++;
				pmic_record_count++;
				machine_state_ptr = 0;
				memset(rec, 0, sizeof(*rec));
			}
		}

		if (pmic_record_count >= MAX_HISTORY_COUNT)
			break;
	}

	nvmem_history_valid = (pmic_nvmem_history.log_count > 0);
	mutex_unlock(&nvmem_data_lock);

	kfree(rec);
	return 0;
}

static int pmic_pon_log_parse(struct pmic_pon_log_dev *pon_dev)
{
	struct pmic_pon_log_entry entry;
	int addr_end;
	int sdam_end;
	int fifo_total;
	int fifo_index_start;
	int fifo_index_end;
	int ret;
	int i;
	u8 buf = 0;

	ret = nvmem_device_read(pon_dev->nvmem[0], REG_PUSH_PTR, 1, &buf);
	if (ret < 0)
		return ret;
	addr_end = buf;
	if (addr_end < REG_FIFO_DATA_START || addr_end > REG_FIFO_DATA_END)
		return -EINVAL;

	ret = nvmem_device_read(pon_dev->nvmem[0], REG_PUSH_SDAM_NUM, 1, &buf);
	if (ret < 0)
		return ret;
	sdam_end = buf;
	if (sdam_end >= pon_dev->sdam_fifo_count)
		return -EINVAL;

	fifo_total = FIFO_SIZE * pon_dev->sdam_fifo_count;
	fifo_index_end = sdam_end * FIFO_SIZE + addr_end - REG_FIFO_DATA_START;
	fifo_index_start = fifo_index_end - pon_dev->log_max_entries * (int)FIFO_ENTRY_SIZE;
	while (fifo_index_start < 0)
		fifo_index_start += fifo_total;

	for (i = 0; i < pon_dev->log_max_entries; i++) {
		int index = fifo_index_start + i * (int)FIFO_ENTRY_SIZE;

		ret = pmic_pon_log_read_entry(pon_dev, index, &entry);
		if (ret < 0)
			return ret;

		if (!entry.state && !entry.event && !entry.data1 && !entry.data0)
			continue;

		if (pon_dev->log_len < pon_dev->log_max_entries)
			pon_dev->log[pon_dev->log_len++] = entry;
	}

	return sort_and_push_machine_state(pon_dev);
}

static int pmic_pon_log_probe(struct platform_device *pdev)
{
	struct pmic_pon_log_dev *pon_dev;
	char buf[12];
	int ret;
	int i;
	u8 reg = 0;

	pon_dev = devm_kzalloc(&pdev->dev, sizeof(*pon_dev), GFP_KERNEL);
	if (!pon_dev)
		return -ENOMEM;
	pon_dev->dev = &pdev->dev;

	ret = of_count_phandle_with_args(pdev->dev.of_node, "nvmem", NULL);
	if (ret <= 0)
		return ret < 0 ? ret : -EINVAL;
	pon_dev->nvmem_count = ret;

	pon_dev->nvmem = devm_kcalloc(&pdev->dev, pon_dev->nvmem_count,
				      sizeof(*pon_dev->nvmem), GFP_KERNEL);
	if (!pon_dev->nvmem)
		return -ENOMEM;

	for (i = 0; i < pon_dev->nvmem_count; i++) {
		scnprintf(buf, sizeof(buf), "pon_log%d", i);
		pon_dev->nvmem[i] = devm_nvmem_device_get(&pdev->dev, buf);
		if (IS_ERR(pon_dev->nvmem[i]) && i == 0 &&
		    PTR_ERR(pon_dev->nvmem[i]) != -EPROBE_DEFER)
			pon_dev->nvmem[i] = devm_nvmem_device_get(&pdev->dev,
								  "pon_log");
		if (IS_ERR(pon_dev->nvmem[i]))
			return PTR_ERR(pon_dev->nvmem[i]);
	}

	ret = nvmem_device_read(pon_dev->nvmem[0], REG_SDAM_COUNT, 1, &reg);
	if (ret < 0)
		return ret;
	pon_dev->sdam_fifo_count = reg + 1;
	if (pon_dev->sdam_fifo_count > pon_dev->nvmem_count)
		return -ENODEV;

	pon_dev->log_max_entries = (FIFO_SIZE * pon_dev->sdam_fifo_count) /
				   (int)FIFO_ENTRY_SIZE;
	if (pon_dev->log_max_entries <= 0)
		return -EINVAL;

	pon_dev->log = devm_kcalloc(&pdev->dev, pon_dev->log_max_entries,
				    sizeof(*pon_dev->log), GFP_KERNEL);
	if (!pon_dev->log)
		return -ENOMEM;

	platform_set_drvdata(pdev, pon_dev);
	ret = pmic_pon_log_parse(pon_dev);
	if (ret < 0)
		dev_err(&pdev->dev, "PMIC PON log parse failed: %d\n", ret);
	return ret;
}

static int pmic_pon_log_remove(struct platform_device *pdev)
{
	mutex_lock(&nvmem_data_lock);
	nvmem_history_valid = false;
	memset(&pmic_nvmem_history, 0, sizeof(pmic_nvmem_history));
	mutex_unlock(&nvmem_data_lock);
	return 0;
}

static const struct of_device_id pmic_pon_log_of_match[] = {
	{ .compatible = "oplus,pmic-monitor-log" },
	{ }
};
MODULE_DEVICE_TABLE(of, pmic_pon_log_of_match);

static struct platform_driver pmic_pon_log_driver = {
	.driver = {
		.name = "oplus-pmic-monitor-log",
		.of_match_table = pmic_pon_log_of_match,
	},
	.probe = pmic_pon_log_probe,
	.remove = pmic_pon_log_remove,
};

static int pmic_ocp_state_probe(struct platform_device *pdev)
{
	struct nvmem_cell *cell;
	size_t len = 0;
	int count;
	int i;
	u8 *buf;

	cell = devm_nvmem_cell_get(&pdev->dev, "ocp_log");
	if (IS_ERR(cell))
		return PTR_ERR(cell);

	buf = nvmem_cell_read(cell, &len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	count = min_t(int, (int)(len / OCP_LOG_ENTRY_SIZE), OCP_MAX_RECORDS);

	mutex_lock(&nvmem_data_lock);
	memset(&pmic_ocp_state, 0, sizeof(pmic_ocp_state));
	for (i = 0; i < count; i++) {
		int off = i * OCP_LOG_ENTRY_SIZE;
		u16 ppid = (((u16)buf[off] << 4) & 0xF00) | buf[off + 1];
		u8 mode = buf[off] & 0x7;

		pmic_ocp_state.ocp_record[i].ppid = ppid;
		pmic_ocp_state.ocp_record[i].mode_at_ocp = mode;
		dev_info(&pdev->dev, "OCP log[%d]: ppid=0x%03X mode=%u\n",
			 i, ppid, mode);
	}
	nvmem_ocp_valid = (count > 0);
	mutex_unlock(&nvmem_data_lock);

	kfree(buf);
	/* Safe observer mode: do not write OCP clear registers. */
	return 0;
}

static int pmic_ocp_state_remove(struct platform_device *pdev)
{
	mutex_lock(&nvmem_data_lock);
	nvmem_ocp_valid = false;
	memset(&pmic_ocp_state, 0, sizeof(pmic_ocp_state));
	mutex_unlock(&nvmem_data_lock);
	return 0;
}

static const struct of_device_id pmic_ocp_state_of_match[] = {
	{ .compatible = "oplus,pmic-ocp-log" },
	{ }
};
MODULE_DEVICE_TABLE(of, pmic_ocp_state_of_match);

static struct platform_driver pmic_ocp_state_driver = {
	.driver = {
		.name = "oplus-pmic-ocp-state",
		.of_match_table = pmic_ocp_state_of_match,
	},
	.probe = pmic_ocp_state_probe,
	.remove = pmic_ocp_state_remove,
};

int oplus_pmic_nvmem_init(void)
{
	int ret;

	ret = platform_driver_register(&pmic_pon_log_driver);
	if (!ret)
		pon_log_drv_registered = true;
	else
		pr_warn("pmic_pon_log driver register failed: %d\n", ret);

	ret = platform_driver_register(&pmic_ocp_state_driver);
	if (!ret)
		ocp_state_drv_registered = true;
	else
		pr_warn("pmic_ocp_state driver register failed: %d\n", ret);

	return 0;
}

void oplus_pmic_nvmem_exit(void)
{
	if (ocp_state_drv_registered) {
		platform_driver_unregister(&pmic_ocp_state_driver);
		ocp_state_drv_registered = false;
	}
	if (pon_log_drv_registered) {
		platform_driver_unregister(&pmic_pon_log_driver);
		pon_log_drv_registered = false;
	}
}
