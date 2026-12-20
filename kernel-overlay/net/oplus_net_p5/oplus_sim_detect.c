// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus SIM tray detect (/proc/sim_detect) with graceful DT/GPIO and
 * optional OEM QMI fallback on Marble.
 */

#include <linux/gpio.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

#define SIM_DETECT_NAME		"sim_detect"
#define MODEM_DETECT_CMD	55

extern int oem_qmi_common_req(u32 cmd_type, const char *req_data, u32 req_len,
			      char *resp_data, u32 resp_len);

static DEFINE_MUTEX(sim_lock);
static int sim_detect_gpio = -1;
static struct proc_dir_entry *sim_proc_entry;

static int sim_detect_show(struct seq_file *m, void *v)
{
	int val = -1;
	int gpio;

	mutex_lock(&sim_lock);
	gpio = sim_detect_gpio;
	mutex_unlock(&sim_lock);

	if (gpio >= 0 && gpio_is_valid(gpio)) {
		val = gpio_get_value_cansleep(gpio);
	} else {
		char resp[8] = {};

		if (!oem_qmi_common_req(MODEM_DETECT_CMD, NULL, 0,
					resp, sizeof(resp)))
			val = (unsigned char)resp[0];
	}
	seq_printf(m, "%d\n", val);
	return 0;
}

static int sim_detect_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	int gpio, ret;

	if (!np)
		return -ENODEV;
	gpio = of_get_named_gpio(np, "Hw,sim_det", 0);
	if (gpio >= 0 && gpio_is_valid(gpio)) {
		ret = devm_gpio_request_one(&pdev->dev, gpio, GPIOF_IN,
					    SIM_DETECT_NAME);
		if (ret) {
			dev_warn(&pdev->dev,
				 "sim_detect: gpio %d request failed (%d)\n",
				 gpio, ret);
			return ret;
		}
		mutex_lock(&sim_lock);
		sim_detect_gpio = gpio;
		mutex_unlock(&sim_lock);
	}
	return 0;
}

static int sim_detect_remove(struct platform_device *pdev)
{
	mutex_lock(&sim_lock);
	sim_detect_gpio = -1;
	mutex_unlock(&sim_lock);
	return 0;
}

static const struct of_device_id sim_detect_of_match[] = {
	{ .compatible = "oplus, sim_detect" },
	{ .compatible = "oplus,sim_detect" },
	{}
};
MODULE_DEVICE_TABLE(of, sim_detect_of_match);

static struct platform_driver sim_detect_driver = {
	.probe = sim_detect_probe,
	.remove = sim_detect_remove,
	.driver = {
		.name = SIM_DETECT_NAME,
		.of_match_table = sim_detect_of_match,
	},
};

static int __init oplus_sim_detect_init(void)
{
	int ret;

	sim_proc_entry = proc_create_single(SIM_DETECT_NAME, 0444, NULL,
					    sim_detect_show);
	if (!sim_proc_entry)
		return -ENOMEM;

	ret = platform_driver_register(&sim_detect_driver);
	if (ret) {
		remove_proc_entry(SIM_DETECT_NAME, NULL);
		sim_proc_entry = NULL;
		return ret;
	}
	return 0;
}

static void __exit oplus_sim_detect_exit(void)
{
	if (sim_proc_entry) {
		remove_proc_entry(SIM_DETECT_NAME, NULL);
		sim_proc_entry = NULL;
	}
	platform_driver_unregister(&sim_detect_driver);
}

module_init(oplus_sim_detect_init);
module_exit(oplus_sim_detect_exit);
MODULE_DESCRIPTION("OPlus SIM detect procfs bridge with graceful DT fallback");
MODULE_LICENSE("GPL v2");
