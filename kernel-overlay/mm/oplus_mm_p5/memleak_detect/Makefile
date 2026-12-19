# SPDX-License-Identifier: GPL-2.0-only
KASAN_SANITIZE_slub_track.o := n
KCSAN_SANITIZE_slub_track.o := n
KCOV_INSTRUMENT_slub_track.o := n
KASAN_SANITIZE_memleak_debug_stackdepot.o := n
KCOV_INSTRUMENT_memleak_debug_stackdepot.o := n

obj-$(CONFIG_OPLUS_FEATURE_MEMLEAK_DETECT) += oplus_bsp_memleak_detect.o
oplus_bsp_memleak_detect-y := slub_track.o vmalloc_track.o memleak_debug_stackdepot.o
