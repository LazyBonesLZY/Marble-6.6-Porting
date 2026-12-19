/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MARBLE_SA_INTERNAL_H
#define _MARBLE_SA_INTERNAL_H

#include <linux/cred.h>
#include <linux/proc_fs.h>

#define MSA_SYSTEM KUIDT_INIT(1000)

bool msa_privileged(void);

int sa_locking_init(void);
void sa_locking_exit(void);

int sa_binder_async_init(void);
void sa_binder_async_exit(void);

int sa_ddl_init(struct proc_dir_entry *sa_dir);
void sa_ddl_exit(void);

int afs_config_init(void);
void afs_config_exit(void);

#endif /* _MARBLE_SA_INTERNAL_H */
