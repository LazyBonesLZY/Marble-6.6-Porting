// SPDX-License-Identifier: GPL-2.0-only
/*
 * Safe userspace backtrace helper for Marble 6.6.165 (ARM64).
 * Uses get_task_mm(), mmap_read_trylock(), find_vma(), and access_process_vm().
 */
#define pr_fmt(fmt) "oplus_dfr_ubt: " fmt

#include <asm/ptrace.h>
#include <linux/dcache.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define OPLUS_BT_MAX_DEPTH	16
#define OPLUS_PATH_NAME_LEN	256

void dump_userspace_backtrace(struct task_struct *task);

static void ubt_print_addr(struct task_struct *task, struct mm_struct *mm,
			   unsigned long pc, int idx, char *pathbuf)
{
	struct vm_area_struct *vma;
	const char *name = "[unknown]";
	unsigned long offset = pc;

	vma = find_vma(mm, pc);
	if (vma && pc >= vma->vm_start) {
		offset = pc - vma->vm_start;
		if (vma->vm_file) {
			char *p = d_path(&vma->vm_file->f_path, pathbuf,
					 OPLUS_PATH_NAME_LEN);
			if (!IS_ERR(p))
				name = p;
		} else if (vma->vm_start <= mm->start_stack &&
			   vma->vm_end >= mm->start_stack) {
			name = "[stack]";
		} else {
			name = "[anon]";
		}
	}
	pr_info("UBT[%s:%d] #%02d pc=0x%lx offset=0x%lx %s\n",
		task->comm, task->pid, idx, pc, offset, name);
}

void dump_userspace_backtrace(struct task_struct *task)
{
	struct mm_struct *mm = NULL;
	struct pt_regs regs_snap;
	unsigned long fp, next_fp, lr;
	char *pathbuf;
	int depth;
	bool valid = false;

	if (!task || (task->flags & PF_KTHREAD))
		return;

	/*
	 * put_task_stack() is not exported to loadable GKI modules on 6.6.
	 * Holding task_lock(task) while task->mm != NULL serializes against
	 * exit_mm() (which acquires task_lock(current) before clearing mm and
	 * before do_task_dead()/put_task_stack() frees the vmap stack).
	 * Snapshot pt_regs with copy_from_kernel_nofault() and take an mm ref
	 * before unlocking so task->stack is never touched after task_unlock().
	 */
	task_lock(task);
	if (task->mm && !(task->flags & PF_KTHREAD) && task_stack_page(task)) {
		struct pt_regs *regs = task_pt_regs(task);

		if (regs &&
		    !copy_from_kernel_nofault(&regs_snap, regs, sizeof(regs_snap)) &&
		    user_mode(&regs_snap)) {
			mm = task->mm;
			mmget(mm);
			valid = true;
		}
	}
	task_unlock(task);
	if (!valid)
		return;

	pathbuf = kmalloc(OPLUS_PATH_NAME_LEN, GFP_KERNEL);
	if (!pathbuf) {
		mmput(mm);
		return;
	}

	if (!mmap_read_trylock(mm)) {
		kfree(pathbuf);
		mmput(mm);
		return;
	}

	ubt_print_addr(task, mm, regs_snap.pc, 0, pathbuf);
	ubt_print_addr(task, mm, regs_snap.regs[30], 1, pathbuf);
	mmap_read_unlock(mm);

	fp = regs_snap.regs[29];
	for (depth = 2; depth < OPLUS_BT_MAX_DEPTH; depth++) {
		unsigned long frame[2];

		if (!fp || (fp & 0x7))
			break;
		if (access_process_vm(task, fp, frame, sizeof(frame), 0) != sizeof(frame))
			break;
		next_fp = frame[0];
		lr = frame[1];
		if (!lr)
			break;
		if (!mmap_read_trylock(mm))
			break;
		ubt_print_addr(task, mm, lr, depth, pathbuf);
		mmap_read_unlock(mm);
		if (next_fp <= fp)
			break;
		fp = next_fp;
	}

	kfree(pathbuf);
	mmput(mm);
}
EXPORT_SYMBOL_GPL(dump_userspace_backtrace);

static int __init oplus_ubt_init(void)
{
	pr_info("initialized\n");
	return 0;
}

static void __exit oplus_ubt_exit(void)
{
}

module_init(oplus_ubt_init);
module_exit(oplus_ubt_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus safe ARM64 userspace backtrace helper (Marble 6.6)");
