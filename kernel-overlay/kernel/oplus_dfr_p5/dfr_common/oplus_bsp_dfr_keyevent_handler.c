// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only generic key event notifier for OPlus DFR observers.
 * Never consumes or alters normal input events.
 */
#define pr_fmt(fmt) "oplus_keyevent_handler: " fmt

#include <linux/atomic.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/slab.h>

#include "keyevent_handler.h"

static ATOMIC_NOTIFIER_HEAD(keyevent_notifier_chain);
static atomic_t registered_events[KEY_MAX];

int keyevent_register_notifier(struct notifier_block *nb,
			       const unsigned int *events, size_t nr)
{
	size_t i;
	int ret;

	if (!nb || (!events && nr))
		return -EINVAL;

	ret = atomic_notifier_chain_register(&keyevent_notifier_chain, nb);
	if (ret)
		return ret;

	for (i = 0; i < nr; i++) {
		if (events[i] < KEY_MAX)
			atomic_inc(&registered_events[events[i]]);
	}
	return 0;
}
EXPORT_SYMBOL_GPL(keyevent_register_notifier);

int keyevent_unregister_notifier(struct notifier_block *nb,
				 const unsigned int *events, size_t nr)
{
	size_t i;

	if (!nb || (!events && nr))
		return -EINVAL;

	for (i = 0; i < nr; i++) {
		if (events[i] < KEY_MAX)
			atomic_dec_if_positive(&registered_events[events[i]]);
	}
	return atomic_notifier_chain_unregister(&keyevent_notifier_chain, nb);
}
EXPORT_SYMBOL_GPL(keyevent_unregister_notifier);

static void keyevent_event(struct input_handle *handle, unsigned int type,
			   unsigned int code, int value)
{
	struct keyevent_notifier_param param;

	if (type != EV_KEY || code >= KEY_MAX)
		return;
	if (!atomic_read(&registered_events[code]))
		return;

	param.keycode = code;
	param.down = value;
	atomic_notifier_call_chain(&keyevent_notifier_chain, 0, &param);
}

static int keyevent_connect(struct input_handler *handler,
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
	handle->name = "oplus_keyevent_notifier";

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

static void keyevent_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id keyevent_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ },
};

static struct input_handler keyevent_input_handler = {
	.event		= keyevent_event,
	.connect	= keyevent_connect,
	.disconnect	= keyevent_disconnect,
	.name		= "oplus_keyevent_handler",
	.id_table	= keyevent_ids,
};

static int __init oplus_keyevent_handler_init(void)
{
	int ret;

	ret = input_register_handler(&keyevent_input_handler);
	if (ret)
		pr_err("input_register_handler failed: %d\n", ret);
	return ret;
}

static void __exit oplus_keyevent_handler_exit(void)
{
	input_unregister_handler(&keyevent_input_handler);
}

module_init(oplus_keyevent_handler_init);
module_exit(oplus_keyevent_handler_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus read-only keyevent notifier (Marble 6.6)");
