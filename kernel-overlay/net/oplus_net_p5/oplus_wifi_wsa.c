// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus Wi-Fi Smart Antenna (WSA) driver with /proc/oplus_wsa/ entries and
 * generic netlink family "WSA_GEN_NL". Gracefully stays idle when the
 * "oplus,wlan-wsa" DT node is absent on Marble.
 */

#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/uidgid.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/regulator/consumer.h>
#include <linux/seq_file.h>
#include <net/genetlink.h>

enum {
	OPLUS_WSA_PRIMARY_ANT	= 0x13,
	OPLUS_WSA_SECONDARY_ANT	= 0x14,
};

enum {
	WSA_ATTR_UNSPEC,
	WSA_ATTR_ANT_IDX,
	__WSA_ATTR_MAX,
};
#define WSA_ATTR_MAX (__WSA_ATTR_MAX - 1)

enum {
	WSA_CMD_UNSPEC,
	WSA_CMD_SWITCH_ANT,
	__WSA_CMD_MAX,
};
#define WSA_CMD_MAX (__WSA_CMD_MAX - 1)

static DEFINE_MUTEX(wsa_lock);
static struct pinctrl *wsa_pinctl;
static struct pinctrl_state *wsa_state_high;
static struct pinctrl_state *wsa_state_low;
static struct regulator *wsa_vdd;
static struct proc_dir_entry *wsa_proc_dir;
static int wsa_ant_level;

static int wsa_select_locked(int secondary)
{
	struct pinctrl_state *st;
	int ret;

	if (!wsa_pinctl || !wsa_state_high || !wsa_state_low)
		return -ENOENT;
	st = secondary ? wsa_state_high : wsa_state_low;
	ret = pinctrl_select_state(wsa_pinctl, st);
	if (!ret) {
		udelay(1);
		wsa_ant_level = secondary ? 1 : 0;
	}
	return ret;
}

static int wsa_doit(struct sk_buff *skb, struct genl_info *info)
{
	u32 cmd;
	int ret;

	if (!uid_eq(current_uid(), GLOBAL_ROOT_UID) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1000)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1001)) &&
	    !uid_eq(current_uid(), KUIDT_INIT(1010)) &&
	    !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!info || !info->attrs[WSA_ATTR_ANT_IDX])
		return -EINVAL;
	cmd = nla_get_u32(info->attrs[WSA_ATTR_ANT_IDX]);

	mutex_lock(&wsa_lock);
	switch (cmd) {
	case OPLUS_WSA_SECONDARY_ANT:
		ret = wsa_select_locked(1);
		break;
	case OPLUS_WSA_PRIMARY_ANT:
		ret = wsa_select_locked(0);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&wsa_lock);
	return ret;
}

static const struct nla_policy wsa_cmd_policy[WSA_ATTR_MAX + 1] = {
	[WSA_ATTR_ANT_IDX] = { .type = NLA_U32 },
};

static const struct genl_ops wsa_ops[] = {
	{
		.cmd = WSA_CMD_SWITCH_ANT,
		.flags = 0,
		.doit = wsa_doit,
	},
};

static struct genl_family wsa_family = {
	.name = "WSA_GEN_NL",
	.version = 1,
	.maxattr = WSA_ATTR_MAX,
	.policy = wsa_cmd_policy,
	.module = THIS_MODULE,
	.ops = wsa_ops,
	.n_ops = ARRAY_SIZE(wsa_ops),
	.resv_start_op = WSA_CMD_MAX + 1,
};

static int oplus_wsa_param_set(const char *val, const struct kernel_param *kp)
{
	int level, ret;

	if (!val)
		return -EINVAL;
	ret = kstrtoint(val, 10, &level);
	if (ret || (level != 0 && level != 1))
		return -EINVAL;

	mutex_lock(&wsa_lock);
	ret = wsa_select_locked(level);
	mutex_unlock(&wsa_lock);
	return ret;
}

static const struct kernel_param_ops oplus_wsa_param_ops = {
	.set = oplus_wsa_param_set,
	.get = param_get_int,
};

module_param_cb(oplus_wsa, &oplus_wsa_param_ops, &wsa_ant_level, 0644);

static int wsa_status_show(struct seq_file *m, void *v)
{
	mutex_lock(&wsa_lock);
	seq_printf(m, "bound=%u level=%d\n", wsa_pinctl ? 1U : 0U,
		   wsa_ant_level);
	mutex_unlock(&wsa_lock);
	return 0;
}

static int wsa_ant_show(struct seq_file *m, void *v)
{
	mutex_lock(&wsa_lock);
	seq_printf(m, "%d\n", wsa_ant_level);
	mutex_unlock(&wsa_lock);
	return 0;
}

static int oplus_wsa_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pinctrl *pctl;
	struct pinctrl_state *high, *low;
	struct regulator *reg = NULL;

	if (!dev->of_node)
		return -ENODEV;

	pctl = devm_pinctrl_get(dev);
	if (IS_ERR_OR_NULL(pctl))
		return PTR_ERR_OR_ZERO(pctl) ?: -ENOENT;
	high = pinctrl_lookup_state(pctl, "cnss_wlan_wsa_high");
	if (IS_ERR_OR_NULL(high))
		return PTR_ERR_OR_ZERO(high) ?: -ENOENT;
	low = pinctrl_lookup_state(pctl, "cnss_wlan_wsa_low");
	if (IS_ERR_OR_NULL(low))
		return PTR_ERR_OR_ZERO(low) ?: -ENOENT;

	if (of_find_property(dev->of_node, "vdd-supply", NULL)) {
		reg = devm_regulator_get_optional(dev, "vdd");
		if (IS_ERR(reg))
			reg = NULL;
		else if (regulator_enable(reg))
			reg = NULL;
	}

	mutex_lock(&wsa_lock);
	wsa_pinctl = pctl;
	wsa_state_high = high;
	wsa_state_low = low;
	wsa_vdd = reg;
	pinctrl_select_state(wsa_pinctl, wsa_state_low);
	wsa_ant_level = 0;
	mutex_unlock(&wsa_lock);
	return 0;
}

static int oplus_wsa_remove(struct platform_device *pdev)
{
	struct regulator *reg;

	mutex_lock(&wsa_lock);
	reg = wsa_vdd;
	wsa_vdd = NULL;
	wsa_pinctl = NULL;
	wsa_state_high = NULL;
	wsa_state_low = NULL;
	mutex_unlock(&wsa_lock);

	if (reg)
		regulator_disable(reg);
	return 0;
}

static const struct of_device_id oplus_wsa_dt_ids[] = {
	{ .compatible = "oplus,wlan-wsa" },
	{}
};
MODULE_DEVICE_TABLE(of, oplus_wsa_dt_ids);

static struct platform_driver oplus_wsa_driver = {
	.probe = oplus_wsa_probe,
	.remove = oplus_wsa_remove,
	.driver = {
		.name = "oplus_wsa",
		.of_match_table = oplus_wsa_dt_ids,
	},
};

static int __init oplus_wsa_init(void)
{
	int ret;

	wsa_proc_dir = proc_mkdir("oplus_wsa", NULL);
	if (wsa_proc_dir) {
		proc_create_single("status", 0444, wsa_proc_dir,
				   wsa_status_show);
		proc_create_single("ant_idx", 0444, wsa_proc_dir,
				   wsa_ant_show);
	}

	ret = platform_driver_register(&oplus_wsa_driver);
	if (ret) {
		remove_proc_subtree("oplus_wsa", NULL);
		wsa_proc_dir = NULL;
		return ret;
	}

	ret = genl_register_family(&wsa_family);
	if (ret) {
		platform_driver_unregister(&oplus_wsa_driver);
		remove_proc_subtree("oplus_wsa", NULL);
		wsa_proc_dir = NULL;
		return ret;
	}
	return 0;
}

static void __exit oplus_wsa_exit(void)
{
	remove_proc_subtree("oplus_wsa", NULL);
	wsa_proc_dir = NULL;
	genl_unregister_family(&wsa_family);
	platform_driver_unregister(&oplus_wsa_driver);
}

module_init(oplus_wsa_init);
module_exit(oplus_wsa_exit);
MODULE_DESCRIPTION("OPlus Wi-Fi Smart Antenna (WSA) driver");
MODULE_LICENSE("GPL v2");
