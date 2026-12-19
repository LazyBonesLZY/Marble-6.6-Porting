# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -I$(src)

obj-$(CONFIG_OPLUS_BSP_DFR_DUMP_REASON) += oplus_bsp_dfr_dump_reason.o
oplus_bsp_dfr_dump_reason-y := \
	oplus_dump_reason.o \
	oplus_dump_device_info.o \
	oplus_ordump.o

obj-$(CONFIG_OPLUS_BSP_DFR_FORCE_SHUTDOWN) += oplus_bsp_dfr_force_shutdown.o

obj-$(CONFIG_OPLUS_BSP_DFR_QCOM_WDOG) += oplus_bsp_dfr_qcom_wdog.o
oplus_bsp_dfr_qcom_wdog-y := \
	oplus_qcom_wdog_main.o \
	oplus_enhance_watchdog.o \
	oplus_pmicwd.o \
	oplus_pmic_monitor.o \
	oplus_pmic_nvmem.o

obj-$(CONFIG_OPLUS_BSP_FAULT_INJECT) += oplus_bsp_fault_inject.o
oplus_bsp_fault_inject-y := oplus_fault_inject.o
