#!/usr/bin/env python3
"""Check the exact I/O policy C bodies with ordinary host C fixtures, no devices."""
from pathlib import Path
import subprocess
import sys
import tempfile

staged, original = (Path(p).resolve() for p in sys.argv[1:])
s = staged.joinpath("blk-ioprio.c").read_text()
o = original.joinpath("blk-ioprio.c").read_text()

def slice_(src, start, stop):
    at = src.index(start)
    return src[at:src.index(stop, at)]

def stable(left, right):
    assert slice_(s,left,right) == slice_(o,left,right), left

stable("enum prio_policy {", "static struct blkcg_policy ioprio_policy;")
stable("static struct ioprio_blkcg *\nioprio_blkcg_from_css", "\n}\n")
stable("static int ioprio_show_prio_policy", "static ssize_t ioprio_set_prio_policy")
stable("static ssize_t ioprio_set_prio_policy", "\n\treturn nbytes;\n}")
stable("static struct blkcg_policy_data *ioprio_alloc_cpd", "static struct blkcg_policy ioprio_policy =")
for fn in ("blk-core.c",):
    assert staged.joinpath(fn).read_bytes() == original.joinpath(fn).read_bytes()
gd=original.joinpath("blk-cgroup.c").read_text()
cd=staged.joinpath("blk-cgroup.c").read_text()
assert slice_(gd,"int blkcg_init_disk(struct gendisk *disk)", "\tret = blk_ioprio_init(disk);") == slice_(cd,"int blkcg_init_disk(struct gendisk *disk)", "\tret = blk_throtl_init(disk);")
assert slice_(gd,"err_destroy_all:", "static void blkcg_exit(struct task_struct *tsk)") == slice_(cd,"err_destroy_all:", "static void blkcg_exit(struct task_struct *tsk)")
assert """	ret = blk_throtl_init(disk);
	if (ret)
		goto err_destroy_all;""" in cd
assert "ioprio_exit" not in cd and "ioprio_init" not in cd

new_eval=slice_(s,"void blkcg_set_ioprio(struct bio *bio)","static int __init ioprio_init")
old_eval=slice_(o,"void blkcg_set_ioprio(struct bio *bio)","void blk_ioprio_exit")
assert new_eval[new_eval.index("\tif (!blkcg"):]==old_eval[old_eval.index("\tif (!blkcg"):]
body = "".join((
    slice_(s,"enum prio_policy {","static const char *policy_name"),
    slice_(s,"static struct blkcg_policy ioprio_policy;","static struct ioprio_blkcg *\nioprio_blkcg_from_css"),
    new_eval,
    slice_(s,"static int __init ioprio_init","module_init(ioprio_init);"),
))
preamble = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef uint16_t u16;
struct blkcg_policy { int marker; };
struct blkcg_policy_data { int marker; };
struct blkcg { struct blkcg_policy_data *cpd; };
struct blkcg_gq { struct blkcg *blkcg; };
struct bio { struct blkcg_gq *bi_blkg; u16 bi_ioprio; };
#define __init
#define __ro_after_init
#define unlikely(x) (x)
#define smp_store_release(p,v) __atomic_store_n(p,v,__ATOMIC_RELEASE)
#define smp_load_acquire(p) __atomic_load_n(p,__ATOMIC_ACQUIRE)
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define max_t(t,a,b) ((t)(a)>(t)(b)?(t)(a):(t)(b))
#define IOPRIO_CLASS_RT 1
#define IOPRIO_PRIO_CLASS(p) ((p)>>13)
#define IOPRIO_PRIO_VALUE(c,l) (((c)<<13)|(l))
static int registration_result, lookups;
static int blkcg_policy_register(struct blkcg_policy *p) { assert(p); return registration_result; }
static struct blkcg_policy_data *blkcg_to_cpd(struct blkcg *c,struct blkcg_policy *p) {
    assert(p); lookups++; return c ? c->cpd : NULL;
}
"""
test = r"""
static unsigned expected(unsigned val,unsigned choice) {
    if (choice==POLICY_NO_CHANGE) return val;
    if (choice==POLICY_PROMOTE_TO_RT||choice==POLICY_NONE_TO_RT)
        return val>=8192&&val<16384 ? val : 8196;
    unsigned boundary=choice==POLICY_RESTRICT_TO_BE?16384:24576;
    return val>boundary ? val : boundary;
}
int main(void) {
    unsigned legal=0, unchanged=0, grouped=0, assoc=0, no_data=0;
    struct ioprio_blkcg pa={.prio_policy=POLICY_PROMOTE_TO_RT},
                       pb={.prio_policy=POLICY_ALL_TO_IDLE};
    struct blkcg ca={.cpd=&pa.cpd}, cb={.cpd=&pb.cpd}, missing={.cpd=NULL};
    struct blkcg_gq d1={.blkcg=&ca}, d2={.blkcg=&ca}, other={.blkcg=&cb},
                    empty={.blkcg=&missing};
    struct bio probe={.bi_blkg=&d1, .bi_ioprio=0};
    blkcg_set_ioprio(&probe);
    assert(!lookups && probe.bi_ioprio==0);
    for(int err=1;err<=2;err++){
        registration_result=err==1?-ENOSPC:-ENOMEM;
        assert(ioprio_init()==registration_result);
        assert(!smp_load_acquire(&ioprio_policy_ready));
        blkcg_set_ioprio(&probe);
        assert(!lookups && probe.bi_ioprio==0);
    }
    registration_result=0;
    assert(!ioprio_init() && smp_load_acquire(&ioprio_policy_ready));
    for(unsigned pc=0;pc<5;pc++){
      pa.prio_policy=pc;
      for(unsigned c=0;c<=3;c++){
        for(unsigned level=0;level<=7;level++){
          for(unsigned pair=0;pair<2;pair++){
            unsigned v=c*8192+level;
            struct bio a={.bi_blkg=pair?&d2:&d1, .bi_ioprio=v};
            int saved=lookups;
            blkcg_set_ioprio(&a);
            assert(a.bi_ioprio==expected(v,pc) && lookups==saved+1);
            legal++;
            grouped++;
            unchanged+=(a.bi_ioprio==v);
            // Cloned/reassociated BIOs use the BIO's associated group, not a local default.
            struct bio cloned=a;
            cloned.bi_ioprio=v;
            cloned.bi_blkg=&other;
            blkcg_set_ioprio(&cloned);
            assert(cloned.bi_ioprio==expected(v,POLICY_ALL_TO_IDLE));
            assoc++;
            struct bio missing_bio={.bi_blkg=pair?NULL:&empty, .bi_ioprio=v};
            saved=lookups;
            blkcg_set_ioprio(&missing_bio);
            assert(missing_bio.bi_ioprio==v && lookups==saved+(!pair));
            no_data++;
          }
        }
      }
    }
    assert(legal==320 && grouped==320 && no_data==320 && assoc==320);
    printf("320 policy/disk cases (%u unchanged), 320 association cases, 320 absent cases, two registration failures + successful publication\n",unchanged);
}
"""
with tempfile.TemporaryDirectory(prefix="ioprio-ordinary-") as p:
    exe=Path(p)/"ioprio_test"
    subprocess.run(["gcc","-x","c","-std=gnu11","-O1","-g","-Wall","-Wextra","-Werror",
                   "-fno-sanitize-recover=all","-fsanitize=undefined","-o",str(exe),"-"],
                   input=preamble+body+test,text=True,check=True)
    subprocess.run([str(exe)],check=True)
