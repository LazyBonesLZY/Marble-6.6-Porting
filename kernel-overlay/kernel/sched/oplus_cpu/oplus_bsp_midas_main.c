// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble Midas v2 character device (/dev/midas_dev) and /proc/midas telemetry.
 * Linux 6.6.165 compatible (1-arg class_create, vmalloc_user + remap_vmalloc_range,
 * clean teardown, safe compat ioctl & bounds checking).
 */
#include <linux/compat.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include "midas_internal.h"

#define MIDAS_IOCTL_BASE		'm'
#define MIDAS_IOCTL_GET_TIME_IN_STATE	_IOR(MIDAS_IOCTL_BASE, 0x1, unsigned int)
#define MIDAS_IOCTL_GET_VERSION		_IOR(MIDAS_IOCTL_BASE, 0x5, int)
#define MIDAS_IOCTL_SET_MMAP_TYPE	_IOW(MIDAS_IOCTL_BASE, 0x6, int)
#define MIDAS_IOCTL_GET_MEMINFO		_IOR(MIDAS_IOCTL_BASE, 0x7, int)
#define MIDAS_IOCTL_GET_TOTALMEM	_IOR(MIDAS_IOCTL_BASE, 0x8, unsigned long)
#define MIDAS_IOCTL_GET_OCH		_IOW(MIDAS_IOCTL_BASE, 0x9, int)
#ifdef CONFIG_COMPAT
#define MIDAS_IOCTL_GET_TOTALMEM32	_IOR(MIDAS_IOCTL_BASE, 0x8, u32)
#endif

#define MIDAS_KDATA_MAX			128U

struct midas_dev_ctx {
	dev_t devno;
	struct cdev cdev;
	struct class *class;
	struct device *device;
	bool cdev_added;
};

static struct midas_dev_ctx midas_dev;
static struct proc_dir_entry *midas_proc_dir;
static struct proc_dir_entry *midas_ver_entry;

bool midas_privileged(void)
{
	kuid_t uid = current_uid();

	return uid_eq(uid, GLOBAL_ROOT_UID) ||
	       uid_eq(uid, KUIDT_INIT(1000));
}

static size_t midas_mmap_bytes_for_type(int type)
{
	switch (type) {
	case MMAP_CPU:
		return PAGE_ALIGN(sizeof(struct midas_cpu_mmap_pool));
	case MMAP_MEM:
		return PAGE_ALIGN(sizeof(struct midas_mem_mmap_data));
	case MMAP_OCH:
		return PAGE_ALIGN(sizeof(struct midas_cpu_och_data));
	default:
		return 0;
	}
}

static int midas_ioctl_get_version(void *kdata, struct midas_priv_info *info)
{
	*(int *)kdata = MIDAS_DEV_VERSION;
	return 0;
}

static int midas_ioctl_set_mmap_type(void *kdata, struct midas_priv_info *info)
{
	int type = *(int *)kdata;

	if (type < 0 || type >= MMAP_TYPE_MAX)
		return -EINVAL;
	mutex_lock(&info->lock);
	if (info->mmap_addr) {
		mutex_unlock(&info->lock);
		return -EBUSY;
	}
	info->type = type;
	mutex_unlock(&info->lock);
	return 0;
}

static long midas_dev_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct midas_priv_info *info = filp->private_data;
	unsigned int nr = _IOC_NR(cmd);
	unsigned int in_sz = (cmd & IOC_IN) ? _IOC_SIZE(cmd) : 0;
	unsigned int out_sz = (cmd & IOC_OUT) ? _IOC_SIZE(cmd) : 0;
	u64 kbuf[MIDAS_KDATA_MAX / sizeof(u64)] = {};
	int ret = -ENOTTY;

	if (!info)
		return -EINVAL;
	if (_IOC_TYPE(cmd) != MIDAS_IOCTL_BASE)
		return -ENOTTY;
	if (in_sz > MIDAS_KDATA_MAX || out_sz > MIDAS_KDATA_MAX)
		return -EINVAL;
	if (in_sz && copy_from_user(kbuf, (void __user *)arg, in_sz))
		return -EFAULT;

	switch (nr) {
	case 0x1:
		if (cmd != MIDAS_IOCTL_GET_TIME_IN_STATE)
			return -ENOTTY;
		ret = midas_ioctl_get_time_in_state(kbuf, info);
		break;
	case 0x5:
		if (cmd != MIDAS_IOCTL_GET_VERSION)
			return -ENOTTY;
		ret = midas_ioctl_get_version(kbuf, info);
		break;
	case 0x6:
		if (cmd != MIDAS_IOCTL_SET_MMAP_TYPE)
			return -ENOTTY;
		ret = midas_ioctl_set_mmap_type(kbuf, info);
		break;
	case 0x7:
		if (cmd != MIDAS_IOCTL_GET_MEMINFO)
			return -ENOTTY;
		ret = midas_ioctl_get_meminfo(kbuf, info);
		break;
	case 0x8:
		if (cmd != MIDAS_IOCTL_GET_TOTALMEM)
			return -ENOTTY;
		ret = midas_ioctl_get_totalmem(kbuf, info);
		break;
	case 0x9:
		if (cmd != MIDAS_IOCTL_GET_OCH)
			return -ENOTTY;
		ret = midas_ioctl_get_och(kbuf, info);
		break;
	default:
		return -ENOTTY;
	}
	if (!ret && out_sz && copy_to_user((void __user *)arg, kbuf, out_sz))
		return -EFAULT;
	return ret;
}

#ifdef CONFIG_COMPAT
static long midas_dev_compat_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	if (cmd == MIDAS_IOCTL_GET_TOTALMEM32) {
		unsigned long total_kb = 0;
		u32 val32;

		if (!filp->private_data)
			return -EINVAL;
		midas_ioctl_get_totalmem(&total_kb, filp->private_data);
		val32 = (u32)min_t(unsigned long, total_kb, U32_MAX);
		return copy_to_user(compat_ptr(arg), &val32, sizeof(val32)) ? -EFAULT : 0;
	}
	if (cmd == MIDAS_IOCTL_GET_TOTALMEM)
		return -ENOTTY;
	return midas_dev_ioctl(filp, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static int midas_dev_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct midas_priv_info *info = filp->private_data;
	unsigned long req_size;
	size_t alloc_size;
	void *addr;
	int ret;

	if (!info)
		return -EINVAL;
	if (vma->vm_pgoff)
		return -EINVAL;
	req_size = vma->vm_end - vma->vm_start;

	mutex_lock(&info->lock);
	alloc_size = midas_mmap_bytes_for_type(info->type);
	if (!alloc_size || req_size > alloc_size) {
		mutex_unlock(&info->lock);
		return -EINVAL;
	}
	if (!info->mmap_addr) {
		addr = vmalloc_user(alloc_size);
		if (!addr) {
			mutex_unlock(&info->lock);
			return -ENOMEM;
		}
		info->mmap_addr = addr;
		info->mmap_size = alloc_size;
	}
	ret = remap_vmalloc_range(vma, info->mmap_addr, 0);
	mutex_unlock(&info->lock);
	return ret;
}

static int midas_dev_open(struct inode *inode, struct file *filp)
{
	struct midas_priv_info *info;

	if (!midas_privileged())
		return -EPERM;
	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;
	mutex_init(&info->lock);
	info->type = MMAP_CPU;
	filp->private_data = info;
	return 0;
}

static int midas_dev_release(struct inode *inode, struct file *filp)
{
	struct midas_priv_info *info = filp->private_data;

	if (info) {
		mutex_lock(&info->lock);
		if (info->mmap_addr) {
			vfree(info->mmap_addr);
			info->mmap_addr = NULL;
			info->mmap_size = 0;
		}
		mutex_unlock(&info->lock);
		kfree(info);
		filp->private_data = NULL;
	}
	return 0;
}

static const struct file_operations midas_fops = {
	.owner = THIS_MODULE,
	.open = midas_dev_open,
	.release = midas_dev_release,
	.unlocked_ioctl = midas_dev_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = midas_dev_compat_ioctl,
#endif
	.mmap = midas_dev_mmap,
	.llseek = noop_llseek,
};

static int midas_ver_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "%d\n", MIDAS_DEV_VERSION);
	return 0;
}

static void midas_cleanup(void)
{
	binder_stats_dev_exit();
	midas_cpu_exit();
	proc_remove(midas_ver_entry);
	midas_ver_entry = NULL;
	proc_remove(midas_proc_dir);
	midas_proc_dir = NULL;
	if (midas_dev.device) {
		device_destroy(midas_dev.class, midas_dev.devno);
		midas_dev.device = NULL;
	}
	if (midas_dev.class) {
		class_destroy(midas_dev.class);
		midas_dev.class = NULL;
	}
	if (midas_dev.cdev_added) {
		cdev_del(&midas_dev.cdev);
		midas_dev.cdev_added = false;
	}
	if (midas_dev.devno) {
		unregister_chrdev_region(midas_dev.devno, MIDAS_MAX_DEVS);
		midas_dev.devno = 0;
	}
}

static int __init midas_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&midas_dev.devno, 0, MIDAS_MAX_DEVS, "midas_dev");
	if (ret)
		return ret;
	cdev_init(&midas_dev.cdev, &midas_fops);
	midas_dev.cdev.owner = THIS_MODULE;
	ret = cdev_add(&midas_dev.cdev, midas_dev.devno, MIDAS_MAX_DEVS);
	if (ret)
		goto fail;
	midas_dev.cdev_added = true;

	midas_dev.class = class_create("midas");
	if (IS_ERR(midas_dev.class)) {
		ret = PTR_ERR(midas_dev.class);
		midas_dev.class = NULL;
		goto fail;
	}
	midas_dev.device = device_create(midas_dev.class, NULL, midas_dev.devno,
					 NULL, "midas_dev");
	if (IS_ERR(midas_dev.device)) {
		ret = PTR_ERR(midas_dev.device);
		midas_dev.device = NULL;
		goto fail;
	}

	midas_proc_dir = proc_mkdir("midas", NULL);
	if (!midas_proc_dir) {
		ret = -ENOMEM;
		goto fail;
	}
	midas_ver_entry = proc_create_single("version", 0440, midas_proc_dir, midas_ver_show);
	if (!midas_ver_entry) {
		ret = -ENOMEM;
		goto fail;
	}
	proc_set_user(midas_ver_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	ret = midas_cpu_init(midas_proc_dir);
	if (ret)
		goto fail;
	ret = binder_stats_dev_init();
	if (ret)
		goto fail;
	return 0;

fail:
	midas_cleanup();
	return ret;
}

module_init(midas_init);
module_exit(midas_cleanup);
MODULE_SOFTDEP("pre: sched-walt");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Marble Midas v2 per-UID and per-cluster energy/runtime telemetry");
