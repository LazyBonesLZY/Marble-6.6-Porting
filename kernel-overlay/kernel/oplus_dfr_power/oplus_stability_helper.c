// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus framework stability helper for Marble 6.6.165:
 * - Generic Netlink family "oplus_frk_nl" (.module, .resv_start_op, policy)
 * - Signal / system_server hang watcher (android_vh_do_send_sig_info)
 * - Binder buffer / async txn watcher (android_vh_binder_*)
 * - Thread count watcher (sched_process_fork tracepoint)
 * - Lowmem direct-reclaim watcher (mm_vmscan_direct_reclaim_begin)
 */
#define pr_fmt(fmt) "oplus_stability_helper: " fmt

#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/debug_locks.h>
#include <linux/irq_work.h>
#include <linux/preempt.h>
#include <linux/spinlock.h>
#include <linux/uidgid.h>
#include <linux/dma-buf.h>
#include <linux/fdtable.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/rbtree.h>
#include <linux/rcupdate.h>
#include <linux/sched/debug.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/swap.h>
#include <linux/tracepoint.h>
#include <linux/workqueue.h>
#include <net/genetlink.h>
#include <net/netlink.h>
#include <trace/events/vmscan.h>
#include <trace/hooks/binder.h>
#include <trace/hooks/signal.h>

#include "binder_alloc.h"
#include "binder_internal.h"

#define CREATE_TRACE_POINTS
#include "hang_watcher_trace.h"
#include "dfr_stability_internal.h"
#include "oplus_dfr_power_internal.h"

#define SYSTEM_UID			1000
#define ROOT_UID			0
#define MSG_START_IDX			2
#define FRK_MAX_DATA_SIZE		64
#define CHECK_HANG_DELAY_MS		60000
#define THREAD_HIGH_WATER_MARK		30000
#define PROCESS_THREAD_THRESHOLD	2000
#define THREAD_REPORT_INTERVAL_S	10
#define LOWMEM_REPORT_INTERVAL_S	10

#define HANG_APP_ID			30413
#define HANG_LOG_TAG			"30413003"
#define HANG_EVENT_ID			"SystemServerHang"

struct frk_thread_work {
	struct work_struct work;
	pid_t pid;
	int nr_threads;
	int proc_threads;
};

struct frk_txn_work {
	struct work_struct work;
	int binder_node_id;
	int elapsed_s;
};

static DEFINE_MUTEX(frk_nl_lock);
static u32 frk_client_portid;
static struct workqueue_struct *frk_wq;
static struct kmem_cache *thread_work_cache;
static struct kmem_cache *txn_work_cache;

static struct tracepoint *tp_sched_fork;
static bool fork_tp_registered;
static bool frk_genl_registered;
static bool sig_vh_registered;
static bool binder_buf_vh_registered;
static bool binder_txn_vh_registered;
static bool reclaim_tp_registered;

static pid_t g_hang_ss_pid;
static void do_check_ss_hang(struct work_struct *work);
static DECLARE_DELAYED_WORK(check_hang_work, do_check_ss_hang);

static atomic_t lowmem_busy = ATOMIC_INIT(0);
static atomic64_t lowmem_last_jiffies = ATOMIC64_INIT(0);
static atomic64_t thread_last_jiffies = ATOMIC64_INIT(0);
static unsigned long g_total_mem_pages;
static unsigned long g_wm_lowmem;
static unsigned long g_wm_anon;
static unsigned long g_wm_dmabuf;

static void lowmem_report_fn(struct work_struct *work);
static DECLARE_WORK(lowmem_report_work, lowmem_report_fn);

static const struct nla_policy frk_genl_policy[OPLUS_FRK_ATTR_MAX + 1] = {
	[OPLUS_FRK_ATTR_MSG_GENL] = { .type = NLA_BINARY,
				      .len = FRK_MAX_DATA_SIZE * sizeof(int) },
};

static struct genl_family oplus_frk_genl_family;

static int frk_cmd_recv(struct sk_buff *skb, struct genl_info *info)
{
	if (!skb || !info || !info->snd_portid)
		return -EINVAL;
	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;

	mutex_lock(&frk_nl_lock);
	WRITE_ONCE(frk_client_portid, info->snd_portid);
	mutex_unlock(&frk_nl_lock);
	return 0;
}

static const struct genl_ops frk_genl_ops[] = {
	{
		.cmd = OPLUS_FRK_CMD_RECV,
		.flags = 0,
		.doit = frk_cmd_recv,
	},
};

static struct genl_family oplus_frk_genl_family = {
	.name = OPLUS_FRK_FAMILY_NAME,
	.version = OPLUS_FRK_FAMILY_VER,
	.maxattr = OPLUS_FRK_ATTR_MAX,
	.policy = frk_genl_policy,
	.module = THIS_MODULE,
	.ops = frk_genl_ops,
	.n_ops = ARRAY_SIZE(frk_genl_ops),
	.resv_start_op = __OPLUS_FRK_CMD_MAX,
};

static int send_to_frk(int event_type, size_t len, const int *data)
{
	struct sk_buff *skb;
	void *head;
	int *msg;
	size_t total_elems;
	size_t bytes;
	u32 portid;
	int ret;

	if (!data || len > FRK_MAX_DATA_SIZE - MSG_START_IDX)
		return -EINVAL;
	total_elems = len + MSG_START_IDX;

	mutex_lock(&frk_nl_lock);
	portid = frk_client_portid;
	if (!portid) {
		mutex_unlock(&frk_nl_lock);
		return 0;
	}

	bytes = total_elems * sizeof(int);
	msg = kmalloc(bytes, GFP_KERNEL);
	if (!msg) {
		mutex_unlock(&frk_nl_lock);
		return -ENOMEM;
	}
	msg[0] = event_type;
	msg[1] = (int)len;
	memcpy(&msg[MSG_START_IDX], data, len * sizeof(int));

	skb = genlmsg_new(nla_total_size(bytes), GFP_KERNEL);
	if (!skb) {
		kfree(msg);
		mutex_unlock(&frk_nl_lock);
		return -ENOMEM;
	}

	head = genlmsg_put(skb, portid, 0, &oplus_frk_genl_family,
			   0, OPLUS_FRK_CMD_SEND);
	if (!head) {
		nlmsg_free(skb);
		kfree(msg);
		mutex_unlock(&frk_nl_lock);
		return -ENOBUFS;
	}

	ret = nla_put(skb, OPLUS_FRK_ATTR_MSG_GENL, bytes, msg);
	kfree(msg);
	if (ret) {
		nlmsg_free(skb);
		mutex_unlock(&frk_nl_lock);
		return ret;
	}

	genlmsg_end(skb, head);
	ret = genlmsg_unicast(&init_net, skb, portid);
	if (ret == -ECONNREFUSED)
		WRITE_ONCE(frk_client_portid, 0);
	mutex_unlock(&frk_nl_lock);
	return ret;
}

static inline uid_t sh_task_uid(struct task_struct *t)
{
	uid_t uid;

	rcu_read_lock();
	uid = __kuid_val(task_uid(t));
	rcu_read_unlock();
	return uid;
}

static bool is_system_server_task(struct task_struct *t)
{
	return t && sh_task_uid(t) == SYSTEM_UID &&
	       !strcmp(t->comm, "system_server");
}

static bool is_surfaceflinger_task(struct task_struct *t)
{
	return t && sh_task_uid(t) == SYSTEM_UID &&
	       !strcmp(t->comm, "surfaceflinger");
}

static bool is_key_target(struct task_struct *t)
{
	struct task_struct *leader, *parent;
	const char *comm;
	uid_t uid;

	if (!t)
		return false;
	leader = READ_ONCE(t->group_leader);
	if (!leader)
		return false;
	comm = leader->comm;
	uid = sh_task_uid(leader);

	if (uid == SYSTEM_UID) {
		return !strcmp(comm, "system_server") ||
		       !strcmp(comm, "surfaceflinger") ||
		       !strcmp(comm, "servicemanager") ||
		       !strcmp(comm, "hwservicemanage") ||
		       !strncmp(comm, "composer", 8);
	}
	if (uid == ROOT_UID) {
		parent = READ_ONCE(leader->parent);
		return !strcmp(comm, "Binder:netd") ||
		       (!strcmp(comm, "main") && parent &&
			!strcmp(parent->comm, "init"));
	}
	return false;
}

static void do_check_ss_hang(struct work_struct *work)
{
	struct task_struct *p, *t;
	pid_t pid = READ_ONCE(g_hang_ss_pid);

	if (pid <= 0)
		return;

	rcu_read_lock();
	p = find_task_by_vpid(pid);
	if (p && is_system_server_task(p)) {
		for_each_thread(p, t) {
			unsigned int st = READ_ONCE(t->__state);

			if ((st & TASK_UNINTERRUPTIBLE) &&
			    !(st & TASK_WAKEKILL) && !(st & TASK_NOLOAD)) {
				long block_s = (long)((jiffies - t->last_switch_time) / HZ);

				pr_warn("system_server %s:%d blocked %ld s\n",
					t->comm, t->pid, block_s);
				sched_show_task(t);
				debug_show_held_locks(t);
				trace_system_server_hang(HANG_APP_ID, HANG_LOG_TAG,
							 HANG_EVENT_ID,
							 ktime_to_ms(ktime_get_boottime()),
							 t->comm, block_s);
			}
		}
	}
	rcu_read_unlock();
}

#define SIG_LOG_RING_SIZE	32U

struct frk_sig_log {
	int sig;
	pid_t src_tgid;
	uid_t src_uid;
	pid_t dst_tgid;
	char src_comm[TASK_COMM_LEN];
	char dst_comm[TASK_COMM_LEN];
	bool kick_hang;
};

static DEFINE_RAW_SPINLOCK(sig_log_lock);
static struct frk_sig_log sig_log_ring[SIG_LOG_RING_SIZE];
static unsigned int sig_log_head;
static unsigned int sig_log_tail;

static void sig_log_work_fn(struct work_struct *work)
{
	struct frk_sig_log item;
	unsigned long flags;

	for (;;) {
		raw_spin_lock_irqsave(&sig_log_lock, flags);
		if (sig_log_tail == sig_log_head) {
			raw_spin_unlock_irqrestore(&sig_log_lock, flags);
			break;
		}
		item = sig_log_ring[sig_log_tail % SIG_LOG_RING_SIZE];
		sig_log_tail++;
		raw_spin_unlock_irqrestore(&sig_log_lock, flags);

		pr_info("sig=%d from %d:%s(uid=%u) to %d:%s\n",
			item.sig, item.src_tgid, item.src_comm, item.src_uid,
			item.dst_tgid, item.dst_comm);
		if (item.kick_hang)
			schedule_delayed_work(&check_hang_work,
					      msecs_to_jiffies(CHECK_HANG_DELAY_MS));
	}
}

static DECLARE_WORK(sig_log_work, sig_log_work_fn);

static void sig_log_irq_fn(struct irq_work *work)
{
	if (frk_wq)
		queue_work(frk_wq, &sig_log_work);
	else
		schedule_work(&sig_log_work);
}

static DEFINE_IRQ_WORK(sig_log_irq_work, sig_log_irq_fn);

static void send_signal_catcher_cb(void *ignore, int sig,
				   struct task_struct *src,
				   struct task_struct *dst)
{
	if (!src || !dst)
		return;
	if (sig == 33 && src->tgid == dst->tgid)
		return;

	if (sig != 33 && sig != SIGQUIT && sig != SIGKILL && sig != SIGABRT &&
	    sig != SIGSEGV && sig != SIGTERM)
		return;

	rcu_read_lock();
	if (is_key_target(dst)) {
		bool kick_hang = (sig == SIGKILL &&
				  !strcmp(src->comm, "watchdog") &&
				  !strcmp(dst->comm, "system_server"));

		if (kick_hang)
			WRITE_ONCE(g_hang_ss_pid, dst->tgid);

		if (!in_atomic() && !irqs_disabled()) {
			pid_t s_tgid = src->tgid, d_tgid = dst->tgid;
			uid_t s_uid = task_uid(src).val;
			char s_comm[TASK_COMM_LEN], d_comm[TASK_COMM_LEN];

			memcpy(s_comm, src->comm, TASK_COMM_LEN);
			s_comm[TASK_COMM_LEN - 1] = '\0';
			memcpy(d_comm, dst->comm, TASK_COMM_LEN);
			d_comm[TASK_COMM_LEN - 1] = '\0';
			rcu_read_unlock();
			pr_info("sig=%d from %d:%s(uid=%u) to %d:%s\n",
				sig, s_tgid, s_comm, s_uid, d_tgid, d_comm);
			if (kick_hang)
				schedule_delayed_work(&check_hang_work,
						      msecs_to_jiffies(CHECK_HANG_DELAY_MS));
			return;
		} else {
			unsigned long flags;
			bool queued = false;

			raw_spin_lock_irqsave(&sig_log_lock, flags);
			if (sig_log_head - sig_log_tail < SIG_LOG_RING_SIZE) {
				struct frk_sig_log *e =
					&sig_log_ring[sig_log_head % SIG_LOG_RING_SIZE];

				e->sig = sig;
				e->src_tgid = src->tgid;
				e->src_uid = task_uid(src).val;
				e->dst_tgid = dst->tgid;
				memcpy(e->src_comm, src->comm, TASK_COMM_LEN);
				e->src_comm[TASK_COMM_LEN - 1] = '\0';
				memcpy(e->dst_comm, dst->comm, TASK_COMM_LEN);
				e->dst_comm[TASK_COMM_LEN - 1] = '\0';
				e->kick_hang = kick_hang;
				sig_log_head++;
				queued = true;
			}
			raw_spin_unlock_irqrestore(&sig_log_lock, flags);
			if (queued)
				irq_work_queue(&sig_log_irq_work);
		}
	}
	rcu_read_unlock();
}

static bool is_async_spam_exempt(void)
{
	const char *comm = current->group_leader ? current->group_leader->comm : "";
	size_t len = strlen(comm);
	const char *suffix = "ext.services";
	size_t slen = strlen(suffix);

	return len >= slen && !strncmp(comm + len - slen, suffix, slen);
}

static size_t binder_buf_span(struct binder_alloc *alloc, struct binder_buffer *buf)
{
	struct binder_buffer *next;

	if (list_is_last(&buf->entry, &alloc->buffers))
		return alloc->buffer + alloc->buffer_size - buf->user_data;
	next = list_entry(buf->entry.next, struct binder_buffer, entry);
	return next->user_data - buf->user_data;
}

static void binder_buffer_watcher_cb(void *ignore, size_t size,
				     size_t *free_async_space,
				     int is_async, bool *should_fail)
{
	struct binder_alloc *alloc;
	struct task_struct *task;

	if (!free_async_space || !should_fail)
		return;
	alloc = container_of(free_async_space, struct binder_alloc, free_async_space);
	if (!alloc->buffer_size)
		return;

	if (is_async) {
		if (alloc->free_async_space > alloc->buffer_size / 3)
			return;
		if (is_async_spam_exempt() || is_surfaceflinger_task(current->group_leader))
			return;

		rcu_read_lock();
		task = pid_task(find_vpid(alloc->pid), PIDTYPE_PID);
		if (task && is_system_server_task(task)) {
			struct rb_node *n;
			size_t total = 0;

			for (n = rb_first(&alloc->allocated_buffers); n; n = rb_next(n)) {
				struct binder_buffer *b = rb_entry(n, struct binder_buffer, rb_node);

				if (b->pid != current->tgid || !b->async_transaction)
					continue;
				total += binder_buf_span(alloc, b) + sizeof(*b);
			}
			if (total > alloc->buffer_size / 4)
				*should_fail = true;
		}
		rcu_read_unlock();
	} else {
		if (size < (SZ_1M + 2048))
			return;
		if (__kuid_val(current_real_cred()->euid) < 10000)
			return;
		if (is_surfaceflinger_task(current->group_leader))
			return;

		rcu_read_lock();
		task = pid_task(find_vpid(alloc->pid), PIDTYPE_PID);
		if (task && is_system_server_task(task))
			*should_fail = true;
		rcu_read_unlock();
	}
}

static void frk_txn_work_fn(struct work_struct *work)
{
	struct frk_txn_work *tw = container_of(work, struct frk_txn_work, work);
	int data[2] = { tw->binder_node_id, tw->elapsed_s };

	send_to_frk(PENDING_TRANSACTION_WATCHER_EVENT, ARRAY_SIZE(data), data);
	kmem_cache_free(txn_work_cache, tw);
}

static void binder_txn_finish_cb(void *data, struct binder_proc *proc,
				 struct binder_transaction *t,
				 struct task_struct *binder_th_task,
				 bool pending_async, bool sync)
{
	static atomic_t last_node_id = ATOMIC_INIT(-1);
	struct binder_node *node;
	struct binder_alloc *alloc;
	struct binder_work *w;
	struct binder_transaction *oldest = NULL;
	struct frk_txn_work *tw;
	s64 elapsed_ms;

	if (!proc || !t || !t->buffer || !pending_async || sync)
		return;
	if (!READ_ONCE(frk_client_portid))
		return;
	if (!(t->flags & TF_ONE_WAY))
		return;
	node = t->buffer->target_node;
	if (!node)
		return;

	alloc = &proc->alloc;
	if (!alloc->buffer_size || alloc->free_async_space > alloc->buffer_size / 3)
		return;
	if (!is_system_server_task(proc->tsk))
		return;

	/*
	 * binder_proc_transaction() holds node->lock and proc->inner_lock here.
	 * Inspect the oldest queued async transaction on node->async_todo
	 * rather than the newly enqueued @t (whose start_time is ~0 ms old).
	 */
	list_for_each_entry(w, &node->async_todo, entry) {
		if (w->type == BINDER_WORK_TRANSACTION) {
			oldest = container_of(w, struct binder_transaction, work);
			break;
		}
	}
	if (!oldest || oldest == t)
		return;

	elapsed_ms = ktime_ms_delta(ktime_get(), oldest->start_time);
	if (elapsed_ms <= 50000)
		return;
	if (atomic_xchg(&last_node_id, node->debug_id) == node->debug_id)
		return;

	if (!txn_work_cache || !frk_wq)
		return;
	tw = kmem_cache_alloc(txn_work_cache, GFP_ATOMIC);
	if (!tw)
		return;
	tw->binder_node_id = node->debug_id;
	tw->elapsed_s = (int)(elapsed_ms / 1000);
	INIT_WORK(&tw->work, frk_txn_work_fn);
	if (!queue_work(frk_wq, &tw->work))
		kmem_cache_free(txn_work_cache, tw);
}

static void frk_thread_work_fn(struct work_struct *work)
{
	struct frk_thread_work *tw = container_of(work, struct frk_thread_work, work);
	struct task_struct *p;
	int sys_threads = 0;
	int data[3];

	rcu_read_lock();
	for_each_process(p) {
		if (p->signal)
			sys_threads += READ_ONCE(p->signal->nr_threads);
	}
	rcu_read_unlock();

	data[0] = sys_threads;
	data[1] = tw->pid;
	data[2] = tw->proc_threads;
	send_to_frk(THREAD_WATCHER_EVENT, ARRAY_SIZE(data), data);
	kmem_cache_free(thread_work_cache, tw);
}

static void sched_fork_probe(void *unused, struct task_struct *parent,
			     struct task_struct *child)
{
	int proc_threads;
	s64 now, prev;
	struct frk_thread_work *tw;

	if (!parent || !parent->signal || !thread_work_cache || !frk_wq)
		return;

	proc_threads = READ_ONCE(parent->signal->nr_threads);
	if (proc_threads < PROCESS_THREAD_THRESHOLD)
		return;

	now = (s64)get_jiffies_64();
	prev = atomic64_read(&thread_last_jiffies);
	if (prev && time_before64((u64)now, (u64)prev + THREAD_REPORT_INTERVAL_S * HZ))
		return;
	if (atomic64_cmpxchg(&thread_last_jiffies, prev, now) != prev)
		return;

	tw = kmem_cache_alloc(thread_work_cache, GFP_ATOMIC);
	if (!tw)
		return;
	tw->pid = parent->tgid;
	tw->nr_threads = 0;
	tw->proc_threads = proc_threads;
	INIT_WORK(&tw->work, frk_thread_work_fn);
	if (!queue_work(frk_wq, &tw->work))
		kmem_cache_free(thread_work_cache, tw);
}

static int dmabuf_iter_cb(const void *priv, struct file *file, unsigned int fd)
{
	unsigned long *total = (unsigned long *)priv;
	struct dma_buf *db;

	if (!file || !file->private_data || !is_dma_buf_file(file))
		return 0;
	db = file->private_data;
	*total += db->size;
	return 0;
}

static void lowmem_report_fn(struct work_struct *work)
{
	struct task_struct *p;
	struct sysinfo si;
	unsigned long anon_pages;
	unsigned long free_pages;
	unsigned long avail_pages;
	unsigned long max_size = 0;
	pid_t max_pid = 0;
	int report_type = 3;
	int payload[6];

	if (!READ_ONCE(frk_client_portid))
		return;

	anon_pages = global_node_page_state(NR_ANON_MAPPED);
	free_pages = global_zone_page_state(NR_FREE_PAGES);
	avail_pages = si_mem_available();

	si_swapinfo(&si);
	if ((anon_pages + si.totalswap - si.freeswap) > g_wm_anon) {
		report_type = 1;
		rcu_read_lock();
		for_each_process(p) {
			struct mm_struct *mm;
			unsigned long a;

			task_lock(p);
			mm = p->mm;
			if (mm) {
				a = get_mm_counter(mm, MM_ANONPAGES);
				if (a > max_size) {
					max_size = a;
					max_pid = p->pid;
				}
			}
			task_unlock(p);
		}
		rcu_read_unlock();
		max_size <<= (PAGE_SHIFT - 10);
	} else {
		unsigned long total_dma = 0;

		rcu_read_lock();
		for_each_process(p) {
			unsigned long proc_dma = 0;

			if (p->flags & PF_KTHREAD)
				continue;
			task_lock(p);
			if (p->files)
				iterate_fd(p->files, 0, dmabuf_iter_cb, &proc_dma);
			task_unlock(p);
			total_dma += proc_dma;
			if (proc_dma > max_size) {
				max_size = proc_dma;
				max_pid = p->pid;
			}
		}
		rcu_read_unlock();
		if ((total_dma >> PAGE_SHIFT) > g_wm_dmabuf) {
			report_type = 2;
			max_size >>= 10;
		} else {
			max_pid = 0;
			max_size = 0;
		}
	}

	payload[0] = report_type;
	payload[1] = (int)min_t(unsigned long, max_size, INT_MAX);
	payload[2] = max_pid;
	payload[3] = (int)min_t(unsigned long, g_total_mem_pages << (PAGE_SHIFT - 10), INT_MAX);
	payload[4] = (int)min_t(unsigned long, free_pages << (PAGE_SHIFT - 10), INT_MAX);
	payload[5] = (int)min_t(unsigned long, avail_pages << (PAGE_SHIFT - 10), INT_MAX);
	send_to_frk(LOWMEM_WATCHER_EVENT, ARRAY_SIZE(payload), payload);
}

static void lowmem_reclaim_cb(void *ignore, int order, gfp_t gfp_flags)
{
	long free_no_cma;
	unsigned long file_pages;
	s64 now, prev;

	if (!READ_ONCE(frk_client_portid))
		return;

	if (atomic_inc_return(&lowmem_busy) > 1)
		goto out;

	now = (s64)get_jiffies_64();
	prev = atomic64_read(&lowmem_last_jiffies);
	if (prev && time_before64((u64)now, (u64)prev + LOWMEM_REPORT_INTERVAL_S * HZ))
		goto out;

	free_no_cma = (long)global_zone_page_state(NR_FREE_PAGES) -
		      (long)global_zone_page_state(NR_FREE_CMA_PAGES);
	if (free_no_cma < 0)
		free_no_cma = 0;
	file_pages = global_node_page_state(NR_INACTIVE_FILE) +
		     global_node_page_state(NR_ACTIVE_FILE);
	if ((unsigned long)free_no_cma + file_pages > g_wm_lowmem)
		goto out;

	atomic64_set(&lowmem_last_jiffies, now);
	if (frk_wq)
		queue_work(frk_wq, &lowmem_report_work);
out:
	atomic_dec(&lowmem_busy);
}

int dfr_stability_helper_init(void)
{
	int ret;
	unsigned long total = totalram_pages();

	g_total_mem_pages = total;
	g_wm_anon = total / 2;
	g_wm_dmabuf = (SZ_2G + SZ_1G) >> PAGE_SHIFT;
	g_wm_lowmem = (total >= (SZ_4G + SZ_8G) >> PAGE_SHIFT) ?
		      ((SZ_1G + SZ_512M) >> PAGE_SHIFT) : (SZ_512M >> PAGE_SHIFT);

	frk_wq = alloc_workqueue("oplus_stability_wq", WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!frk_wq)
		return -ENOMEM;

	thread_work_cache = kmem_cache_create("oplus_thr_watch",
					      sizeof(struct frk_thread_work),
					      0, SLAB_HWCACHE_ALIGN, NULL);
	txn_work_cache = kmem_cache_create("oplus_txn_watch",
					   sizeof(struct frk_txn_work),
					   0, SLAB_HWCACHE_ALIGN, NULL);
	if (!thread_work_cache || !txn_work_cache) {
		ret = -ENOMEM;
		goto err;
	}

	ret = genl_register_family(&oplus_frk_genl_family);
	if (ret)
		goto err;
	frk_genl_registered = true;

	if (!register_trace_android_vh_do_send_sig_info(send_signal_catcher_cb, NULL))
		sig_vh_registered = true;
	if (!register_trace_android_vh_binder_alloc_new_buf_locked(binder_buffer_watcher_cb, NULL))
		binder_buf_vh_registered = true;
	if (!register_trace_android_vh_binder_proc_transaction_finish(binder_txn_finish_cb, NULL))
		binder_txn_vh_registered = true;
	if (!register_trace_mm_vmscan_direct_reclaim_begin(lowmem_reclaim_cb, NULL))
		reclaim_tp_registered = true;

	tp_sched_fork = oplus_find_tracepoint("sched_process_fork");
	if (tp_sched_fork &&
	    !tracepoint_probe_register(tp_sched_fork, sched_fork_probe, NULL))
		fork_tp_registered = true;

	return 0;

err:
	dfr_stability_helper_exit();
	return ret;
}

void dfr_stability_helper_exit(void)
{
	if (fork_tp_registered) {
		tracepoint_probe_unregister(tp_sched_fork, sched_fork_probe, NULL);
		fork_tp_registered = false;
	}
	if (reclaim_tp_registered) {
		unregister_trace_mm_vmscan_direct_reclaim_begin(lowmem_reclaim_cb, NULL);
		reclaim_tp_registered = false;
	}
	if (binder_txn_vh_registered) {
		unregister_trace_android_vh_binder_proc_transaction_finish(binder_txn_finish_cb, NULL);
		binder_txn_vh_registered = false;
	}
	if (binder_buf_vh_registered) {
		unregister_trace_android_vh_binder_alloc_new_buf_locked(binder_buffer_watcher_cb, NULL);
		binder_buf_vh_registered = false;
	}
	if (sig_vh_registered) {
		unregister_trace_android_vh_do_send_sig_info(send_signal_catcher_cb, NULL);
		sig_vh_registered = false;
	}
	tracepoint_synchronize_unregister();
	irq_work_sync(&sig_log_irq_work);
	cancel_work_sync(&sig_log_work);

	cancel_delayed_work_sync(&check_hang_work);
	cancel_work_sync(&lowmem_report_work);
	if (frk_wq) {
		flush_workqueue(frk_wq);
		destroy_workqueue(frk_wq);
		frk_wq = NULL;
	}
	if (frk_genl_registered) {
		genl_unregister_family(&oplus_frk_genl_family);
		frk_genl_registered = false;
	}
	mutex_lock(&frk_nl_lock);
	WRITE_ONCE(frk_client_portid, 0);
	mutex_unlock(&frk_nl_lock);

	kmem_cache_destroy(txn_work_cache);
	kmem_cache_destroy(thread_work_cache);
	txn_work_cache = NULL;
	thread_work_cache = NULL;
}
