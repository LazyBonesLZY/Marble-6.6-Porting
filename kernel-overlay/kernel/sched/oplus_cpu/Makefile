# SPDX-License-Identifier: GPL-2.0-only

KCOV_INSTRUMENT := n
KCSAN_SANITIZE := n

obj-$(CONFIG_OPLUS_FEATURE_UAD) += oplus_bsp_uad.o

oplus_bsp_freqqos-y := oplus_bsp_freqqos_main.o freqqos_arbiter.o freqqos_omrg.o
obj-$(CONFIG_OPLUS_FEATURE_FREQQOS) += oplus_bsp_freqqos.o

oplus_bsp_schedinfo-y := oplus_bsp_schedinfo_main.o si_task_cpustats.o si_task_load.o si_waker_identify.o si_close_loop.o
obj-$(CONFIG_OPLUS_FEATURE_SCHEDINFO) += oplus_bsp_schedinfo.o

obj-$(CONFIG_OPLUS_FEATURE_GEAS) += oplus_bsp_geas.o

oplus_bsp_midas-y := oplus_bsp_midas_main.o midas_cpu.o midas_mem.o midas_binder_stats.o
obj-$(CONFIG_OPLUS_FEATURE_MIDAS) += oplus_bsp_midas.o
