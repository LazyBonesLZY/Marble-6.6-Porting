// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/sched/signal.h>
#include <linux/security.h>
#include <linux/uaccess.h>
#include <linux/proc_fs.h>
#include <linux/mman.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mm_inline.h>
#include <linux/seq_file.h>
#include <linux/highmem.h>

#include "va_feature_hash.h"
#include "reserve_area.h"


#define STACK_RLIMIT_OVERFFLOW		(32<<20)
#define THRIDPART_APP_UID_LOW_LIMIT	10000UL
#define NS_PER_SEC					(1000000000LLU)
#define TRIGGER_TIME_NS				(300*NS_PER_SEC)

int svm_oom_pid = -1;
unsigned long svm_oom_jiffies = 0;
static int va_feature = RESERVE_FEATURES;

int get_va_feature_value(unsigned int feature)
{
	return READ_ONCE(va_feature) & (feature & ~RESERVE_LOGGING);
}

void get_unmapped_area_from_fragment_pool_handler(void *data, struct mm_struct *mm,
				struct vm_unmapped_area_info *info, unsigned long *addr)
{
	struct va_metadata *va_metadata_tmp = NULL;
	pid_t pid = current->group_leader->pid;
	unsigned long rnd = 0;
	int feat = 0;
	bool found = false;

	/* search in the pid hash table to find metadata */
	rcu_read_lock();
	va_metadata_tmp = oplus_gloom_va_feature_search_hash(pid);
	if (va_metadata_tmp) {
		feat = va_metadata_tmp->va_feature;
		rnd = va_metadata_tmp->va_feature_rnd;
		found = true;
	}
	rcu_read_unlock();

	if (!found) {
		*addr = 0;
		return;
	}
	if ((feat & ANTI_FRAGMENT_AREA) && (info->high_limit == mm->mmap_base)) {
		struct vm_unmapped_area_info info_b;
		unsigned long address = 0;

		switch (info->length) {
		case 4096: case 8192: case 16384: case 32768:
		case 65536: case 131072: case 262144:
			info_b = *info;
			info_b.high_limit = rnd - (SIZE_10M * (ilog2(info->length) - 12));
			info_b.low_limit = rnd - (SIZE_10M * 7);
			info_b.flags = VM_UNMAPPED_AREA_TOPDOWN;
			address = vm_unmapped_area(&info_b);
			if (!offset_in_page(address)) {
				*addr = address;
				return;
			}
			break;
		default:
			break;
		}
		*addr = 0;
	}
}

void get_unmapped_area_exclude_reserved_zone_handler(void *data, struct mm_struct *mm,
				struct vm_unmapped_area_info *info)
{
	struct va_metadata *va_metadata_tmp = NULL;
	pid_t pid = current->group_leader->pid;

	/* search in the pid hash table to find metadata */
	rcu_read_lock();
	va_metadata_tmp = oplus_gloom_va_feature_search_hash(pid);

	if (va_metadata_tmp) {
		if ((va_metadata_tmp->va_feature & RESERVE_AREA) &&
		    info->high_limit > GET_UNMMAPED_AREA_FIRST_LOW_LIMIT)
			info->low_limit = max_t(unsigned long, GET_UNMMAPED_AREA_FIRST_LOW_LIMIT, info->low_limit);
	}
	rcu_read_unlock();
}

void get_unmapped_area_include_reserved_zone_handler(void *data, struct mm_struct *mm,
				struct vm_unmapped_area_info *info, unsigned long *addr)
{
	struct va_metadata *va_metadata_tmp = NULL;
	pid_t pid = current->group_leader->pid;
	bool has_reserve = false;

	/* search in the pid hash table to find metadata */
	rcu_read_lock();
	va_metadata_tmp = oplus_gloom_va_feature_search_hash(pid);
	if (va_metadata_tmp && (va_metadata_tmp->va_feature & RESERVE_AREA))
		has_reserve = true;
	rcu_read_unlock();

	if (has_reserve && offset_in_page(*addr)) {
		info->flags = VM_UNMAPPED_AREA_TOPDOWN;
		info->low_limit = PAGE_SIZE;
		info->high_limit = mm->mmap_base;
		*addr = vm_unmapped_area(info);
	}
}

/* delete the hash item when process exit, add vendor hook in exit_mm() */
void exit_mm_handler(void *data, struct mm_struct *mm)
{
	if (current->pid == current->tgid)
		oplus_gloom_va_feature_delete_hash_and_trigger_event(current->tgid, mm);

	return;
}

static inline bool check_parent_is_zygote(struct task_struct *tsk)
{
	struct task_struct *t;
	bool ret = false;

	rcu_read_lock();
	t = rcu_dereference(tsk->real_parent);
	if (t) {
		const struct cred *tcred = __task_cred(t);

		if (!strcmp(t->comm, "main") && (tcred->uid.val == 0) &&
				(t->parent != NULL) && !strcmp(t->parent->comm, "init"))
			ret = true;
	}
	rcu_read_unlock();
	return ret;
}

static ssize_t va_feature_write(struct file *file,
		const char __user *buff, size_t len, loff_t *ppos)
{
	char kbuf[12] = {'0'};
	long val;
	int ret;

	if (len > 11)
		len = 11;

	if (copy_from_user(&kbuf, buff, len))
		return -EFAULT;
	kbuf[len] = '\0';

	ret = kstrtol(kbuf, 16, &val);
	if (ret)
		return -EINVAL;

	WRITE_ONCE(va_feature, (int)(val & RESERVE_FEATURES));
	return len;
}

static ssize_t va_feature_read(struct file *file,
		char __user *buffer, size_t count, loff_t *off)
{
	char kbuf[16];
	int len;

	len = scnprintf(kbuf, sizeof(kbuf), "%#x\n", READ_ONCE(va_feature));
	return simple_read_from_buffer(buffer, count, off, kbuf, len);
}

static const struct proc_ops proc_va_feature_ops = {
	.proc_read		= va_feature_read,
	.proc_write		= va_feature_write,
	.proc_lseek		= default_llseek,
};

int create_reserved_area_enable_proc(struct proc_dir_entry *parent)
{
	if (parent && proc_create("va_feature", S_IRUSR|S_IWUSR,
				parent, &proc_va_feature_ops)) {
		pr_info("gloom register va_feature interface succeed!\n");
		return 0;
	}
	pr_err("gloom register va_feature interface failed!\n");
	return -ENOMEM;
}

#if 1 /* trigger_svm_oom_event always built on Marble 6.6 */
void trigger_svm_oom_event(struct va_metadata *data, struct mm_struct *mm,
				bool brk_risk, bool is_locked)
{
	int len = 0;
	int oom = 0;
	int res = 0;
	int over_time = 0;
	int change_stack = 0;
	struct rlimit *rlim;
	unsigned long long current_time_ns;
	char *svm_oom_msg = NULL;
	unsigned int uid = (unsigned int)(current_uid().val);

	if (!((READ_ONCE(va_feature) & RESERVE_LOGGING) &&
				(current->pid == current->tgid) &&
				is_compat_task() &&
				check_parent_is_zygote(current) &&
				(uid >= THRIDPART_APP_UID_LOW_LIMIT)))
		return;

	svm_oom_msg = (char*)kmalloc(128, GFP_KERNEL);
	if (!svm_oom_msg)
		return;

	if (is_locked) {
		if (data->va_feature & RESERVE_AREA)
			res = 1;
	} else {
		down_read(&mm->mmap_lock);
		if (data->va_feature & RESERVE_AREA)
			res = 1;
		up_read(&mm->mmap_lock);
	}

	if ((READ_ONCE(svm_oom_pid) == current->pid) &&
			time_after_eq((READ_ONCE(svm_oom_jiffies) + 15 * HZ), jiffies)) {
		WRITE_ONCE(svm_oom_pid, -1);
		oom = 1;
	}
	rlim = current->signal->rlim + RLIMIT_STACK;
	if (rlim->rlim_cur > STACK_RLIMIT_OVERFFLOW || brk_risk)
		change_stack = 1;

	if (change_stack) {
		len = scnprintf(svm_oom_msg, 128,
				"{\"version\":1, \"size\":%ld, \"uid\":%u, \"type\":\"%s,%s,%s\"}",
				(long)rlim->rlim_cur, uid,
				(oom ? "oom" : "no_oom"),
				(res ? "res" : "no_res"),
				(brk_risk ? "brk" : "no_brk"));
		svm_oom_msg[len] = '\0';
#if IS_ENABLED(CONFIG_OPLUS_FEATURE_CPU_JANKINFO)
		ohm_action_trig_with_msg(OHM_RLIMIT_MON, svm_oom_msg);
#endif
		kfree(svm_oom_msg);
		return;
	}

	current_time_ns = ktime_to_ns(ktime_get_boottime());

	if ((current_time_ns > current->start_boottime) &&
			(current_time_ns - current->start_boottime >= TRIGGER_TIME_NS))
		over_time = 1;

	if (oom || (!change_stack && !res && over_time)) {
		len = scnprintf(svm_oom_msg, 128,
				"{\"version\":1, \"size\":%lu, \"uid\":%u, \"type\":\"%s,%s,%s\"}",
				0UL, uid,
				(oom ? "oom" : "no_oom"),
				(res ? "res" : "no_res"),
				(change_stack ? "stack" : "no_stack"));
		svm_oom_msg[len] = '\0';
#if IS_ENABLED(CONFIG_OPLUS_FEATURE_CPU_JANKINFO)
		ohm_action_trig_with_msg(OHM_SVM_MON, svm_oom_msg);
#endif
	}
	kfree(svm_oom_msg);
}
#else
/* healthinfo optional on Marble 6.6 */
#endif

static int fetch_vma_name(struct vm_area_struct *vma, char *kbuf, int klen)
{
#ifdef CONFIG_ANON_VMA_NAME
	struct anon_vma_name *aname = vma->anon_name;

	if (aname)
		return snprintf(kbuf, klen, "[anon:%s]", aname->name);
#endif
	return snprintf(kbuf, klen, "[anon]");
}

static void dump_one_vma(struct vm_area_struct *vma)
{
	struct mm_struct *mm = vma->vm_mm;
	struct file *file = vma->vm_file;
	vm_flags_t flags = vma->vm_flags;
	unsigned long ino = 0;
	unsigned long long pgoff = 0;
	unsigned long start, end;
	dev_t dev = 0;
	char vma_name[256] = {'\0'};
	const char *name = NULL;
	int len;

	start = vma->vm_start;
	end = vma->vm_end;

	if (file) {
		struct inode *inode = file_inode(vma->vm_file);

		dev = inode->i_sb->s_dev;
		ino = inode->i_ino;
		pgoff = ((loff_t)vma->vm_pgoff) << PAGE_SHIFT;
		name = d_path(&file->f_path, vma_name, 255);

		if (IS_ERR(name))
			name = NULL;
		goto done;
	}

	if (vma->vm_ops && vma->vm_ops->name) {
		name = vma->vm_ops->name(vma);
		if (name)
			goto done;
	}

	if (!mm) {
		name = "[vdso]";
		goto done;
	}

	if (start <= mm->brk && end >= mm->start_brk) {
		name = "[heap]";
		goto done;
	}

	/* whether the vma is stack */
	if (start <= mm->start_stack && end >= mm->start_stack) {
		name = "[stack]";
		goto done;
	}

	if (IS_ENABLED(CONFIG_ANON_VMA_NAME) && vma->anon_name) {
		len = fetch_vma_name(vma, vma_name, 256);
		if (len) {
			name = vma_name;
			if ((len == 256) && (vma_name[len-1] != '\0'))
				vma_name[len-1] = '\0';
		} else if (len == 0)
			name = "";
	}
done:
	pr_err("dbgmm %08lx-%08lx %c%c%c%c %08llx %02u:%02u %ld %s",
			start, end,
			flags & VM_READ ? 'r' : '-',
			flags & VM_WRITE ? 'w' : '-',
			flags & VM_EXEC ? 'x' : '-',
			flags & VM_MAYSHARE ? 's' : 'p',
			pgoff, MAJOR(dev), MINOR(dev), ino,
			name ?: "");
}

static void dump_mm_info(unsigned long len, unsigned long flags, int dump_vma)
{
	struct mm_struct *mm = current->mm;
	unsigned long swap, anon, file, shmem;
	unsigned long total_vm, total_rss;
	struct vm_area_struct *vma;
	struct vma_iterator vmi;
	unsigned long chunk, chunk_start;
	unsigned long used_size, lastend;
	int dump_num = 0;

	anon = get_mm_counter(mm, MM_ANONPAGES);
	file = get_mm_counter(mm, MM_FILEPAGES);
	shmem = get_mm_counter(mm, MM_SHMEMPAGES);
	swap = get_mm_counter(mm, MM_SWAPENTS);
	total_vm = mm->total_vm;
	total_rss = anon + file + shmem;

	lastend = 0;
	chunk = 0;
	chunk_start = 0;
	used_size = 0;

	vma_iter_init(&vmi, mm, 0);
	for_each_vma(vmi, vma) {
		if ((vma->vm_start - lastend) >	chunk) {
			chunk = vma->vm_start - lastend;
			chunk_start = lastend;
		}
		lastend = vma->vm_end;
		used_size += vma->vm_end - vma->vm_start;
		if (dump_vma) {
			dump_one_vma(vma);
			dump_num++;
		}
	}

	if ((TASK_SIZE - lastend) > chunk) {
		chunk = TASK_SIZE - lastend;
		chunk_start = lastend;
	}

	pr_err("dbgmm task %s %d parent %s %d VmSize %luKB VmRSS %luKB "\
			"RssAnon %luKB RssFile %luKB RssShmem %luKB chunk %lu "\
			"chunk_start 0x%lx used_size %lu map_count %d len %lu "\
			"dump_num %d va_feature 0x%x flags %#lx\n",
			current->comm, current->pid,
			current->group_leader->comm,
			current->group_leader->pid,
			total_vm << (PAGE_SHIFT-10),
			total_rss << (PAGE_SHIFT-10),
			anon << (PAGE_SHIFT-10),
			file << (PAGE_SHIFT-10),
			shmem << (PAGE_SHIFT-10),
			chunk, chunk_start,
			used_size >> 10, mm->map_count, len, dump_num,
			READ_ONCE(va_feature), flags);
}

void update_oom_pid_and_time(unsigned long len, unsigned long val,
		unsigned long flags)
{
	static DEFINE_RATELIMIT_STATE(svm_log_limit, 1*HZ, 1);
	static unsigned long last_dump_jiffies = 0;
	static int dump_times;
	int dump = 0;

	if (!IS_ERR_VALUE(val))
		return;

	if (READ_ONCE(svm_oom_pid) == current->tgid) {
		if (dump_times >= 5)
			dump = 0;
		else if (time_before(jiffies, last_dump_jiffies + (12 * HZ)))
			dump = 0;
		else
			dump = 1;
	} else {
		dump_times = 0;
		dump = 1;
	}

	if (__ratelimit(&svm_log_limit)) {
		WRITE_ONCE(svm_oom_pid, current->tgid);
		WRITE_ONCE(svm_oom_jiffies, jiffies);
	}

	if (dump) {
		dump_times++;
		last_dump_jiffies = jiffies;
		dump_mm_info(len, flags, 1);
	} else
		dump_mm_info(len, flags, 0);
}
