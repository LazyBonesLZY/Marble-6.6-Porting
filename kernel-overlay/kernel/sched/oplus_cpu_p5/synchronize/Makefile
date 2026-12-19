# SPDX-License-Identifier: GPL-2.0-only
#
# Oplus locking strategy telemetry & opt-in OSQ tuning for Marble 6.6.
#

obj-$(CONFIG_OPLUS_LOCKING_STRATEGY) += oplus_locking_strategy.o

oplus_locking_strategy-y := locking_main.o
oplus_locking_strategy-y += mutex.o
oplus_locking_strategy-y += rwsem.o
oplus_locking_strategy-y += futex.o
oplus_locking_strategy-y += sysfs.o
oplus_locking_strategy-y += kern_lock_stat.o
oplus_locking_strategy-y += oplus_locking.o
oplus_locking_strategy-y += sched_assist_locking.o
