// SPDX-License-Identifier: GPL-2.0
/*
 * 32-bit syscall support for the Tango binary translator (Marble Linux 6.6).
 * Registers /dev/tango32 misc device only; no /proc entries created.
 */
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/dirent.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/preempt.h>
#ifdef CONFIG_ARM64
#include <asm/sysreg.h>
#include <clocksource/arm_arch_timer.h>
#endif
#include <linux/rwsem.h>
#include <linux/sched/signal.h>
#include <linux/string.h>
#include <linux/thread_info.h>
#include <linux/uaccess.h>

#include "tango32.h"

static bool is_32bit(void)
{
	return test_thread_flag(TIF_32BIT);
}

static void set_32bit(bool val)
{
#ifdef CONFIG_ARM64
	unsigned long tls;

	preempt_disable();
	tls = read_sysreg(tpidr_el0);
	if (val) {
		current->thread.uw.tp_value = tls;
		current->thread.uw.tp2_value = tls;
		set_thread_flag(TIF_32BIT);
	} else {
		clear_thread_flag(TIF_32BIT);
		current->thread.uw.tp_value = tls;
		write_sysreg(0, tpidrro_el0);
		if (IS_ENABLED(CONFIG_ARM64_ERRATUM_1418040))
			sysreg_clear_set(cntkctl_el1, 0,
					 ARCH_TIMER_USR_VCT_ACCESS_EN);
	}
	preempt_enable();
#else
	if (val)
		set_thread_flag(TIF_32BIT);
	else
		clear_thread_flag(TIF_32BIT);
#endif
}

static long tango32_get_version(struct tango32_abi_version __user *argp)
{
	struct tango32_abi_version abi = {
		.major = TANGO32_ABI_MAJOR,
		.minor = TANGO32_ABI_MINOR,
	};
	bool compat;

	set_32bit(true);
	compat = in_compat_syscall();
	set_32bit(false);

	if (!compat)
		return -EIO;

	if (copy_to_user(argp, &abi, sizeof(abi)))
		return -EFAULT;

	return 0;
}

static int validate_mm_fields(const struct tango32_mm *mm_fields)
{
	unsigned long mmap_max_addr = TASK_SIZE;
	unsigned long mmap_min_addr = PAGE_SIZE;
	static const unsigned char offsets[] = {
		offsetof(struct tango32_mm, start_code),
		offsetof(struct tango32_mm, end_code),
		offsetof(struct tango32_mm, start_data),
		offsetof(struct tango32_mm, end_data),
		offsetof(struct tango32_mm, start_brk),
		offsetof(struct tango32_mm, brk),
		offsetof(struct tango32_mm, start_stack),
		offsetof(struct tango32_mm, arg_start),
		offsetof(struct tango32_mm, arg_end),
		offsetof(struct tango32_mm, env_start),
		offsetof(struct tango32_mm, env_end),
	};
	long retval = -EINVAL;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(offsets); i++) {
		u64 val = *(const u64 *)((const char *)mm_fields + offsets[i]);

		if ((unsigned long)val >= mmap_max_addr ||
		    (unsigned long)val < mmap_min_addr)
			return -EINVAL;
	}

#define __prctl_check_order(__m1, __op, __m2) \
	(((unsigned long)mm_fields->__m1 __op (unsigned long)mm_fields->__m2) ? 0 : -EINVAL)
	retval = __prctl_check_order(start_code, <, end_code);
	retval |= __prctl_check_order(start_data, <=, end_data);
	retval |= __prctl_check_order(start_brk, <=, brk);
	retval |= __prctl_check_order(arg_start, <=, arg_end);
	retval |= __prctl_check_order(env_start, <=, env_end);
#undef __prctl_check_order
	if (retval)
		return -EINVAL;

	if (check_data_rlimit(rlimit(RLIMIT_DATA), mm_fields->brk,
			      mm_fields->start_brk, mm_fields->end_data,
			      mm_fields->start_data))
		return -EINVAL;

	return 0;
}

static long tango32_set_mm(struct tango32_mm __user *argp)
{
	struct mm_struct *mm = current->mm;
	unsigned long user_auxv[AT_VECTOR_SIZE];
	struct tango32_mm mm_fields;
	long retval;

	BUILD_BUG_ON(sizeof(user_auxv) != sizeof(mm->saved_auxv));

	if (copy_from_user(&mm_fields, argp, sizeof(mm_fields)))
		return -EFAULT;

	retval = validate_mm_fields(&mm_fields);
	if (retval)
		return retval;

	if (mm_fields.auxv_size) {
		if (!mm_fields.auxv ||
		    mm_fields.auxv_size > sizeof(mm->saved_auxv))
			return -EINVAL;

		memset(user_auxv, 0, sizeof(user_auxv));
		if (copy_from_user(user_auxv,
				   (const void __user *)(uintptr_t)mm_fields.auxv,
				   mm_fields.auxv_size))
			return -EFAULT;

		user_auxv[AT_VECTOR_SIZE - 2] = AT_NULL;
		user_auxv[AT_VECTOR_SIZE - 1] = AT_NULL;
	}

	if (fatal_signal_pending(current))
		return -EINTR;

	/* Take write lock to serialize mm->saved_auxv updates against readers. */
	down_write(&mm->mmap_lock);

	spin_lock(&mm->arg_lock);
	mm->start_code = mm_fields.start_code;
	mm->end_code = mm_fields.end_code;
	mm->start_data = mm_fields.start_data;
	mm->end_data = mm_fields.end_data;
	mm->start_brk = mm_fields.start_brk;
	mm->brk = mm_fields.brk;
	mm->start_stack = mm_fields.start_stack;
	mm->arg_start = mm_fields.arg_start;
	mm->arg_end = mm_fields.arg_end;
	mm->env_start = mm_fields.env_start;
	mm->env_end = mm_fields.env_end;
	spin_unlock(&mm->arg_lock);

	if (mm_fields.auxv_size)
		memcpy(mm->saved_auxv, user_auxv, sizeof(user_auxv));

	up_write(&mm->mmap_lock);
	return 0;
}

static long tango32_set_mmap_base(unsigned long arg)
{
	unsigned long mmap_max_addr = TASK_SIZE;
	unsigned long mmap_min_addr = 0x10000000UL;
	struct mm_struct *mm = current->mm;

	if (arg >= mmap_max_addr || arg <= mmap_min_addr)
		return -EINVAL;

	if (fatal_signal_pending(current))
		return -EINTR;

	/* down_write_killable is trimmed from Module.symvers under GKI. */
	down_write(&mm->mmap_lock);
	mm->mmap_base = arg;
	up_write(&mm->mmap_lock);

	return 0;
}

static long tango32_compat_ioctl(struct tango32_compat_ioctl __user *argp)
{
	struct tango32_compat_ioctl args;
	struct fd f;
	long retval;

	/*
	 * security_file_ioctl is trimmed from GKI Module.symvers while SELinux
	 * is enabled. Require CAP_SYS_ADMIN here so /dev/tango32 cannot be
	 * used to bypass SELinux ioctl checks.
	 */
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	f = fdget(args.fd);
	if (!f.file)
		return -EBADF;

	set_32bit(true);

	retval = -ENOIOCTLCMD;
	if (f.file->f_op && f.file->f_op->compat_ioctl)
		retval = f.file->f_op->compat_ioctl(f.file, args.cmd, args.arg);

	set_32bit(false);
	fdput(f);
	return retval;
}

static long
tango32_compat_set_robust_list(struct tango32_compat_robust_list __user *argp)
{
	struct tango32_compat_robust_list args;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	if (args.len != sizeof(*current->compat_robust_list))
		return -EINVAL;

	current->compat_robust_list = compat_ptr(args.head);
	return 0;
}

static long
tango32_compat_get_robust_list(struct tango32_compat_robust_list __user *argp)
{
	struct tango32_compat_robust_list out;

	out.head = ptr_to_compat(current->compat_robust_list);
	out.len = sizeof(*current->compat_robust_list);

	if (copy_to_user(argp, &out, sizeof(out)))
		return -EFAULT;

	return 0;
}

static int verify_dirent_name(const char *name, int len)
{
	if (len <= 0 || len >= PATH_MAX)
		return -EIO;
	if (memchr(name, '/', len))
		return -EIO;
	return 0;
}

struct getdents_callback64 {
	struct dir_context ctx;
	struct linux_dirent64 __user *current_dir;
	int prev_reclen;
	int count;
	int error;
};

static bool filldir64(struct dir_context *ctx, const char *name, int namlen,
		      loff_t offset, u64 ino, unsigned int d_type)
{
	struct linux_dirent64 __user *dirent, *prev;
	struct getdents_callback64 *buf =
		container_of(ctx, struct getdents_callback64, ctx);
	int reclen = ALIGN(offsetof(struct linux_dirent64, d_name) + namlen + 1,
			   sizeof(u64));
	int prev_reclen;

	buf->error = verify_dirent_name(name, namlen);
	if (unlikely(buf->error))
		return false;

	buf->error = -EINVAL;
	if (reclen > buf->count)
		return false;

	prev_reclen = buf->prev_reclen;
	if (prev_reclen && signal_pending(current))
		return false;

	dirent = buf->current_dir;
	if (prev_reclen) {
		prev = (struct linux_dirent64 __user *)((char __user *)dirent -
							prev_reclen);
		if (put_user(offset, &prev->d_off))
			goto efault;
	} else {
		if (put_user(offset, &dirent->d_off))
			goto efault;
	}

	if (put_user(ino, &dirent->d_ino) ||
	    put_user(reclen, &dirent->d_reclen) ||
	    put_user(d_type, &dirent->d_type) ||
	    copy_to_user(dirent->d_name, name, namlen) ||
	    put_user(0, dirent->d_name + namlen))
		goto efault;

	buf->prev_reclen = reclen;
	buf->current_dir = (struct linux_dirent64 __user *)((char __user *)dirent +
							    reclen);
	buf->count -= reclen;
	return true;

efault:
	buf->error = -EFAULT;
	return false;
}

static struct fd my_fdget_pos(unsigned int fd)
{
	struct fd f = fdget(fd);

	if (f.file && (f.file->f_mode & FMODE_ATOMIC_POS) &&
	    file_count(f.file) > 1) {
		f.flags |= FDPUT_POS_UNLOCK;
		mutex_lock(&f.file->f_pos_lock);
	}
	return f;
}

static void my_fdput_pos(struct fd f)
{
	if (f.flags & FDPUT_POS_UNLOCK)
		mutex_unlock(&f.file->f_pos_lock);
	fdput(f);
}

static long
tango32_compat_getdents64(struct tango32_compat_getdents64 __user *argp)
{
	struct tango32_compat_getdents64 args;
	struct getdents_callback64 buf = {};
	struct inode *inode;
	struct fd f;
	int error;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	if (args.count == 0 || args.count > INT_MAX)
		return -EINVAL;

	f = my_fdget_pos(args.fd);
	if (!f.file)
		return -EBADF;

	if (!(f.file->f_mode & FMODE_READ)) {
		error = -EBADF;
		goto out_putf;
	}

	if (!f.file->f_op || !f.file->f_op->iterate_shared) {
		error = -ENOTDIR;
		goto out_putf;
	}

	inode = file_inode(f.file);
	set_32bit(true);

	/*
	 * iterate_dir is trimmed from GKI Module.symvers, so invoke
	 * iterate_shared directly under i_rwsem shared lock on an already-open
	 * readable directory fd.
	 */
	error = down_read_interruptible(&inode->i_rwsem);
	if (error)
		goto out_clear32;

	error = -ENOENT;
	if (!IS_DEADDIR(inode)) {
		buf.ctx.actor = filldir64;
		buf.ctx.pos = f.file->f_pos;
		buf.count = (int)args.count;
		buf.current_dir = (struct linux_dirent64 __user *)(uintptr_t)args.dirp;

		error = f.file->f_op->iterate_shared(f.file, &buf.ctx);
		f.file->f_pos = buf.ctx.pos;
		if (error >= 0)
			error = buf.error;
		if (buf.prev_reclen) {
			struct linux_dirent64 __user *lastdirent;
			typeof(lastdirent->d_off) d_off = buf.ctx.pos;

			lastdirent = (struct linux_dirent64 __user *)(
				(char __user *)buf.current_dir - buf.prev_reclen);
			if (put_user(d_off, &lastdirent->d_off))
				error = -EFAULT;
			else
				error = (int)args.count - buf.count;
		}
	}

	up_read(&inode->i_rwsem);
out_clear32:
	set_32bit(false);
out_putf:
	my_fdput_pos(f);
	return error;
}

static long tango32_compat_lseek(struct tango32_compat_lseek __user *argp)
{
	struct tango32_compat_lseek args;
	loff_t offset;
	long retval;
	struct fd f;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	if (args.whence > SEEK_MAX)
		return -EINVAL;

	f = my_fdget_pos(args.fd);
	if (!f.file)
		return -EBADF;

	if (!(f.file->f_mode & FMODE_LSEEK) ||
	    !f.file->f_op || !f.file->f_op->llseek) {
		retval = -ESPIPE;
		goto out_putf;
	}

	set_32bit(true);
	/* vfs_llseek is trimmed from GKI Module.symvers; mirror it directly. */
	offset = f.file->f_op->llseek(f.file, (loff_t)args.offset,
				      (int)args.whence);
	set_32bit(false);

	if (offset < 0) {
		retval = (long)offset;
		goto out_putf;
	}

	args.result = (u64)offset;
	if (copy_to_user(argp, &args, sizeof(args)))
		retval = -EFAULT;
	else
		retval = 0;

out_putf:
	my_fdput_pos(f);
	return retval;
}

static long tango32_ioctl(struct file *filp, unsigned int cmd,
			  unsigned long arg)
{
	void __user *argp = (void __user *)arg;

	if (is_32bit())
		return -EINVAL;

	switch (cmd) {
	case TANGO32_GET_VERSION:
		return tango32_get_version(argp);
	case TANGO32_SET_MM:
		return tango32_set_mm(argp);
	case TANGO32_SET_MMAP_BASE:
		return tango32_set_mmap_base(arg);
	case TANGO32_COMPAT_IOCTL:
		return tango32_compat_ioctl(argp);
	case TANGO32_COMPAT_SET_ROBUST_LIST:
		return tango32_compat_set_robust_list(argp);
	case TANGO32_COMPAT_GET_ROBUST_LIST:
		return tango32_compat_get_robust_list(argp);
	case TANGO32_COMPAT_GETDENTS64:
		return tango32_compat_getdents64(argp);
	case TANGO32_COMPAT_LSEEK:
		return tango32_compat_lseek(argp);
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations tango32_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= tango32_ioctl,
};

static struct miscdevice tango32_device = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "tango32",
	.fops	= &tango32_fops,
	.mode	= 0666,
};

module_misc_device(tango32_device);

MODULE_ALIAS("tango32");
MODULE_DESCRIPTION("32-bit syscall support for the Tango binary translator");
MODULE_AUTHOR("Amanieu d'Antras / Marble Linux 6.6 port");
MODULE_LICENSE("GPL");
