// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus Wi-Fi SWTP (SAR/antenna proximity) monitor with graceful DT/GPIO
 * fallback on Marble. Exposes /proc/swtp_status (plus donor alias
 * /proc/swtp_status_value) and generic netlink family "oplus_swtp".
 */

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/interrupt.h>
#include <linux/uidgid.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/of_irq.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <net/genetlink.h>

#define SWTP_MAX_PINS			5
#define SWTP_EINT_PIN_PLUG_OUT		0
#define SWTP_EINT_PIN_PLUG_IN		1
#define SWTP_NO_TX_POWER		0
#define SWTP_DO_TX_POWER		1

#define SWTP_GENL_FAMILY_NAME		"oplus_swtp"
#define SWTP_GENL_VERSION		1

enum {
	SWTP_CMD_UNSPEC,
	SWTP_CMD_GET_STATUS,
	SWTP_CMD_EVENT,
	__SWTP_CMD_MAX,
};
#define SWTP_CMD_MAX (__SWTP_CMD_MAX - 1)

enum {
	SWTP_ATTR_UNSPEC,
	SWTP_ATTR_STATUS,	/* u32 */
	SWTP_ATTR_SET_PID,	/* u32, ignored: sender portid used */
	__SWTP_ATTR_MAX,
};
#define SWTP_ATTR_MAX (__SWTP_ATTR_MAX - 1)

struct swtp_state {
	spinlock_t lock;
	int irq[SWTP_MAX_PINS];
	int gpio[SWTP_MAX_PINS];
	u32 eint_type[SWTP_MAX_PINS];
	u32 pin_state[SWTP_MAX_PINS];
	u32 tx_power_mode;
	u32 listener_pid;
	bool dt_bound;
	bool unloading;
	struct work_struct notify_work;
};

static const char *const swtp_compat_names[SWTP_MAX_PINS] = {
	"oplus,swtp0-eint",
	"oplus,swtp1-eint",
	"oplus,swtp2-eint",
	"oplus,swtp3-eint",
	"oplus,swtp4-eint",
};

static const char *const swtp_irq_names[SWTP_MAX_PINS] = {
	"swtp0-eint", "swtp1-eint", "swtp2-eint", "swtp3-eint", "swtp4-eint",
};

static struct swtp_state g_swtp;
static struct proc_dir_entry *swtp_proc;
static struct proc_dir_entry *swtp_proc_alias;
static struct genl_family swtp_genl_family;

static void swtp_notify_work_fn(struct work_struct *work)
{
	struct sk_buff *skb;
	u32 status, pid;
	void *head;

	if (READ_ONCE(g_swtp.unloading))
		return;
	status = READ_ONCE(g_swtp.tx_power_mode);
	pid = READ_ONCE(g_swtp.listener_pid);
	if (!pid)
		return;

	skb = genlmsg_new(nla_total_size(sizeof(u32)), GFP_KERNEL);
	if (!skb)
		return;
	head = genlmsg_put(skb, pid, 0, &swtp_genl_family, 0, SWTP_CMD_EVENT);
	if (!head || nla_put_u32(skb, SWTP_ATTR_STATUS, status)) {
		nlmsg_free(skb);
		return;
	}
	genlmsg_end(skb, head);
	if (genlmsg_unicast(&init_net, skb, pid) == -ECONNREFUSED)
		WRITE_ONCE(g_swtp.listener_pid, 0);
}

static irqreturn_t swtp_irq_handler(int irq, void *data)
{
	struct swtp_state *swtp = data;
	unsigned long flags;
	u32 mode = SWTP_DO_TX_POWER;
	u32 new_type;
	int target_irq;
	int i;

	spin_lock_irqsave(&swtp->lock, flags);
	for (i = 0; i < SWTP_MAX_PINS; i++) {
		if (READ_ONCE(swtp->irq[i]) == irq)
			break;
	}
	if (i == SWTP_MAX_PINS) {
		spin_unlock_irqrestore(&swtp->lock, flags);
		return IRQ_NONE;
	}

	swtp->eint_type[i] = (swtp->eint_type[i] == IRQ_TYPE_LEVEL_LOW) ?
			     IRQ_TYPE_LEVEL_HIGH : IRQ_TYPE_LEVEL_LOW;
	new_type = swtp->eint_type[i];
	target_irq = swtp->irq[i];
	swtp->pin_state[i] = (swtp->pin_state[i] == SWTP_EINT_PIN_PLUG_IN) ?
			     SWTP_EINT_PIN_PLUG_OUT : SWTP_EINT_PIN_PLUG_IN;

	for (i = 0; i < SWTP_MAX_PINS; i++) {
		if (swtp->pin_state[i] == SWTP_EINT_PIN_PLUG_IN) {
			mode = SWTP_NO_TX_POWER;
			break;
		}
	}
	WRITE_ONCE(swtp->tx_power_mode, mode);
	spin_unlock_irqrestore(&swtp->lock, flags);

	irq_set_irq_type(target_irq, new_type);

	if (!READ_ONCE(swtp->unloading))
		schedule_work(&swtp->notify_work);
	return IRQ_HANDLED;
}

static int swtp_status_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", READ_ONCE(g_swtp.tx_power_mode));
	return 0;
}

static int swtp_genl_get_status(struct sk_buff *skb, struct genl_info *info)
{
	struct sk_buff *reply;
	void *head;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1001)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1010)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!info || !info->snd_portid)
		return -EINVAL;
	if (READ_ONCE(g_swtp.unloading))
		return -ENODEV;
	if (info->attrs[SWTP_ATTR_SET_PID])
		WRITE_ONCE(g_swtp.listener_pid, info->snd_portid);

	reply = genlmsg_new(nla_total_size(sizeof(u32)), GFP_KERNEL);
	if (!reply)
		return -ENOMEM;
	head = genlmsg_iput(reply, info);
	if (!head || nla_put_u32(reply, SWTP_ATTR_STATUS,
				 READ_ONCE(g_swtp.tx_power_mode))) {
		nlmsg_free(reply);
		return -EMSGSIZE;
	}
	genlmsg_end(reply, head);
	return genlmsg_reply(reply, info);
}

static const struct nla_policy swtp_policy[SWTP_ATTR_MAX + 1] = {
	[SWTP_ATTR_STATUS]	= { .type = NLA_REJECT },
	[SWTP_ATTR_SET_PID]	= { .type = NLA_U32 },
};

static const struct genl_ops swtp_genl_ops[] = {
	{
		.cmd = SWTP_CMD_GET_STATUS,
		.flags = 0,
		.doit = swtp_genl_get_status,
	},
};

static struct genl_family swtp_genl_family = {
	.name = SWTP_GENL_FAMILY_NAME,
	.version = SWTP_GENL_VERSION,
	.maxattr = SWTP_ATTR_MAX,
	.policy = swtp_policy,
	.module = THIS_MODULE,
	.ops = swtp_genl_ops,
	.n_ops = ARRAY_SIZE(swtp_genl_ops),
	.resv_start_op = SWTP_CMD_MAX + 1,
};

static void swtp_probe_dt(void)
{
	int i;

	for (i = 0; i < SWTP_MAX_PINS; i++) {
		struct device_node *np;
		u32 ints[2] = {};
		int gpio, irq, ret;

		np = of_find_compatible_node(NULL, NULL, swtp_compat_names[i]);
		if (!np)
			continue;
		gpio = of_get_named_gpio(np, "deb-gpios", 0);
		irq = irq_of_parse_and_map(np, 0);
		of_property_read_u32_array(np, "interrupts", ints,
					   ARRAY_SIZE(ints));
		of_node_put(np);
		if (irq <= 0)
			continue;
		g_swtp.gpio[i] = gpio;
		g_swtp.eint_type[i] = ints[1] ? ints[1] : IRQ_TYPE_LEVEL_LOW;
		WRITE_ONCE(g_swtp.irq[i], irq);
		ret = request_threaded_irq(irq, NULL, swtp_irq_handler,
					   IRQF_ONESHOT | IRQF_TRIGGER_NONE,
					   swtp_irq_names[i], &g_swtp);
		if (!ret) {
			g_swtp.dt_bound = true;
		} else {
			WRITE_ONCE(g_swtp.irq[i], 0);
		}
	}
}

static int __init oplus_wifi_swtp_init(void)
{
	int ret, i;

	spin_lock_init(&g_swtp.lock);
	INIT_WORK(&g_swtp.notify_work, swtp_notify_work_fn);
	g_swtp.tx_power_mode = SWTP_DO_TX_POWER;
	for (i = 0; i < SWTP_MAX_PINS; i++) {
		g_swtp.gpio[i] = -1;
		g_swtp.pin_state[i] = SWTP_EINT_PIN_PLUG_OUT;
	}

	ret = genl_register_family(&swtp_genl_family);
	if (ret)
		return ret;

	swtp_proc = proc_create_single("swtp_status", 0444, NULL,
				       swtp_status_show);
	if (!swtp_proc) {
		genl_unregister_family(&swtp_genl_family);
		return -ENOMEM;
	}
	swtp_proc_alias = proc_create_single("swtp_status_value", 0444, NULL,
					     swtp_status_show);

	swtp_probe_dt();
	return 0;
}

static void __exit oplus_wifi_swtp_exit(void)
{
	int i;

	WRITE_ONCE(g_swtp.unloading, true);
	if (swtp_proc_alias) {
		remove_proc_entry("swtp_status_value", NULL);
		swtp_proc_alias = NULL;
	}
	if (swtp_proc) {
		remove_proc_entry("swtp_status", NULL);
		swtp_proc = NULL;
	}
	for (i = 0; i < SWTP_MAX_PINS; i++) {
		if (g_swtp.irq[i] > 0) {
			free_irq(g_swtp.irq[i], &g_swtp);
			g_swtp.irq[i] = 0;
		}
	}
	cancel_work_sync(&g_swtp.notify_work);
	genl_unregister_family(&swtp_genl_family);
}

module_init(oplus_wifi_swtp_init);
module_exit(oplus_wifi_swtp_exit);
MODULE_DESCRIPTION("OPlus Wi-Fi SWTP monitor with graceful DT/GPIO fallback");
MODULE_LICENSE("GPL v2");
