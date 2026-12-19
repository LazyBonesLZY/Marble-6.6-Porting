// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus silent/SAU powerkey press counter (/proc/oplus_saupwk/sau_pwknum).
 * Read-only input observer.
 */
#define pr_fmt(fmt) "oplus_saupwk: " fmt

#include <linux/atomic.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uidgid.h>

static bool saupwk_en;
module_param(saupwk_en, bool, 0644);
MODULE_PARM_DESC(saupwk_en, "Enable SAU/silent reboot powerkey counting");

static atomic_t sau_pwknum = ATOMIC_INIT(0);
static atomic_t saupwk_read_once = ATOMIC_INIT(0);
static struct proc_dir_entry *saupwk_dir;

static void saupwk_event(struct input_handle *handle, unsigned int type,
			 unsigned int code, int value)
{
	if (!READ_ONCE(saupwk_en) || atomic_read(&saupwk_read_once))
		return;
	if (type == EV_KEY && code == KEY_POWER && value == 1)
		atomic_inc(&sau_pwknum);
}

static int saupwk_connect(struct input_handler *handler,
			  struct input_dev *dev,
			  const struct input_device_id *id)
{
	struct input_handle *handle;
	int err;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "oplus_saupwk";

	err = input_register_handle(handle);
	if (err)
		goto err_free;
	err = input_open_device(handle);
	if (err)
		goto err_unreg;
	return 0;

err_unreg:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return err;
}

static void saupwk_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id saupwk_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_KEYBIT,
		.evbit = { BIT_MASK(EV_KEY) },
		.keybit = { [BIT_WORD(KEY_POWER)] = BIT_MASK(KEY_POWER) },
	},
	{ },
};

static struct input_handler saupwk_handler = {
	.event		= saupwk_event,
	.connect	= saupwk_connect,
	.disconnect	= saupwk_disconnect,
	.name		= "oplus_saupwk_input",
	.id_table	= saupwk_ids,
};

static int sau_pwknum_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&sau_pwknum));
	atomic_set(&saupwk_read_once, 1);
	return 0;
}

static int saupwk_en_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", READ_ONCE(saupwk_en) ? 1 : 0);
	return 0;
}

static int __init oplus_saupwk_init(void)
{
	int ret;

	saupwk_dir = proc_mkdir("oplus_saupwk", NULL);
	if (!saupwk_dir)
		return -ENOMEM;

	proc_create_single("sau_pwknum", 0444, saupwk_dir, sau_pwknum_show);
	proc_create_single("enabled", 0444, saupwk_dir, saupwk_en_show);

	ret = input_register_handler(&saupwk_handler);
	if (ret) {
		proc_remove(saupwk_dir);
		saupwk_dir = NULL;
		return ret;
	}
	return 0;
}

static void __exit oplus_saupwk_exit(void)
{
	proc_remove(saupwk_dir);
	saupwk_dir = NULL;
	input_unregister_handler(&saupwk_handler);
}

module_init(oplus_saupwk_init);
module_exit(oplus_saupwk_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus silent/SAU powerkey counter (Marble 6.6)");
