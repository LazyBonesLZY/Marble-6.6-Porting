/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ZRAM_KCOMPRESSD_H_
#define _ZRAM_KCOMPRESSD_H_

struct bio;

typedef void (*kcompress_cb_t)(void *mem, struct bio *bio);

#ifdef CONFIG_OPLUS_KCOMPRESSD
int kcompressd_init(void);
void kcompressd_exit(void);
int kcompressd_enabled(void);
void kcompressd_quiesce(void);
void kcompressd_resume(void);
int schedule_bio_write(void *mem, struct bio *bio, kcompress_cb_t cb);
#else
static inline int kcompressd_init(void) { return 0; }
static inline void kcompressd_exit(void) {}
static inline int kcompressd_enabled(void) { return 0; }
static inline void kcompressd_quiesce(void) {}
static inline void kcompressd_resume(void) {}
static inline int schedule_bio_write(void *mem, struct bio *bio, kcompress_cb_t cb)
{
	return -EOPNOTSUPP;
}
#endif

#endif /* _ZRAM_KCOMPRESSD_H_ */
