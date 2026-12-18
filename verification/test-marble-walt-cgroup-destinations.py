#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
'''Run the edited and original native WALT callbacks against identical models.

Usage: python3 verification/test-marble-walt-cgroup-destinations.py PATH_TO_PATCHED_NATIVE_SRC
This uses local source only and does not access a running kernel or phone.
'''
import pathlib
import subprocess
import sys
import tempfile

path = pathlib.Path("kernel/sched/walt/walt.c")
header = pathlib.Path("include/linux/cgroup.h")
root = pathlib.Path(sys.argv[1]).resolve()
patch = (pathlib.Path(__file__).resolve().parents[1] /
         "patches/kernel/oplus-marble-walt-cgroup-per-destination.patch")


def extract(path, name):
    src = path.read_text()
    fn = "static void android_rvh_cpu_cgroup_attach("
    begin = src.index(fn)
    end = src.index("\nstatic bool is_cluster_hosting_top_app(", begin)
    return src[begin:end].replace(fn, "static void " + name + "(")

MOCK = r'''
// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
enum { DEFAULT_CGROUP_COLOC_ID=1, MAX_TASKS=6, CAP=4 };
static bool walt_disabled;
struct cgroup_subsys_state { unsigned ordinal; };
struct walt_task_group { bool colocate; };
struct task_group {
    struct cgroup_subsys_state css;
    struct walt_task_group android_vendor_data1[1];
};
struct task_struct {
    unsigned initial, group, trace_group, calls, traces, tag;
    bool initialized;
    int trace_result;
};
struct cgroup_taskset {
    size_t count, next;
    struct task_struct task[MAX_TASKS];
    struct cgroup_subsys_state *dest[MAX_TASKS];
};
#define unlikely(x) (x)
#define READ_ONCE(x) (*(volatile __typeof__(x) *)&(x))
#define container_of(p, type, member) ((type *)((char *)(p)-offsetof(type, member)))
static struct task_group *css_tg(struct cgroup_subsys_state *css)
{
    return container_of(css, struct task_group, css);
}
static struct task_struct *cgroup_taskset_next(struct cgroup_taskset *tset,
                                               struct cgroup_subsys_state **css)
{
    *css=NULL;
    if (tset->next==tset->count)
        return NULL;
    *css=tset->dest[tset->next];
    return &tset->task[tset->next++];
}
static struct task_struct *cgroup_taskset_first(struct cgroup_taskset *tset,
                                                struct cgroup_subsys_state **css)
{
    tset->next=0;
    return cgroup_taskset_next(tset,css);
}
static int __sched_set_group_id(struct task_struct *p, unsigned group)
{
    assert(group<=DEFAULT_CGROUP_COLOC_ID);
    p->calls++;
    if (!p->initialized)
        return -22;
    if (!p->group || !group)
        p->group=group;
    return 0;
}
static void trace_sched_cgroup_attach(struct task_struct *p, unsigned group, int result)
{
    p->traces++;
    p->trace_group=group;
    p->trace_result=result;
}
'''

RUNNER = r'''
int main(void)
{
    bool colocate[CAP]={false,true,true,false}; /* three real CSSes and one absent */
    struct task_group pool[CAP-1]={0};
    unsigned batch_checks=0, real_checks=0, unchanged_checks=0;
    unsigned old_false_admits=0, old_false_excludes=0;
    unsigned all_len=1;
    for (unsigned k=0; k<CAP-1; k++)
        pool[k].android_vendor_data1[0].colocate=colocate[k];

    for (unsigned len=0; len<=MAX_TASKS; len++,all_len*=CAP) {
        for (unsigned states=0; states<all_len; states++) {
            for (unsigned phase=0; phase<16; phase++) {
                struct cgroup_taskset initial={.count=len};
                unsigned d[MAX_TASKS], choices=states, first=choices%CAP;
                bool homogeneous=true, no_null=true;
                walt_disabled=(phase&8)!=0;
                for (unsigned n=0; n<len; n++,choices/=CAP) {
                    d[n]=choices%CAP;
                    no_null=no_null && d[n]!=CAP-1;
                    homogeneous=homogeneous && d[n]!=CAP-1 && colocate[d[n]]==colocate[first];
                    initial.dest[n]=d[n]==CAP-1 ? NULL : &pool[d[n]].css;
                    initial.task[n].initialized=((phase+n)&3)!=3;
                    initial.task[n].tag=0x5a00+n;
                    initial.task[n].group=initial.task[n].initial=(phase+n)%2;
                }
                struct cgroup_taskset cur=initial, prior=initial;
                current_attach(NULL,&cur);
                old_attach(NULL,&prior);
                for (unsigned n=0; n<len; n++) {
                    struct task_struct *c=&cur.task[n], *p=&prior.task[n];
                    bool run=!walt_disabled && d[n]!=CAP-1;
                    unsigned expected=colocate[d[n]] ? DEFAULT_CGROUP_COLOC_ID : 0;
                    assert(c->tag==initial.task[n].tag);
                    assert(c->calls==(unsigned)run && c->traces==(unsigned)run);
                    assert(c->group==(run&&c->initialized ? expected : c->initial));
                    if (run) {
                        real_checks++;
                        assert(c->trace_group==expected);
                        assert(c->trace_result==(c->initialized?0:-22));
                        if (no_null && p->trace_group!=expected) {
                            if (expected) old_false_excludes++;
                            else old_false_admits++;
                        }
                    }
                    if (walt_disabled || homogeneous) {
                        assert(c->group==p->group && c->calls==p->calls &&
                               c->traces==p->traces && c->tag==p->tag &&
                               c->trace_group==p->trace_group &&
                               c->trace_result==p->trace_result);
                        unchanged_checks++;
                    }
                }
                batch_checks++;
            }
        }
    }
    assert(old_false_admits && old_false_excludes);
    printf("batch_checks=%u active_destination_checks=%u unchanged_checks=%u "
           "old_wrong_top_app_admits=%u old_wrong_top_app_excludes=%u\n",
           batch_checks,real_checks,unchanged_checks,old_false_admits,old_false_excludes);
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="marble-cgroup-model-") as tmp:
    tmp = pathlib.Path(tmp)
    (tmp / path).parent.mkdir(parents=True)
    (tmp / path).write_bytes((root / path).read_bytes())
    subprocess.run(["git", "apply", "--reverse", str(patch)], cwd=tmp, check=True)
    h = (root / header).read_text()
    first = h.index("#define cgroup_taskset_for_each(")
    last = h.index("\n\n/**", first)
    source = tmp / "test.c"
    source.write_text(MOCK + h[first:last] + "\n" +
                      extract(tmp / path, "old_attach") +
                      extract(root / path, "current_attach") + RUNNER)
    binary = tmp / "test"
    subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-fsanitize=undefined",
                    "-fno-sanitize-recover=all", str(source), "-o", str(binary)],
                   check=True)
    subprocess.run([binary], check=True)
