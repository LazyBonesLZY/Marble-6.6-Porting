# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -I$(src) -I$(srctree)/drivers/android

obj-$(CONFIG_OPLUS_BSP_POWER_MONITOR) += oplus_bsp_power_monitor.o
oplus_bsp_power_monitor-y := \
	power_monitor_main.o \
	power_hook_alarmtimer.o \
	power_hook_irq_wakeup.o \
	power_hook_netlink.o \
	subsys_sleep_monitor.o \
	power_diag.o \
	procs_load.o \
	standby_netlink.o

obj-$(CONFIG_OPLUS_BSP_THEIA) += oplus_bsp_theia.o
oplus_bsp_theia-y := \
	theia_kevent.o \
	theia_main.o

obj-$(CONFIG_OPLUS_BSP_DFR_STABILITY) += oplus_bsp_dfr_stability.o
oplus_bsp_dfr_stability-y := \
	dfr_stability_main.o \
	hung_task_enhance.o \
	oplus_fdleak.o \
	oplus_stability_helper.o \
	oplus_phoenix.o \
	shutdown_detect.o \
	keventupload.o

obj-$(CONFIG_OPLUS_BSP_FMONITOR) += oplus_bsp_fmonitor.o
oplus_bsp_fmonitor-y := \
	oplus_file_monitor.o
