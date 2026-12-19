/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _OPLUS_DFR_DUMP_REASON_INTERNAL_H
#define _OPLUS_DFR_DUMP_REASON_INTERNAL_H

#define SMEM_MINIDUMP_INFO	122
#define SMEM_OPLUS_RDUMP	124
#define SMEM_DUMP_INFO		129
#define DUMP_REASON_SIZE	512

struct dump_info {
	char dump_reason[DUMP_REASON_SIZE];
};

struct minidump_status {
	int minidump_mask;
};

char *parse_function_builtin_return_address(unsigned long function_address);
void save_dump_reason_to_smem(char *info, char *function_name);

int oplus_dump_device_info_init(void);
void oplus_dump_device_info_exit(void);
void save_dump_reason_to_device_info(char *reason);

int oplus_ordump_init(void);
void oplus_ordump_exit(void);

#endif /* _OPLUS_DFR_DUMP_REASON_INTERNAL_H */
