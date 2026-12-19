#!/usr/bin/env python3
"""Test Marble UFS devinfo's actual C with ordinary mocked SCSI and procfs."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile

PATCH = (Path(__file__).resolve().parent.parent / "patches" / "kernel" /
         "marble-ufs-coloros-devinfo.patch")
patch = (Path(sys.argv[1]) if len(sys.argv) == 2 else PATCH).read_text()
marker = "\n+#ifdef CONFIG_MARBLE_OPLUS_UFS_DEVINFO\n+/*\n"
start = patch.index(marker) + 1
end = patch.index("\n+#endif", start) + len("\n+#endif")
region = patch[start:end]
assert all(line.startswith("+") for line in region.splitlines())
body = "\n".join(line[1:] for line in region.splitlines())
assert "\n \tufshcd_crypto_register(hba, q);\n+\toplus_ufs_devinfo_note(sdev);\n" in patch
assert "\n+\toplus_ufs_devinfo_forget(sdev);\n \thba = shost_priv(sdev->host);" in patch

MOCK = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONFIG_MARBLE_OPLUS_UFS_DEVINFO 1
enum { GFP_KERNEL = 1, __GFP_NOWARN = 2 };

struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD(name) struct list_head name = { &name, &name }
#define list_for_each_entry(pos, head, member) \
	for (struct list_head *node_pos = (head)->next; \
	     node_pos != (head) && ((pos) = (typeof(pos))((char *)node_pos - \
				offsetof(typeof(*(pos)), member)), true); \
	     node_pos = node_pos->next)
static void list_del(struct list_head *node)
{
	node->prev->next = node->next; node->next->prev = node->prev;
}
static void list_replace(struct list_head *old, struct list_head *replacement)
{
	replacement->prev = old->prev; replacement->next = old->next;
	old->prev->next = replacement; old->next->prev = replacement;
}
static void list_add_tail(struct list_head *node, struct list_head *head)
{
	node->prev = head->prev; node->next = head;
	head->prev->next = node; head->prev = node;
}

#define DEFINE_MUTEX(name) bool name
static void mutex_lock(bool *lock) { assert(!*lock); *lock = true; }
static void mutex_unlock(bool *lock) { assert(*lock); *lock = false; }

static unsigned int allocations;
static bool fail_alloc;
static void *kzalloc(size_t size, unsigned int flags)
{
	assert(flags == (GFP_KERNEL | __GFP_NOWARN));
	if (fail_alloc)
		return NULL;
	void *p = calloc(1, size);
	assert(p); allocations++;
	return p;
}
static void kfree(void *p) { assert(p && allocations); allocations--; free(p); }

struct Scsi_Host { unsigned int number; };
struct scsi_device {
	const struct Scsi_Host *host;
	const char *inquiry, *vendor, *model, *rev;
	unsigned int inquiry_len;
};
static const void *memchr_inv(const void *p, unsigned char ch, size_t n)
{
	const unsigned char *v = p;
	for (size_t i = 0; i < n; i++)
		if (v[i] != ch)
			return v + i;
	return NULL;
}

struct seq_file { char buf[128]; size_t used; };
static void seq_printf(struct seq_file *seq, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int printed = vsnprintf(seq->buf + seq->used, sizeof(seq->buf) - seq->used, fmt, ap);
	va_end(ap);
	assert(printed >= 0 && (size_t)printed < sizeof(seq->buf) - seq->used);
	seq->used += printed;
}

struct proc_dir_entry {
	const char *name;
	unsigned int mode;
	int (*show)(struct seq_file *, void *);
};
static struct proc_dir_entry root, leaves[2];
static unsigned int proc_stage, fail_at, removes;
static bool foreign_root;
static struct proc_dir_entry *proc_mkdir(const char *name, struct proc_dir_entry *parent)
{
	assert(!strcmp(name, "devinfo") && !parent && !root.name);
	if (++proc_stage == fail_at || foreign_root)
		return NULL;
	root.name = name;
	return &root;
}
static struct proc_dir_entry *proc_create_single(const char *name, unsigned int mode,
		struct proc_dir_entry *parent, int (*show)(struct seq_file *, void *))
{
	assert(parent == &root && root.name && mode == 0444 && show);
	if (++proc_stage == fail_at)
		return NULL;
	unsigned int k = !strcmp(name, "ufs_version");
	assert(k || !strcmp(name, "ufs"));
	assert(!leaves[k].name);
	leaves[k] = (struct proc_dir_entry){ name, mode, show };
	return &leaves[k];
}
static void proc_remove(struct proc_dir_entry *parent)
{
	assert(parent == &root && root.name && !foreign_root);
	removes++;
	root = (struct proc_dir_entry){ 0 };
	memset(leaves, 0, sizeof(leaves));
}
'''

TEST = r'''
static unsigned int checks;
#define CHECK(expr) do { assert(expr); checks++; } while (0)

static void eq_read(bool firmware, int expected_ret, const char *expected_text)
{
	struct seq_file seq = { 0 };
	CHECK(leaves[firmware].mode == 0444);
	CHECK(leaves[firmware].show(&seq, NULL) == expected_ret);
	CHECK(!strcmp(seq.buf, expected_text));
}

int main(void)
{
	struct Scsi_Host first_host = { 1 }, second_host = { 2 };
	char inquiry[36] = { 0 };
	char vendor[8] = "SAMSUNG ";
	char model[16] = "KLUFG4RHFA-B0HH ";
	char revision[4] = "0007";
	const char model_line[] = "Device version:\t\tKLUFG4RHFA-B0HH \nDevice manufacture:\t\tSAMSUNG \n";
	const char revision_line[] = "Device version:\t\t0007\nDevice manufacture:\t\tSAMSUNG \n";
	const char new_rev_line[] = "Device version:\t\tB19B\nDevice manufacture:\t\tSAMSUNG \n";
	struct scsi_device first = {
		.host = &first_host, .inquiry = inquiry, .inquiry_len = sizeof(inquiry),
		.vendor = vendor, .model = model, .rev = revision,
	};
	struct scsi_device secondary = first, other = first, invalid;
	const char blank[16] = "                ";

	for (unsigned int step = 1; step <= 3; step++) {
		fail_at = step; proc_stage = 0;
		oplus_ufs_devinfo_note(&first);
		CHECK(proc_stage == step);
		CHECK(!root.name && !leaves[0].name && !leaves[1].name);
		CHECK(!allocations);
		CHECK(removes == step - 1);
	}
	fail_at = 0; proc_stage = 0;
	foreign_root = true;
	oplus_ufs_devinfo_note(&first);
	CHECK(!root.name && !allocations && removes == 2);
	foreign_root = false; proc_stage = 0;
	fail_alloc = true;
	oplus_ufs_devinfo_note(&first);
	CHECK(!root.name && !allocations && proc_stage == 0);
	fail_alloc = false;

	for (unsigned int shape = 0; shape < 8; shape++) {
		invalid = first;
		switch (shape) {
		case 0: invalid.inquiry = NULL; break;
		case 1: invalid.inquiry_len = 35; break;
		case 2: invalid.vendor = NULL; break;
		case 3: invalid.model = NULL; break;
		case 4: invalid.rev = NULL; break;
		case 5: invalid.model = "nullnullnullnull"; break;
		case 6: invalid.model = blank; break;
		case 7: invalid.model = ""; break;
		}
		oplus_ufs_devinfo_note(&invalid);
		CHECK(!root.name && !allocations && proc_stage == 0);
	}

	oplus_ufs_devinfo_note(&first);
	CHECK(allocations == 1 && proc_stage == 3);
	CHECK(!strcmp(leaves[0].name, "ufs"));
	CHECK(!strcmp(leaves[1].name, "ufs_version"));
	eq_read(false, 0, model_line);
	eq_read(true, 0, revision_line);

	memcpy(revision, "B19B", sizeof(revision));
	eq_read(true, 0, revision_line);
	oplus_ufs_devinfo_note(&first);
	CHECK(allocations == 1 && proc_stage == 3);
	eq_read(true, 0, new_rev_line);

	secondary.rev = "0007";
	oplus_ufs_devinfo_note(&secondary);
	CHECK(allocations == 2);
	eq_read(true, 0, new_rev_line);
	other.host = &second_host;
	oplus_ufs_devinfo_note(&other);
	CHECK(allocations == 3);
	eq_read(false, -ENODEV, "");
	eq_read(true, -ENODEV, "");
	oplus_ufs_devinfo_forget(&other);
	oplus_ufs_devinfo_forget(&other);
	CHECK(allocations == 2);
	eq_read(true, 0, new_rev_line);

	oplus_ufs_devinfo_forget(&first);
	eq_read(true, 0, revision_line);
	oplus_ufs_devinfo_forget(&secondary);
	eq_read(false, -ENODEV, "");
	eq_read(true, -ENODEV, "");
	CHECK(!allocations && removes == 2);
	CHECK(!oplus_ufs_proc_lock && !oplus_ufs_identity_lock);

	for (unsigned int i = 0; i < 128; i++) {
		oplus_ufs_devinfo_note(&first);
		eq_read(false, 0, model_line);
		eq_read(true, 0, new_rev_line);
		oplus_ufs_devinfo_forget(&first);
		eq_read(false, -ENODEV, "");
	}
	CHECK(!allocations && proc_stage == 3 && removes == 2);
	printf("%u UFS devinfo criteria passed\n", checks);
}
'''

with tempfile.TemporaryDirectory(prefix="marble-ufs-devinfo-") as tmp:
    source, binary = Path(tmp) / "fixture.c", Path(tmp) / "fixture"
    source.write_text(MOCK + "\n" + body + "\n" + TEST)
    subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-O1", "-Wall",
                    "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-fsanitize=undefined", "-fno-sanitize-recover=all",
                    str(source), "-o", str(binary)], check=True)
    subprocess.run([binary], check=True)
