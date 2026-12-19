# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_OPLUS_WIFI_WONDER) += oplus_wifi_wonder.o
oplus_wifi_wonder-y := main.o mac80211.o wondertap.o nl80211_ven_cmd.o \
		       mac80211_txs.o ssr.o band_config.o

ifneq ($(CONFIG_DEBUG_FS),)
oplus_wifi_wonder-y += debugfs.o
endif

ccflags-y += -I$(src)/include
