# SPDX-License-Identifier: GPL-2.0-only
#
# OPlus P5 boot modules for Marble (Linux 6.6)
#

ccflags-y += -I$(src)

obj-$(CONFIG_OPLUS_BSP_BOOT_PROJECTINFO) += oplus_bsp_boot_projectinfo.o
oplus_bsp_boot_projectinfo-y := \
	cmdline_parser.o \
	boot_mode.o \
	oplus_project.o

obj-$(CONFIG_OPLUS_BSP_BOOTLOADER_LOG) += oplus_bsp_bootloader_log.o
oplus_bsp_bootloader_log-y := bootloader_log.o

obj-$(CONFIG_OPLUS_BSP_OPLUS_CUSTOM) += oplus_bsp_oplus_custom.o
oplus_bsp_oplus_custom-y := oplus_custom.o

obj-$(CONFIG_OPLUS_BSP_BOOT_HTB) += oplus_bsp_boot_htb.o
oplus_bsp_boot_htb-y := tango32.o
