// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus ORDUMP (Fulldump Back 2.0) sysfs and parameter interface.
 * Provides /sys/kernel/ordump/{lbaooo,debug_magic,enable,smem_status} with
 * safe fallback when SMEM_OPLUS_RDUMP is absent or undersized.
 */

#define pr_fmt(fmt) "oplus_ordump: " fmt

#include <linux/capability.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/soc/qcom/smem.h>
#include <linux/sysfs.h>

#include "dump_reason_internal.h"

#define ORDUMP_EN_MAGIC		69

struct dump_lbaooo {
	unsigned long lbaooo;
	unsigned int enable;
	int debug_magic;
};

static DEFINE_MUTEX(ordump_lock);
static unsigned long ordump_output_lbaooo;
static int debug_magic;
static struct kobject *ordump_kobj;

static struct dump_lbaooo *ordump_get_smem(size_t *out_size)
{
	size_t smem_size = 0;
	struct dump_lbaooo *ptr;

#if IS_ENABLED(CONFIG_QCOM_SMEM)
	if (!qcom_smem_is_available())
		return NULL;

	ptr = qcom_smem_get(0, SMEM_OPLUS_RDUMP, &smem_size);
	if (IS_ERR_OR_NULL(ptr) || smem_size < sizeof(*ptr))
		return NULL;

	if (out_size)
		*out_size = smem_size;
	return ptr;
#else
	return NULL;
#endif
}

static void ordump_sync_smem_locked(void)
{
	struct dump_lbaooo *smem;

	smem = ordump_get_smem(NULL);
	if (!smem)
		return;

	if (ordump_output_lbaooo != 0) {
		smem->lbaooo = ordump_output_lbaooo;
		smem->enable = 1;
		smem->debug_magic = debug_magic;
	} else {
		smem->lbaooo = 0;
		smem->enable = 0;
		smem->debug_magic = 0;
	}
}

static int param_set_ordump_lbaooo(const char *val,
				   const struct kernel_param *kp)
{
	unsigned long new_val;
	int ret;

	if (!val)
		return -EINVAL;

	ret = kstrtoul(val, 0, &new_val);
	if (ret)
		return ret;

	mutex_lock(&ordump_lock);
	*(unsigned long *)kp->arg = new_val;
	ordump_sync_smem_locked();
	mutex_unlock(&ordump_lock);

	return 0;
}

static int param_get_ordump_lbaooo(char *buffer,
				   const struct kernel_param *kp)
{
	unsigned long val;

	mutex_lock(&ordump_lock);
	val = *(unsigned long *)kp->arg;
	mutex_unlock(&ordump_lock);

	return scnprintf(buffer, PAGE_SIZE, "%lu\n", val);
}

static const struct kernel_param_ops param_ops_ordump_lbaooo = {
	.set = param_set_ordump_lbaooo,
	.get = param_get_ordump_lbaooo,
};

module_param(debug_magic, int, 0644);
MODULE_PARM_DESC(debug_magic, "ordump debug magic number");

param_check_ulong(lbaooo, &ordump_output_lbaooo);
module_param_cb(lbaooo, &param_ops_ordump_lbaooo, &ordump_output_lbaooo, 0644);
__MODULE_PARM_TYPE(lbaooo, "unsigned long");

static ssize_t lbaooo_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	unsigned long val;

	mutex_lock(&ordump_lock);
	val = ordump_output_lbaooo;
	mutex_unlock(&ordump_lock);

	return sysfs_emit(buf, "%lu\n", val);
}

static ssize_t lbaooo_store(struct kobject *kobj, struct kobj_attribute *attr,
			    const char *buf, size_t count)
{
	unsigned long val;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ret = kstrtoul(buf, 0, &val);
	if (ret)
		return ret;

	mutex_lock(&ordump_lock);
	ordump_output_lbaooo = val;
	ordump_sync_smem_locked();
	mutex_unlock(&ordump_lock);

	return count;
}

static ssize_t debug_magic_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	int val;

	mutex_lock(&ordump_lock);
	val = debug_magic;
	mutex_unlock(&ordump_lock);

	return sysfs_emit(buf, "%d\n", val);
}

static ssize_t debug_magic_store(struct kobject *kobj,
				 struct kobj_attribute *attr,
				 const char *buf, size_t count)
{
	int val;
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	ret = kstrtoint(buf, 0, &val);
	if (ret)
		return ret;

	mutex_lock(&ordump_lock);
	debug_magic = val;
	if (ordump_output_lbaooo != 0)
		ordump_sync_smem_locked();
	mutex_unlock(&ordump_lock);

	return count;
}

static ssize_t enable_show(struct kobject *kobj, struct kobj_attribute *attr,
			   char *buf)
{
	int enabled;

	mutex_lock(&ordump_lock);
	enabled = ordump_output_lbaooo != 0 ? 1 : 0;
	mutex_unlock(&ordump_lock);

	return sysfs_emit(buf, "%d\n", enabled);
}

static ssize_t smem_status_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	size_t smem_size = 0;
	bool avail;

	avail = ordump_get_smem(&smem_size) != NULL;
	return sysfs_emit(buf, "smem=%s size=%zu\n",
			  avail ? "present" : "absent", smem_size);
}

static struct kobj_attribute ordump_lbaooo_attr =
	__ATTR(lbaooo, 0644, lbaooo_show, lbaooo_store);
static struct kobj_attribute ordump_debug_magic_attr =
	__ATTR(debug_magic, 0644, debug_magic_show, debug_magic_store);
static struct kobj_attribute ordump_enable_attr =
	__ATTR(enable, 0444, enable_show, NULL);
static struct kobj_attribute ordump_smem_status_attr =
	__ATTR(smem_status, 0444, smem_status_show, NULL);

static struct attribute *ordump_attrs[] = {
	&ordump_lbaooo_attr.attr,
	&ordump_debug_magic_attr.attr,
	&ordump_enable_attr.attr,
	&ordump_smem_status_attr.attr,
	NULL,
};

static const struct attribute_group ordump_attr_group = {
	.attrs = ordump_attrs,
};

int oplus_ordump_init(void)
{
	struct dump_lbaooo *smem;
	int ret;

	mutex_lock(&ordump_lock);
	smem = ordump_get_smem(NULL);
	if (smem && smem->debug_magic == ORDUMP_EN_MAGIC) {
		debug_magic = 1;
		pr_info("debug_magic enabled from SMEM\n");
	}
	mutex_unlock(&ordump_lock);

	ordump_kobj = kobject_create_and_add("ordump", kernel_kobj);
	if (!ordump_kobj)
		return -ENOMEM;

	ret = sysfs_create_group(ordump_kobj, &ordump_attr_group);
	if (ret) {
		kobject_put(ordump_kobj);
		ordump_kobj = NULL;
		return ret;
	}

	return 0;
}

void oplus_ordump_exit(void)
{
	if (ordump_kobj) {
		sysfs_remove_group(ordump_kobj, &ordump_attr_group);
		kobject_put(ordump_kobj);
		ordump_kobj = NULL;
	}
}
