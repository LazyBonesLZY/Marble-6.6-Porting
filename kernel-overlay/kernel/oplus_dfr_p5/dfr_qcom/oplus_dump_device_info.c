// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPlus dump_device_info optional persistent-RAM device info recorder.
 * Safely no-ops if no dump_device_info DT node is present.
 */

#define pr_fmt(fmt) "oplus_dump_device_info: " fmt

#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/resource.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/utsname.h>

#include "dump_reason_internal.h"

#define DEVICE_INFO_BUFFER_SIZE		32768U

struct persistent_ram_buffer {
	u32 start;
	u8 data[];
};

struct device_info_ramzone_type {
	phys_addr_t paddr;
	size_t map_size;
	void *vaddr;
	size_t device_info_size;
	struct persistent_ram_buffer *buffer;
};

static DEFINE_RAW_SPINLOCK(device_info_lock);
static struct device_info_ramzone_type device_info_ramzone;

static void persistent_ram_clear(struct device_info_ramzone_type *drz)
{
	u8 spaces[64];
	size_t offset = 0;

	memset(spaces, ' ', sizeof(spaces));
	drz->buffer->start = 0;
	while (offset < drz->device_info_size) {
		size_t chunk = min(sizeof(spaces), drz->device_info_size - offset);

		memcpy_toio(drz->buffer->data + offset, spaces, chunk);
		offset += chunk;
	}
}

static void pstore_write_device_info_locked(const char *s, size_t c)
{
	struct persistent_ram_buffer *buffer = device_info_ramzone.buffer;
	size_t avail;

	if (!buffer || !s || !c)
		return;

	if (buffer->start >= device_info_ramzone.device_info_size)
		return;

	avail = device_info_ramzone.device_info_size - buffer->start;
	if (c > avail)
		c = avail;

	memcpy_toio(buffer->data + buffer->start, s, c);
	buffer->start += (u32)c;
}

static void write_device_info(const char *key, const char *value)
{
	unsigned long flags;

	if (!key || !value)
		return;

	raw_spin_lock_irqsave(&device_info_lock, flags);
	pstore_write_device_info_locked(key, strlen(key));
	pstore_write_device_info_locked(": ", 2);
	pstore_write_device_info_locked(value, strlen(value));
	pstore_write_device_info_locked("\r\n", 2);
	raw_spin_unlock_irqrestore(&device_info_lock, flags);
}

static const char *get_machine_name(char *buf, size_t buf_len)
{
	struct device_node *np;
	const char *str = NULL;

	np = of_find_node_by_path("/");
	if (!np)
		return "unknown";

	if (!of_property_read_string(np, "model", &str) ||
	    !of_property_read_string(np, "compatible", &str)) {
		strscpy(buf, str, buf_len);
		of_node_put(np);
		return buf;
	}

	of_node_put(np);
	return "unknown";
}

static int of_parse_device_info_region(struct device_node *node,
				       phys_addr_t *paddr, size_t *size)
{
	struct device_node *pnode;
	struct resource res;
	int ret;

	pnode = of_parse_phandle(node, "linux,contiguous-region", 0);
	if (!pnode)
		return -ENODEV;

	ret = of_address_to_resource(pnode, 0, &res);
	of_node_put(pnode);
	if (ret)
		return ret;

	if (resource_size(&res) <= sizeof(struct persistent_ram_buffer))
		return -EINVAL;

	*paddr = res.start;
	*size = min_t(size_t, resource_size(&res), DEVICE_INFO_BUFFER_SIZE);
	return 0;
}

static int dump_device_info_probe(struct platform_device *pdev)
{
	char machine_buf[96];
	char kernel_buf[128];
	phys_addr_t paddr = 0;
	size_t size = 0;
	unsigned long flags;
	void *vaddr;
	int ret;

	if (!pdev->dev.of_node)
		return -ENODEV;

	ret = of_parse_device_info_region(pdev->dev.of_node, &paddr, &size);
	if (ret) {
		dev_info(&pdev->dev, "no contiguous-region DT node (%d), skipping\n", ret);
		return ret;
	}

	vaddr = memremap(paddr, size, MEMREMAP_WC);
	if (!vaddr) {
		dev_err(&pdev->dev, "failed to memremap %pa size %zu\n", &paddr, size);
		return -ENOMEM;
	}

	raw_spin_lock_irqsave(&device_info_lock, flags);
	device_info_ramzone.paddr = paddr;
	device_info_ramzone.map_size = size;
	device_info_ramzone.vaddr = vaddr;
	device_info_ramzone.buffer = vaddr;
	device_info_ramzone.device_info_size = size - sizeof(struct persistent_ram_buffer);
	persistent_ram_clear(&device_info_ramzone);
	raw_spin_unlock_irqrestore(&device_info_lock, flags);

	scnprintf(kernel_buf, sizeof(kernel_buf), "%s %s",
		  init_uts_ns.name.release, init_uts_ns.name.version);

	write_device_info("soc version", get_machine_name(machine_buf, sizeof(machine_buf)));
	write_device_info("kernel version", kernel_buf);
	return 0;
}

static int dump_device_info_remove(struct platform_device *pdev)
{
	unsigned long flags;
	void *vaddr;

	raw_spin_lock_irqsave(&device_info_lock, flags);
	vaddr = device_info_ramzone.vaddr;
	memset(&device_info_ramzone, 0, sizeof(device_info_ramzone));
	raw_spin_unlock_irqrestore(&device_info_lock, flags);

	if (vaddr)
		memunmap(vaddr);

	return 0;
}

static const struct of_device_id dump_device_info_of_match[] = {
	{ .compatible = "dump_device_info" },
	{ }
};
MODULE_DEVICE_TABLE(of, dump_device_info_of_match);

static struct platform_driver dump_device_info_driver = {
	.probe = dump_device_info_probe,
	.remove = dump_device_info_remove,
	.driver = {
		.name = "dump_device_info",
		.of_match_table = dump_device_info_of_match,
	},
};

void save_dump_reason_to_device_info(char *reason)
{
	if (!reason)
		return;

	write_device_info("dump reason is", reason);
}
EXPORT_SYMBOL(save_dump_reason_to_device_info);

int oplus_dump_device_info_init(void)
{
	return platform_driver_register(&dump_device_info_driver);
}

void oplus_dump_device_info_exit(void)
{
	platform_driver_unregister(&dump_device_info_driver);
}
