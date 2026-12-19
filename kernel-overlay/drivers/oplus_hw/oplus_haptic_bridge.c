// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus haptic compatibility bridge backed by Marble's real Awinic
 * AW8622x/AW8624/AW86927/AW8697 driver via SRCU ops.
 * Does not touch or collide with /sys/class/leds/vibrator/.
 */
#include <linux/cred.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/marble_hw_bridge.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>

static struct proc_dir_entry *haptic_proc_dir;
static struct class *haptic_fb_class;
static struct device *haptic_fb_dev;

static bool haptic_proc_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, KUIDT_INIT(1000));
}

static ssize_t haptic_read_chip_name(char *buf, size_t size)
{
	char name[32];
	int ret;

	ret = marble_haptic_op_read(MARBLE_HAPTIC_PARAM_MAX, NULL,
				    name, sizeof(name));
	if (ret)
		return ret;
	return scnprintf(buf, size, "%s\n", name);
}

static ssize_t haptic_read_param_str(enum marble_haptic_param param,
				     char *buf, size_t size)
{
	int val = 0, ret;

	ret = marble_haptic_op_read(param, &val, NULL, 0);
	if (ret)
		return ret;
	if (param == MARBLE_HAPTIC_VMAX || param == MARBLE_HAPTIC_GAIN)
		return scnprintf(buf, size, "0x%02X\n", (unsigned int)val);
	return scnprintf(buf, size, "%d\n", val);
}

static ssize_t haptic_write_param_str(enum marble_haptic_param param,
				      const char *text)
{
	unsigned int val = 0;
	int ret;

	ret = kstrtouint(text, 0, &val);
	if (ret)
		return ret;
	return marble_haptic_op_write(param, val);
}

static ssize_t haptic_proc_chip_read(struct file *file, char __user *buf,
				     size_t count, loff_t *pos)
{
	char line[40];
	ssize_t len;

	len = haptic_read_chip_name(line, sizeof(line));
	if (len < 0)
		return len;
	return simple_read_from_buffer(buf, count, pos, line, len);
}

static const struct proc_ops haptic_proc_chip_ops = {
	.proc_read = haptic_proc_chip_read,
	.proc_lseek = default_llseek,
};

struct haptic_proc_desc {
	const char *name;
	umode_t mode;
	enum marble_haptic_param param;
	bool writable;
};

static const struct haptic_proc_desc haptic_proc_nodes[] = {
	{ "vmax", 0660, MARBLE_HAPTIC_VMAX, true },
	{ "gain", 0660, MARBLE_HAPTIC_GAIN, true },
	{ "f0", 0444, MARBLE_HAPTIC_F0, false },
	{ "rtp", 0660, MARBLE_HAPTIC_RTP, true },
	{ "waveform_index", 0660, MARBLE_HAPTIC_INDEX, true },
	{ "activate_mode", 0660, MARBLE_HAPTIC_ACTIVATE_MODE, true },
	{ "lra_resistance", 0444, MARBLE_HAPTIC_LRA_RESISTANCE, false },
};

static ssize_t haptic_proc_param_read(struct file *file, char __user *buf,
				      size_t count, loff_t *pos)
{
	const struct haptic_proc_desc *desc = pde_data(file_inode(file));
	char line[32];
	ssize_t len;

	if (!desc)
		return -ENODEV;
	len = haptic_read_param_str(desc->param, line, sizeof(line));
	if (len < 0)
		return len;
	return simple_read_from_buffer(buf, count, pos, line, len);
}

static ssize_t haptic_proc_param_write(struct file *file,
				       const char __user *buf,
				       size_t count, loff_t *pos)
{
	const struct haptic_proc_desc *desc = pde_data(file_inode(file));
	char text[32];
	int ret;

	if (!desc || !desc->writable)
		return -EACCES;
	if (!haptic_proc_privileged())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';

	ret = haptic_write_param_str(desc->param, strim(text));
	return ret ? ret : (ssize_t)count;
}

static const struct proc_ops haptic_proc_ro_ops = {
	.proc_read = haptic_proc_param_read,
	.proc_lseek = default_llseek,
};

static const struct proc_ops haptic_proc_rw_ops = {
	.proc_read = haptic_proc_param_read,
	.proc_write = haptic_proc_param_write,
	.proc_lseek = default_llseek,
};

static ssize_t chip_name_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	char name[32];
	int ret;

	ret = marble_haptic_op_read(MARBLE_HAPTIC_PARAM_MAX, NULL,
				    name, sizeof(name));
	if (ret)
		return ret;
	return sysfs_emit(buf, "%s\n", name);
}
static DEVICE_ATTR_RO(chip_name);

#define HAPTIC_SYSFS_RO(_name, _param)					\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	int val = 0, ret;						\
	ret = marble_haptic_op_read(_param, &val, NULL, 0);		\
	if (ret)							\
		return ret;						\
	return sysfs_emit(buf, "%d\n", val);				\
}									\
static DEVICE_ATTR_RO(_name)

#define HAPTIC_SYSFS_RW(_name, _param, _hex)				\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	int val = 0, ret;						\
	ret = marble_haptic_op_read(_param, &val, NULL, 0);		\
	if (ret)							\
		return ret;						\
	return _hex ? sysfs_emit(buf, "0x%02X\n", (unsigned int)val) :	\
		      sysfs_emit(buf, "%d\n", val);			\
}									\
static ssize_t _name##_store(struct device *dev,			\
			     struct device_attribute *attr,		\
			     const char *buf, size_t count)		\
{									\
	int ret = haptic_write_param_str(_param, buf);			\
	return ret ? ret : (ssize_t)count;				\
}									\
static DEVICE_ATTR(_name, 0660, _name##_show, _name##_store)

HAPTIC_SYSFS_RW(vmax, MARBLE_HAPTIC_VMAX, true);
HAPTIC_SYSFS_RW(gain, MARBLE_HAPTIC_GAIN, true);
HAPTIC_SYSFS_RO(f0, MARBLE_HAPTIC_F0);
HAPTIC_SYSFS_RW(rtp, MARBLE_HAPTIC_RTP, false);
HAPTIC_SYSFS_RW(waveform_index, MARBLE_HAPTIC_INDEX, false);
HAPTIC_SYSFS_RW(activate_mode, MARBLE_HAPTIC_ACTIVATE_MODE, false);
HAPTIC_SYSFS_RO(lra_resistance, MARBLE_HAPTIC_LRA_RESISTANCE);

static struct attribute *haptic_fb_attrs[] = {
	&dev_attr_chip_name.attr,
	&dev_attr_vmax.attr,
	&dev_attr_gain.attr,
	&dev_attr_f0.attr,
	&dev_attr_rtp.attr,
	&dev_attr_waveform_index.attr,
	&dev_attr_activate_mode.attr,
	&dev_attr_lra_resistance.attr,
	NULL,
};
ATTRIBUTE_GROUPS(haptic_fb);

static int __init oplus_haptic_bridge_init(void)
{
	struct proc_dir_entry *ent;
	size_t i;
	int ret;

	haptic_proc_dir = proc_mkdir("oplus_haptic", NULL);
	if (!haptic_proc_dir)
		return -ENOMEM;

	ent = proc_create("chip_name", 0444, haptic_proc_dir,
			  &haptic_proc_chip_ops);
	if (!ent) {
		ret = -ENOMEM;
		goto err_proc;
	}

	for (i = 0; i < ARRAY_SIZE(haptic_proc_nodes); i++) {
		const struct haptic_proc_desc *d = &haptic_proc_nodes[i];

		ent = proc_create_data(d->name, d->mode, haptic_proc_dir,
				       d->writable ? &haptic_proc_rw_ops :
						     &haptic_proc_ro_ops,
				       (void *)d);
		if (!ent) {
			ret = -ENOMEM;
			goto err_proc;
		}
		if (d->writable)
			proc_set_user(ent, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	}

	haptic_fb_class = class_create("haptic_feedback");
	if (IS_ERR(haptic_fb_class)) {
		ret = PTR_ERR(haptic_fb_class);
		haptic_fb_class = NULL;
		goto err_proc;
	}

	haptic_fb_dev = device_create_with_groups(haptic_fb_class, NULL, 0,
						  NULL, haptic_fb_groups,
						  "haptic_feedback");
	if (IS_ERR(haptic_fb_dev)) {
		ret = PTR_ERR(haptic_fb_dev);
		haptic_fb_dev = NULL;
		goto err_class;
	}

	return 0;

err_class:
	class_destroy(haptic_fb_class);
	haptic_fb_class = NULL;
err_proc:
	proc_remove(haptic_proc_dir);
	haptic_proc_dir = NULL;
	return ret;
}
module_init(oplus_haptic_bridge_init);

static void __exit oplus_haptic_bridge_exit(void)
{
	if (haptic_fb_dev) {
		device_unregister(haptic_fb_dev);
		haptic_fb_dev = NULL;
	}
	if (haptic_fb_class) {
		class_destroy(haptic_fb_class);
		haptic_fb_class = NULL;
	}
	proc_remove(haptic_proc_dir);
	haptic_proc_dir = NULL;
}
module_exit(oplus_haptic_bridge_exit);

MODULE_DESCRIPTION("OPlus haptic compatibility bridge for Marble Awinic drivers");
MODULE_LICENSE("GPL");
