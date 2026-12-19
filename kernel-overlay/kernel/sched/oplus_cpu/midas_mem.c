// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble Midas v2 memory telemetry helpers (real si_meminfo()).
 */
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/sysinfo.h>
#include "midas_internal.h"

static unsigned long midas_pages_to_kb(unsigned long pages, unsigned int unit)
{
	return (unsigned long)div_u64((u64)pages * unit, 1024ULL);
}

int midas_ioctl_get_meminfo(void *kdata, struct midas_priv_info *info)
{
	struct sysinfo si;
	struct midas_mem_mmap_data *buf;

	if (!info)
		return -EINVAL;
	si_meminfo(&si);

	mutex_lock(&info->lock);
	if (info->type != MMAP_MEM || !info->mmap_addr ||
	    info->mmap_size < sizeof(*buf)) {
		mutex_unlock(&info->lock);
		return -EINVAL;
	}
	buf = info->mmap_addr;
	buf->totalram_kb = midas_pages_to_kb(si.totalram, si.mem_unit);
	buf->freeram_kb = midas_pages_to_kb(si.freeram, si.mem_unit);
	buf->bufferram_kb = midas_pages_to_kb(si.bufferram, si.mem_unit);
	buf->sharedram_kb = midas_pages_to_kb(si.sharedram, si.mem_unit);
	buf->totalswap_kb = midas_pages_to_kb(si.totalswap, si.mem_unit);
	buf->freeswap_kb = midas_pages_to_kb(si.freeswap, si.mem_unit);
	buf->mem_unit = si.mem_unit;
	*(int *)kdata = 0;
	mutex_unlock(&info->lock);
	return 0;
}

int midas_ioctl_get_totalmem(void *kdata, struct midas_priv_info *info)
{
	struct sysinfo si;

	si_meminfo(&si);
	*(unsigned long *)kdata = (unsigned long)div_u64((u64)si.totalram * si.mem_unit, 1024ULL);
	return 0;
}
