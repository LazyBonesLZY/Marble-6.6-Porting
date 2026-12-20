// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus multimedia feedback rate-limited reporter for Marble 6.6.165.
 * Adapted from vendor/oplus/kernel/multimedia/feedback/common/oplus_mm_kevent_fb.c.
 */

#define pr_fmt(fmt) "oplus_mm_kevent_fb: " fmt

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/uidgid.h>
#include <linux/workqueue.h>

#include "oplus_mm_kevent.h"
#include "oplus_mm_kevent_fb.h"

#define MM_FB_VERSION			"1.0.2-marble66"
#define MM_FB_CAUSENAME_SIZE		128U
#define MM_FB_EVENT_LIST_MAX		200U
#define MM_FB_EVENTID_LEN		5U
#define MM_FB_HAL_LIMIT_S		300U
#define MM_FB_LEVEL_VALUE_MAX_LEN	8U
#define MM_FB_ANDROID_SYSTEM_GID	KGIDT_INIT(1000)

static const char level_tag[FB_LEVEL_MAX][MM_FB_LEVEL_VALUE_MAX_LEN] = {
	"none", "low", "high", "error", "fatal", "test"
};

struct mm_kevent {
	struct list_head head;
	enum OPLUS_MM_DIRVER_FB_EVENT_MODULE module;
	unsigned int event_id;
	unsigned int level;
	int count;
	int count_total;
	u32 count_limit;
	int rate_limit_ms;
	ktime_t first;
	ktime_t last;
	ktime_t last_upload;
	char *payload;
	char name[];
};

struct mm_kevent_pending {
	struct delayed_work dwork;
	struct list_head node;
	struct mm_kevent *item;
};

struct limit_upload_frq {
	unsigned int last_id;
	ktime_t last_time;
};

#define RELATION_EVENT_LIMIT_NUM	7
struct relation_event_limit {
	unsigned int fst_id;
	ktime_t fst_time;
	unsigned int limit_ms;
	unsigned int limit_id[RELATION_EVENT_LIMIT_NUM];
};

static struct relation_event_limit g_relate[] = {
	{10001, 0, 2500, {10003, 10004, 10008, 10041, 10042, 10046, 10047}},
	{10003, 0, 1000, {10008, 10046, 0, 0, 0, 0, 0}},
	{10046, 0, 1000, {10008, 0, 0, 0, 0, 0, 0}},
};

#define MM_FB_MAX_PENDING		64U
static DEFINE_MUTEX(mm_kevent_lock);
static LIST_HEAD(mm_kevent_list);
static LIST_HEAD(mm_pending_list);
static DEFINE_SPINLOCK(mm_pending_lock);
static unsigned int mm_pending_count;
static unsigned int mm_kevent_len;
static struct limit_upload_frq g_limit;
static char fid[MM_FB_CAUSENAME_SIZE] = "0";
static bool mm_fb_ready;

static struct workqueue_struct *mm_kevent_wq;
static void mm_fb_kevent_upload_jobs(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(mm_kevent_upload_work, mm_fb_kevent_upload_jobs);

static struct proc_dir_entry *mm_fb_entry;
static struct proc_dir_entry *adsp_crash_entry;

static void record_relation_first_event(unsigned int id)
{
	size_t i;

	for (i = 0; i < ARRAY_SIZE(g_relate); i++) {
		if (id == g_relate[i].fst_id)
			WRITE_ONCE(g_relate[i].fst_time, ktime_get());
	}
}

static bool is_relation_event_limit(unsigned int id)
{
	size_t i, j;
	ktime_t now = ktime_get();

	for (i = 0; i < ARRAY_SIZE(g_relate); i++) {
		ktime_t fst = READ_ONCE(g_relate[i].fst_time);

		if (fst == 0)
			continue;
		if (!ktime_before(now, ktime_add_ms(fst, g_relate[i].limit_ms)))
			continue;
		for (j = 0; j < RELATION_EVENT_LIMIT_NUM; j++) {
			if (g_relate[i].limit_id[j] == 0)
				break;
			if (id == g_relate[i].limit_id[j])
				return true;
		}
	}
	return false;
}

static unsigned int mm_bkdr_hash(const char *str, size_t len)
{
	unsigned int hash = 0;
	size_t i;

	if (!str)
		return 0;
	for (i = 0; i < len; i++)
		hash = (hash * 131U) + (unsigned char)str[i];
	return hash;
}

static void calc_fid(const char *str)
{
	char *hash_src;
	unsigned int hashid;

	hash_src = kzalloc(MAX_PAYLOAD_DATASIZE, GFP_KERNEL);
	if (!hash_src)
		return;

	scnprintf(hash_src, MAX_PAYLOAD_DATASIZE, "%lld %s",
		  ktime_get(), str ? str : "");
	hashid = mm_bkdr_hash(hash_src, strlen(hash_src));
	kfree(hash_src);

	mutex_lock(&mm_kevent_lock);
	scnprintf(fid, sizeof(fid), "%u", hashid);
	mutex_unlock(&mm_kevent_lock);
}

static int upload_mm_fb_kevent_locked(unsigned int event_id,
				      const char *payload)
{
	struct mm_kevent_packet *pkt;
	char event_id_str[MAX_PAYLOAD_EVENTID] = {};
	size_t len;
	size_t size;
	int ret;

	if (!payload)
		return -EINVAL;

	len = strnlen(payload, MAX_PAYLOAD_DATASIZE);
	if (len >= MAX_PAYLOAD_DATASIZE)
		return -EMSGSIZE;

	size = sizeof(*pkt) + len + 1;
	pkt = kzalloc(size, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	pkt->type = 1;
	strscpy(pkt->tag, ATLAS_FB_EVENT, sizeof(pkt->tag));
	scnprintf(event_id_str, sizeof(event_id_str), "%u", event_id);
	strscpy(pkt->event_id, event_id_str, sizeof(pkt->event_id));
	pkt->len = len + 1;
	memcpy(pkt->data, payload, len);
	pkt->data[len] = '\0';

	ret = mm_fb_kevent_send_to_user(pkt);
	kfree(pkt);
	record_relation_first_event(event_id);
	return ret;
}

static void mm_fb_build_payload(const struct mm_kevent *ev, char *buf,
				size_t buf_sz)
{
	unsigned int lv = ev->level < FB_LEVEL_MAX ? ev->level : FB_ERROR;

	if (ev->module == OPLUS_MM_DIRVER_FB_EVENT_AUDIO) {
		scnprintf(buf, buf_sz, "fb_level@@%s$$func@@%s$$CT@@%d$$%s",
			  level_tag[lv], ev->name, ev->count,
			  ev->payload ? ev->payload : "NULL");
	} else {
		scnprintf(buf, buf_sz,
			  "EventName@@%s$$CT@@%d$$FT@@%lld$$ET@@%lld$$MSG@@%s",
			  ev->name, ev->count,
			  ktime_to_ms(ev->first) / 1000,
			  ktime_to_ms(ev->last) / 1000,
			  ev->payload ? ev->payload : "NULL");
	}
}

static void mm_fb_kevent_upload_jobs(struct work_struct *work)
{
	struct mm_kevent *ev;
	char *payload;
	ktime_t now;
	bool has_pending = false;

	payload = kzalloc(MAX_PAYLOAD_DATASIZE, GFP_KERNEL);
	if (!payload)
		return;

	mutex_lock(&mm_kevent_lock);
	now = ktime_get();
	list_for_each_entry(ev, &mm_kevent_list, head) {
		if (!ev->count || ktime_before(ev->last, ev->last_upload))
			continue;

		if (ev->count_limit && (ev->count_total % ev->count_limit == 0)) {
			ev->count_limit <<= 1;
			if (ev->count_limit > 4096U)
				ev->count_limit = 4096U;
		} else if (!ev->rate_limit_ms ||
			   ktime_before(now, ktime_add_ms(ev->last_upload,
							  ev->rate_limit_ms))) {
			has_pending = true;
			continue;
		}

		mm_fb_build_payload(ev, payload, MAX_PAYLOAD_DATASIZE);
		kfree(ev->payload);
		ev->payload = NULL;
		ev->count = 0;
		ev->last_upload = ktime_get();
		upload_mm_fb_kevent_locked(ev->event_id, payload);
	}
	mutex_unlock(&mm_kevent_lock);

	kfree(payload);

	if (has_pending && READ_ONCE(mm_fb_ready) && mm_kevent_wq)
		mod_delayed_work(mm_kevent_wq, &mm_kevent_upload_work,
				 60U * 60U * HZ);
}

static void mm_fb_pending_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct mm_kevent_pending *pend =
		container_of(dwork, struct mm_kevent_pending, dwork);
	struct mm_kevent *new_ev = pend->item;
	struct mm_kevent *ev;
	unsigned long flags;
	bool found = false;

	spin_lock_irqsave(&mm_pending_lock, flags);
	if (!list_empty(&pend->node)) {
		list_del_init(&pend->node);
		if (mm_pending_count)
			mm_pending_count--;
	}
	spin_unlock_irqrestore(&mm_pending_lock, flags);

	if (!new_ev) {
		kfree(pend);
		return;
	}

	if (new_ev->event_id == OPLUS_AUDIO_EVENTID_ADSP_CRASH)
		calc_fid(new_ev->payload);

	mutex_lock(&mm_kevent_lock);
	list_for_each_entry(ev, &mm_kevent_list, head) {
		if (strcmp(ev->name, new_ev->name) == 0) {
			found = true;
			break;
		}
	}

	if (!found) {
		if (mm_kevent_len >= MM_FB_EVENT_LIST_MAX) {
			char *payload = kzalloc(MAX_PAYLOAD_DATASIZE, GFP_KERNEL);

			if (payload) {
				mm_fb_build_payload(new_ev, payload,
						    MAX_PAYLOAD_DATASIZE);
				upload_mm_fb_kevent_locked(new_ev->event_id,
							   payload);
				kfree(payload);
			}
			kfree(new_ev->payload);
			kfree(new_ev);
		} else {
			new_ev->count = 1;
			new_ev->count_total = 1;
			list_add_tail(&new_ev->head, &mm_kevent_list);
			mm_kevent_len++;
		}
	} else {
		ev->count++;
		ev->count_total++;
		ev->last = new_ev->first;
		kfree(ev->payload);
		ev->payload = new_ev->payload;
		new_ev->payload = NULL;
		kfree(new_ev);
	}
	mutex_unlock(&mm_kevent_lock);

	kfree(pend);

	if (READ_ONCE(mm_fb_ready))
		mm_fb_kevent_upload_jobs(NULL);
}

static void mm_fb_kevent_upload_recv_user(int type, int flags, char *data)
{
	pr_debug("recv user type=0x%x flags=0x%x data=%s\n",
		 type, flags, data ? data : "");
}

int upload_mm_fb_kevent_limit(mm_fb_param *param)
{
	struct mm_kevent_pending *pend;
	struct mm_kevent *ev;
	unsigned long flags;
	size_t name_len;
	size_t pay_len;

	if (!READ_ONCE(mm_fb_ready) || !mm_kevent_wq || !param)
		return -EINVAL;

	if (param->level != FB_FATAL && param->level != FB_TEST &&
	    is_relation_event_limit(param->event_id))
		return -EAGAIN;

	name_len = strnlen(param->fn_ln, MAX_FUNC_LINE_SIZE - 1);
	pay_len = strnlen(param->payload, MAX_PAYLOAD_DATASIZE - 1);

	pend = kzalloc(sizeof(*pend), GFP_ATOMIC);
	if (!pend)
		return -ENOMEM;

	ev = kzalloc(sizeof(*ev) + name_len + 1, GFP_ATOMIC);
	if (!ev) {
		kfree(pend);
		return -ENOMEM;
	}

	ev->payload = kzalloc(pay_len + 1, GFP_ATOMIC);
	if (!ev->payload) {
		kfree(ev);
		kfree(pend);
		return -ENOMEM;
	}

	ev->module = param->module;
	ev->event_id = param->event_id;
	ev->level = param->level >= FB_LEVEL_MAX ? FB_ERROR : param->level;
	ev->count_limit = 1;
	ev->first = ktime_get();
	ev->last = ev->first;
	ev->last_upload = ev->first;
	ev->rate_limit_ms = param->limit_ms > INT_MAX ? INT_MAX : (int)param->limit_ms;
	memcpy(ev->name, param->fn_ln, name_len);
	ev->name[name_len] = '\0';
	memcpy(ev->payload, param->payload, pay_len);
	ev->payload[pay_len] = '\0';

	pend->item = ev;
	INIT_DELAYED_WORK(&pend->dwork, mm_fb_pending_work);

	spin_lock_irqsave(&mm_pending_lock, flags);
	if (!READ_ONCE(mm_fb_ready) || !mm_kevent_wq) {
		spin_unlock_irqrestore(&mm_pending_lock, flags);
		kfree(ev->payload);
		kfree(ev);
		kfree(pend);
		return -ENODEV;
	}
	if (mm_pending_count >= MM_FB_MAX_PENDING) {
		spin_unlock_irqrestore(&mm_pending_lock, flags);
		kfree(ev->payload);
		kfree(ev);
		kfree(pend);
		return -ENOSPC;
	}
	list_add_tail(&pend->node, &mm_pending_list);
	mm_pending_count++;
	queue_delayed_work(mm_kevent_wq, &pend->dwork,
			   param->delay_s > 0 ?
			   min_t(unsigned int, param->delay_s, 3600U) * HZ : 0);
	spin_unlock_irqrestore(&mm_pending_lock, flags);

	return 0;
}
EXPORT_SYMBOL_GPL(upload_mm_fb_kevent_limit);

int upload_mm_fb_kevent_to_atlas_limit(unsigned int event_id,
				       unsigned char *payload, int limit_ms)
{
	ktime_t now;
	int ret;

	if (!READ_ONCE(mm_fb_ready) || !payload)
		return -EINVAL;

	if (is_relation_event_limit(event_id))
		return -EAGAIN;

	mutex_lock(&mm_kevent_lock);
	now = ktime_get();
	if (limit_ms > 0 && g_limit.last_id == event_id &&
	    ktime_before(now, ktime_add_ms(g_limit.last_time, limit_ms))) {
		mutex_unlock(&mm_kevent_lock);
		return -EAGAIN;
	}

	ret = upload_mm_fb_kevent_locked(event_id, (const char *)payload);
	g_limit.last_id = event_id;
	g_limit.last_time = now;
	mutex_unlock(&mm_kevent_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(upload_mm_fb_kevent_to_atlas_limit);

int upload_mm_kevent_fb_data(unsigned int event_id, const char *payload)
{
	return upload_mm_fb_kevent_to_atlas_limit(event_id,
						  (unsigned char *)payload,
						  MM_FB_KEY_RATELIMIT_NONE);
}
EXPORT_SYMBOL_GPL(upload_mm_kevent_fb_data);

enum {
	TAG_ID = 0,
	TAG_LEVEL,
	TAG_DELAY,
	TAG_LIMIT,
	TAG_FN_LN,
	TAG_MAX,
};

static bool is_digit_char(char c)
{
	return c >= '0' && c <= '9';
}

static ssize_t mm_fb_write(struct file *file, const char __user *buf,
			   size_t count, loff_t *lo)
{
	mm_fb_param *param;
	char *r_buf;
	size_t to_copy;
	size_t len;
	unsigned int tags[TAG_MAX] = {};
	unsigned int tag_num = 0;

	if (!READ_ONCE(mm_fb_ready))
		return -ENODEV;
	if (count == 0)
		return -EINVAL;

	r_buf = kzalloc(MAX_PAYLOAD_DATASIZE, GFP_KERNEL);
	param = kzalloc(sizeof(*param), GFP_KERNEL);
	if (!r_buf || !param) {
		kfree(param);
		kfree(r_buf);
		return -ENOMEM;
	}

	to_copy = min_t(size_t, count, MAX_PAYLOAD_DATASIZE - 1);
	if (copy_from_user(r_buf, buf, to_copy)) {
		kfree(param);
		kfree(r_buf);
		return -EFAULT;
	}
	r_buf[to_copy] = '\0';
	len = strlen(r_buf);

	if (r_buf[0] == '#') {
		char *p1 = r_buf + 1;
		char *p2 = strchr(p1, '#');
		size_t offset;
		size_t fn_len;

		if (!p2)
			goto out;
		offset = (size_t)(p2 - r_buf) + 1;
		if (offset > len)
			goto out;

		while (p1 < p2 && tag_num < TAG_MAX) {
			if (is_digit_char(*p1) && tag_num < TAG_FN_LN) {
				if (tags[tag_num] > 10000000U)
					goto out;
				tags[tag_num] = tags[tag_num] * 10U +
						(unsigned int)(*p1 - '0');
			} else if (*p1 == ':' && tag_num < TAG_FN_LN) {
				tag_num++;
			} else if (tag_num == TAG_FN_LN) {
				fn_len = min_t(size_t, (size_t)(p2 - p1),
					       MAX_FUNC_LINE_SIZE - 1);
				memcpy(param->fn_ln, p1, fn_len);
				param->fn_ln[fn_len] = '\0';
				break;
			} else {
				goto out;
			}
			p1++;
		}

		if (tag_num != TAG_FN_LN)
			goto out;
		if (tags[TAG_ID] < OPLUS_AUDIO_EVENTID_ADSP_CRASH ||
		    tags[TAG_ID] > OPLUS_MM_EVENTID_MAX)
			goto out;
		if (tags[TAG_LEVEL] >= FB_LEVEL_MAX)
			tags[TAG_LEVEL] = FB_ERROR;
		if (tags[TAG_LIMIT] == 0)
			tags[TAG_LIMIT] = MM_FB_HAL_LIMIT_S;
		else
			tags[TAG_LIMIT] = min_t(unsigned int, tags[TAG_LIMIT],
						INT_MAX / 1000U);

		param->module = OPLUS_MM_DIRVER_FB_EVENT_AUDIO;
		param->event_id = tags[TAG_ID];
		param->level = tags[TAG_LEVEL];
		param->delay_s = tags[TAG_DELAY];
		param->limit_ms = tags[TAG_LIMIT] * 1000U;
		strscpy(param->payload, r_buf + offset, sizeof(param->payload));
		upload_mm_fb_kevent_limit(param);
	} else if (len > MM_FB_EVENTID_LEN && r_buf[MM_FB_EVENTID_LEN] == ':') {
		size_t idx;

		for (idx = 0; idx < MM_FB_EVENTID_LEN; idx++) {
			if (!is_digit_char(r_buf[idx]))
				goto out;
			tags[TAG_ID] = tags[TAG_ID] * 10U +
				       (unsigned int)(r_buf[idx] - '0');
		}
		upload_mm_fb_kevent_to_atlas_limit(
			tags[TAG_ID],
			(unsigned char *)(r_buf + MM_FB_EVENTID_LEN + 1),
			(int)(MM_FB_HAL_LIMIT_S * 1000U));
	}

out:
	kfree(param);
	kfree(r_buf);
	return count;
}

static ssize_t mm_fb_read(struct file *file, char __user *buf, size_t count,
			  loff_t *ppos)
{
	return 0;
}

static const struct proc_ops mm_fb_fops = {
	.proc_write = mm_fb_write,
	.proc_read = mm_fb_read,
	.proc_open = simple_open,
	.proc_lseek = noop_llseek,
};

static ssize_t adsp_crash_cause_read(struct file *file, char __user *buf,
				     size_t count, loff_t *off)
{
	char page[MM_FB_CAUSENAME_SIZE];
	size_t len;

	mutex_lock(&mm_kevent_lock);
	len = scnprintf(page, sizeof(page), "%s", fid);
	mutex_unlock(&mm_kevent_lock);

	return simple_read_from_buffer(buf, count, off, page, len);
}

static const struct proc_ops adsp_crash_cause_fops = {
	.proc_read = adsp_crash_cause_read,
	.proc_open = simple_open,
	.proc_lseek = default_llseek,
};

static int __init mm_fb_kevent_init(void)
{
	mm_kevent_wq = alloc_ordered_workqueue("mm_kevent_wq", 0);
	if (!mm_kevent_wq)
		return -ENOMEM;

	g_limit.last_id = UINT_MAX;
	g_limit.last_time = 0;

	mm_fb_kevent_set_recv_user(mm_fb_kevent_upload_recv_user);

	mm_fb_entry = proc_create("mm_fb", 0660, NULL, &mm_fb_fops);
	if (mm_fb_entry)
		proc_set_user(mm_fb_entry, GLOBAL_ROOT_UID,
			      MM_FB_ANDROID_SYSTEM_GID);
	else
		pr_warn("failed to create /proc/mm_fb\n");

	adsp_crash_entry = proc_create("adsp_crash_cause", 0660, NULL,
				       &adsp_crash_cause_fops);
	if (adsp_crash_entry)
		proc_set_user(adsp_crash_entry, GLOBAL_ROOT_UID,
			      MM_FB_ANDROID_SYSTEM_GID);
	else
		pr_warn("failed to create /proc/adsp_crash_cause\n");

	WRITE_ONCE(mm_fb_ready, true);
	pr_info("initialized version=%s\n", MM_FB_VERSION);
	return 0;
}

static void __exit mm_fb_kevent_deinit(void)
{
	struct mm_kevent_pending *pend;
	struct mm_kevent *ev, *tmp;
	unsigned long flags;
	bool cancelled;

	WRITE_ONCE(mm_fb_ready, false);
	proc_remove(adsp_crash_entry);
	adsp_crash_entry = NULL;
	proc_remove(mm_fb_entry);
	mm_fb_entry = NULL;

	mm_fb_kevent_set_recv_user(NULL);

	for (;;) {
		cancelled = false;
		spin_lock_irqsave(&mm_pending_lock, flags);
		pend = list_first_entry_or_null(&mm_pending_list,
						struct mm_kevent_pending, node);
		if (pend) {
			list_del_init(&pend->node);
			if (mm_pending_count)
				mm_pending_count--;
			/* Non-blocking cancel under lock avoids UAF with worker kfree(pend). */
			cancelled = cancel_delayed_work(&pend->dwork);
		}
		spin_unlock_irqrestore(&mm_pending_lock, flags);
		if (!pend)
			break;
		if (cancelled) {
			if (pend->item) {
				kfree(pend->item->payload);
				kfree(pend->item);
			}
			kfree(pend);
		}
	}

	if (mm_kevent_wq)
		flush_workqueue(mm_kevent_wq);
	cancel_delayed_work_sync(&mm_kevent_upload_work);
	if (mm_kevent_wq) {
		destroy_workqueue(mm_kevent_wq);
		mm_kevent_wq = NULL;
	}

	mutex_lock(&mm_kevent_lock);
	list_for_each_entry_safe(ev, tmp, &mm_kevent_list, head) {
		list_del(&ev->head);
		kfree(ev->payload);
		kfree(ev);
	}
	mm_kevent_len = 0;
	mutex_unlock(&mm_kevent_lock);

	pr_info("unloaded\n");
}

module_init(mm_fb_kevent_init);
module_exit(mm_fb_kevent_deinit);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPlus multimedia feedback rate-limited reporter");
