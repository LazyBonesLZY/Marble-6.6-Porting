// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble P1 /proc/oplus_afs_config/{afs_config,afs_enable} (ColorOS 'q' ioctl ABI).
 * Fixes donor sleeping-in-atomic bugs (GFP_KERNEL + mutex + RCU + compat32).
 */
#include <linux/compat.h>
#include <linux/marble_sa.h>
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "sa_internal.h"

#define AFS_CONFIG_MAGIC	'q'
#define AFS_SCENE_MAX_LIMIT	4096

struct scene_config {
	int scene_type;
	char animation_type;
	char enhance_level;
	char brk_type;
	char enable;
};

struct afs_config_user {
	int version;
	int scene_type_max;
	struct scene_config __user *scenes;
};

#ifdef CONFIG_COMPAT
struct compat_afs_config_user {
	s32 version;
	s32 scene_type_max;
	compat_uptr_t scenes;
};
#define IOCTL_AFS_CONFIG_UPDATE32	_IOW(AFS_CONFIG_MAGIC, 1, struct compat_afs_config_user)
#endif

struct scene_config_request {
	int scene_type;
	struct scene_config scene_config;
};

static_assert(sizeof(struct scene_config) == 8);
static_assert(sizeof(struct scene_config_request) == 12);

#define IOCTL_AFS_CONFIG_UPDATE		_IOW(AFS_CONFIG_MAGIC, 1, struct afs_config_user)
#define IOCTL_AFS_CONFIG_GET_SCENE	_IOR(AFS_CONFIG_MAGIC, 2, struct scene_config_request)

struct afs_table {
	int version;
	int count;
	struct scene_config *scenes;
};

static DEFINE_MUTEX(afs_update_lock);
static struct afs_table __rcu *afs_current;
static u32 afs_enable = 1;
static struct proc_dir_entry *afs_dir;

static int afs_update_table(int version, int scene_type_max,
			    const struct scene_config __user *u_scenes)
{
	struct afs_table *next, *old;
	size_t n;

	if (!msa_privileged())
		return -EPERM;
	if (!u_scenes || scene_type_max < 0 || scene_type_max >= AFS_SCENE_MAX_LIMIT)
		return -EINVAL;
	n = (size_t)scene_type_max + 1;

	next = kzalloc(sizeof(*next), GFP_KERNEL);
	if (!next)
		return -ENOMEM;
	next->scenes = kvcalloc(n, sizeof(*next->scenes), GFP_KERNEL);
	if (!next->scenes) {
		kfree(next);
		return -ENOMEM;
	}
	if (copy_from_user(next->scenes, u_scenes, n * sizeof(*next->scenes))) {
		kvfree(next->scenes);
		kfree(next);
		return -EFAULT;
	}
	next->version = version;
	next->count = (int)n;

	mutex_lock(&afs_update_lock);
	old = rcu_replace_pointer(afs_current, next, lockdep_is_held(&afs_update_lock));
	mutex_unlock(&afs_update_lock);

	if (old) {
		synchronize_rcu();
		kvfree(old->scenes);
		kfree(old);
	}
	return 0;
}

bool afs_config_get_scene(int scene_type, int *anim_type, int *enhance_level)
{
	struct afs_table *tbl;
	bool ok = false;

	if (!READ_ONCE(afs_enable) || scene_type < 0)
		return false;
	rcu_read_lock();
	tbl = rcu_dereference(afs_current);
	if (tbl && scene_type < tbl->count && tbl->scenes[scene_type].enable) {
		/* Plain char is unsigned on arm64; sign-extend -1 (0xff) sentinels. */
		if (anim_type)
			*anim_type = (s8)tbl->scenes[scene_type].animation_type;
		if (enhance_level)
			*enhance_level = (s8)tbl->scenes[scene_type].enhance_level;
		ok = true;
	}
	rcu_read_unlock();
	return ok;
}
EXPORT_SYMBOL_GPL(afs_config_get_scene);

static int afs_get_scene(struct scene_config_request __user *u_req)
{
	struct scene_config_request req;
	struct afs_table *tbl;
	int ret = -ENOENT;

	if (copy_from_user(&req, u_req, sizeof(req)))
		return -EFAULT;
	if (req.scene_type < 0)
		return -EINVAL;

	rcu_read_lock();
	tbl = rcu_dereference(afs_current);
	if (tbl && req.scene_type < tbl->count) {
		req.scene_config = tbl->scenes[req.scene_type];
		ret = 0;
	}
	rcu_read_unlock();

	if (ret)
		return ret;
	return copy_to_user(u_req, &req, sizeof(req)) ? -EFAULT : 0;
}

static long afs_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	if (cmd == IOCTL_AFS_CONFIG_UPDATE) {
		struct afs_config_user cfg;

		if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
			return -EFAULT;
		return afs_update_table(cfg.version, cfg.scene_type_max, cfg.scenes);
	}
	if (cmd == IOCTL_AFS_CONFIG_GET_SCENE)
		return afs_get_scene((struct scene_config_request __user *)arg);
	return -ENOTTY;
}

#ifdef CONFIG_COMPAT
static long afs_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	if (cmd == IOCTL_AFS_CONFIG_UPDATE32) {
		struct compat_afs_config_user c;

		if (copy_from_user(&c, compat_ptr(arg), sizeof(c)))
			return -EFAULT;
		return afs_update_table(c.version, c.scene_type_max, compat_ptr(c.scenes));
	}
	if (cmd == IOCTL_AFS_CONFIG_GET_SCENE)
		return afs_get_scene(compat_ptr(arg));
	return -ENOTTY;
}
#endif

static int afs_config_show(struct seq_file *m, void *unused)
{
	struct afs_table *tbl;
	int i;

	if (!msa_privileged())
		return -EPERM;
	rcu_read_lock();
	tbl = rcu_dereference(afs_current);
	if (!tbl) {
		seq_puts(m, "empty\n");
	} else {
		seq_printf(m, "version=%d count=%d\n", tbl->version, tbl->count);
		for (i = 0; i < tbl->count; i++) {
			const struct scene_config *s = &tbl->scenes[i];

			if (s->enable || s->scene_type)
				seq_printf(m, "scene=%d anim=%d enh=%d brk=%d en=%d\n",
					   s->scene_type, s->animation_type,
					   s->enhance_level, s->brk_type, s->enable);
		}
	}
	rcu_read_unlock();
	return 0;
}

static int afs_config_open(struct inode *inode, struct file *file)
{
	return single_open(file, afs_config_show, NULL);
}

static const struct proc_ops afs_config_ops = {
	.proc_open = afs_config_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
	.proc_ioctl = afs_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = afs_compat_ioctl,
#endif
};

static int afs_enable_show(struct seq_file *m, void *unused)
{
	seq_printf(m, "%u\n", READ_ONCE(afs_enable));
	return 0;
}

static int afs_enable_open(struct inode *inode, struct file *file)
{
	return single_open(file, afs_enable_show, NULL);
}

static ssize_t afs_enable_write(struct file *file, const char __user *buf,
				size_t count, loff_t *pos)
{
	char text[16];
	u32 val;

	if (!msa_privileged())
		return -EPERM;
	if (!count || count >= sizeof(text))
		return -EINVAL;
	if (copy_from_user(text, buf, count))
		return -EFAULT;
	if (memchr(text, '\0', count))
		return -EINVAL;
	text[count] = '\0';
	if (kstrtou32(strim(text), 10, &val) || val > 1)
		return -EINVAL;
	WRITE_ONCE(afs_enable, val);
	return count;
}

static const struct proc_ops afs_enable_ops = {
	.proc_open = afs_enable_open,
	.proc_read = seq_read,
	.proc_write = afs_enable_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

int afs_config_init(void)
{
	struct proc_dir_entry *e;

	afs_dir = proc_mkdir("oplus_afs_config", NULL);
	if (!afs_dir)
		return -ENOMEM;
	e = proc_create("afs_config", 0660, afs_dir, &afs_config_ops);
	if (!e)
		goto fail;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));

	e = proc_create("afs_enable", 0660, afs_dir, &afs_enable_ops);
	if (!e)
		goto fail;
	proc_set_user(e, GLOBAL_ROOT_UID, KGIDT_INIT(1000));
	return 0;

fail:
	proc_remove(afs_dir);
	afs_dir = NULL;
	return -ENOMEM;
}

void afs_config_exit(void)
{
	struct afs_table *old;

	proc_remove(afs_dir);
	afs_dir = NULL;
	mutex_lock(&afs_update_lock);
	old = rcu_replace_pointer(afs_current, NULL, lockdep_is_held(&afs_update_lock));
	mutex_unlock(&afs_update_lock);
	if (old) {
		synchronize_rcu();
		kvfree(old->scenes);
		kfree(old);
	}
}
