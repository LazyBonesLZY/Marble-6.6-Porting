# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_OPLUS_FEATURE_DATA_MODULE) += oplus_network_data_module.o
oplus_network_data_module-y := oplus_data_main.o oplus_comm_netlink.o \
	oplus_dpi_core.o oplus_dpi_apps.o oplus_cls_dpi.o

obj-$(CONFIG_OPLUS_FEATURE_WIFI_SLA) += oplus_connectivity_sla.o

obj-$(CONFIG_OPLUS_FEATURE_NETWORK_TUNING) += oplus_network_tuning.o
oplus_network_tuning-y := oplus_tuning_main.o oplus_tcp_tuning.o \
	oplus_dns_hook.o oplus_apps_monitor.o oplus_stats_calc.o

obj-$(CONFIG_OPLUS_FEATURE_LINKPOWER) += oplus_linkpower.o
oplus_linkpower-y := oplus_linkpower_main.o oplus_linkpower_netlink.o \
	oplus_sk_pid_hook.o oplus_data_wakeup_hook.o oplus_qrtr_hba_qcom.o
