#!/usr/bin/env python3
"""Host-side ABI and unit verification for sched_assist IM_FLAG, binder ux_flag, frame_boost, and KGSL patch."""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[1]
SA_H = REPO / "kernel-overlay/include/linux/marble_sa.h"
SA_ABI_H = REPO / "kernel-overlay/kernel/sched/walt/marble_sa_abi.h"
SA_WALT_H = REPO / "kernel-overlay/kernel/sched/walt/marble_sa_walt.h"
P1_WALT_C = REPO / "kernel-overlay/kernel/sched/walt/marble_p1_walt.c"
BINDER_SYSFS_C = REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/ipc/binder_sysfs.c"
BINDER_SCHED_C = REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/ipc/binder_sched.c"
SA_BINDER_C = REPO / "kernel-overlay/kernel/sched/walt/sa_binder_async.c"
FBG_INTERNAL_H = REPO / "kernel-overlay/kernel/sched/walt/fbg_internal.h"
FBG_MAIN_C = REPO / "kernel-overlay/kernel/sched/walt/oplus_bsp_frame_boost_main.c"
FBG_FREQ_C = REPO / "kernel-overlay/kernel/sched/walt/fbg_freq.c"
KGSL_PATCH = REPO / "patches/drivers/marble-kgsl-a725-ahb-nowarn.patch"
SOURCES_SH = REPO / "ci/marble-sources.sh"


def extract_func(text: str, signature_prefix: str) -> str:
    idx = text.index(signature_prefix)
    brace = text.index("{", idx)
    depth = 0
    for pos in range(brace, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[idx : pos + 1]
    raise AssertionError(f"Unclosed function: {signature_prefix}")


def check_static_invariants() -> None:
    sa_h = SA_H.read_text()
    for sym in (
        "MSA_IM_SS_LOCK_OWNER\t\tBIT(10)",
        "MSA_IM_FORBID_SET_CPU_AFFINITY\tBIT(11)",
        "MSA_IM_TPD_SET_CPU_AFFINITY\tBIT(16)",
        "MSA_IM_COMPRESS_THREAD\t\tBIT(17)",
        "MSA_BINDER_UX_SHIFT\t56U",
        "MSA_BINDER_UX_MASK\tGENMASK_ULL(57, 56)",
    ):
        assert sym in sa_h, f"Missing {sym!r} in marble_sa.h"
    assert "if (READ_ONCE(wts->sa_im) & MSA_IM_SS_LOCK_OWNER)" in sa_h
    assert "marble_sa_binder_ux_flag" in sa_h
    assert "void marble_sa_set_binder_ux_flag(struct task_struct *p, u8 flag);" in sa_h
    assert "void marble_sa_clear_all_binder_ux_flag(void);" in sa_h

    sa_walt = SA_WALT_H.read_text()
    assert "if (im & MSA_IM_SS_LOCK_OWNER)" in sa_walt
    assert "marble_sa_im_hit(MSA_IM_HIT_SS_LOCK);" in sa_walt

    p1 = P1_WALT_C.read_text()
    assert "EXPORT_SYMBOL_GPL(marble_sa_set_binder_ux_flag);" in p1
    assert "EXPORT_SYMBOL_GPL(marble_sa_clear_all_binder_ux_flag);" in p1

    bsys = BINDER_SYSFS_C.read_text()
    assert "_IOC(_IOC_WRITE, 'i', 0, 'z')" in bsys
    assert "copy_from_user(args, (void __user *)arg, sizeof(args))" in bsys
    assert re.search(r"copy_from_user\([^;]*_IOC_SIZE", bsys) is None, "Must never copy _IOC_SIZE(OBS_IOCTL_SET_UX_FLAG)!"
    assert "obs_resolve_ux_pid(pid, false)" in bsys
    assert "obs_resolve_ux_pid(args[0], true)" in bsys
    assert ".proc_ioctl\t= obs_ux_flag_ioctl" in bsys
    assert "(s->id == OBS_NODE_UX_FLAG) ? &obs_ux_flag_ops" in bsys

    bsched = BINDER_SCHED_C.read_text()
    assert "marble_sa_set_binder_ux_flag(task, (u8)enable);" in bsched
    assert "marble_sa_set_binder_ux_flag(evict_t, 0);" in bsched
    assert "marble_sa_clear_all_binder_ux_flag();" in bsched
    assert "Reclaim exited or PID-reused entries before evicting a live task" in bsched
    assert "marble_sa_unset_inherit_ux(st, MSA_INH_BINDER_ASYNC);" in bsched
    assert "if (start_time && e->start_time != start_time)\n\t\t\t\tcontinue;" in bsched

    sab = SA_BINDER_C.read_text()
    assert "bflag = marble_sa_binder_ux_flag(current);" in sab
    assert "if (prio < 0 && !bflag)" in sab
    assert "if (prio >= 0 || bflag >= 2U)" in sab
    assert "tag |= MBUX_INSERT_HEAD;" in sab
    # Ensure bit 0 (BINDER_TXN_OEM_UI_INHERIT_RT) is never written.
    assert "BIT_ULL(0)" not in sab
    assert "sb_async_release((thread && thread->task) ? thread->task : current, false);" in sab

    fbm = FBG_MAIN_C.read_text()
    assert "OFB_MASK & ~BIT(id)" in fbm
    assert "if (add && (t->groups & BIT(id)))" in fbm
    assert "if (add && nr + to_add > limit)" in fbm
    assert "if (!add && id < CFBT_BASE && (groups[id].ui == t || groups[id].render == t))" in fbm
    assert "cmd == CMD_ID_BOOST_STUNE_GPU" in fbm
    assert "cmd == CMD_ID_BOOST_STUNE" in fbm

    assert KGSL_PATCH.is_file()
    kp = KGSL_PATCH.read_text()
    assert "adreno_is_gen7_4_0(adreno_dev) && err_details_0 == 0x10008e07" in kp
    assert "adreno_is_gen7_4_0(adreno_dev) && err_details[0] == 0x10008e07" in kp
    assert "dev_warn_once(" in kp
    assert "marble-kgsl-a725-ahb-nowarn.patch" in SOURCES_SH.read_text()
    assert "DEFINE_PER_CPU(char[36], gen7_fault_block_str)" in kp

    fbg_c = FBG_FREQ_C.read_text()
    assert "game_ed_user_pid_ref" in fbg_c and "game_ed_user_task" not in fbg_c

    gcl_c = (REPO / "kernel-overlay/kernel/sched/walt/game_cpu_load.c").read_text()
    assert "tt_target_pid_ref" in gcl_c and "tt_target_task" not in gcl_c

    stune_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/oplus_bsp_sched_tune.c").read_text()
    assert "stune_map_lock" not in stune_c and "stune_task_map" not in stune_c

    for aiz_rel in (
        "kernel-overlay/mm/oplus_mm_p5/aizerofs/aizerofs.c",
        "kernel-overlay/mm/oplus_mm_p5/aizerofs/aizerofs_shrink.c",
    ):
        aiz_txt = (REPO / aiz_rel).read_text()
        assert "(unsigned long)dbuf_cache" not in aiz_txt
        assert "(unsigned long)mark" not in aiz_txt

    sec_p = (REPO / "patches/drivers/marble-driver-security-pm-fixes.patch").read_text()
    assert 'sscanf(buf + AWRW_HDR_LEN + 1 + i * 5, "0x%02x", &temp_data) != 1' in sec_p
    assert "gpio_is_valid(aw882xx->irq_gpio)" in sec_p

    # Vetted & fixed Opt18 invariants
    p7 = (REPO / "patches/kernel/marble-p7-oplus-upstream-opt.patch").read_text()
    assert "static bool marble_mglru_cool_unmap __read_mostly = true;" in p7
    assert "static bool marble_mglru_demand_readaround __read_mostly = true;" in p7
    assert "bool oplus_alloc_adjust __read_mostly = true;" in p7
    assert "EXPORT_SYMBOL_GPL(oplus_alloc_adjust);" not in p7
    assert "fbg_floor" in p7
    assert "cpumask_test_cpu(wg_policy->driving_cpu, policy->cpus)" in p7
    assert "marble-p7-oplus-upstream-opt.patch" in SOURCES_SH.read_text()

    assert "MSA_IM_HIT_SYSTEMSERVER," in sa_h
    assert "bool (*apply_util)(int cpu, unsigned long *util);" in sa_h
    assert "marble_register_mm_rvh_ops" not in sa_h
    assert "if (im & MSA_IM_COMPRESS_THREAD)" in sa_walt
    assert "if ((im & MSA_IM_SYSTEMSERVER) &&" in sa_walt
    assert ".skip_migration = fbg_skip_migration," in fbg_c
    assert "BIT(SF_FRAME_GROUP_ID) |" not in fbg_c
    assert ".apply_util = stune_apply_util," in stune_c

    kcomp_c = (REPO / "kernel-overlay/drivers/block/zram/hybridswap/kcompressd.c").read_text()
    assert "static bool g_kcomp_enable = true;" in kcomp_c
    assert "static unsigned int nr_kcompressd = 2;" in kcomp_c
    assert "bio_iter_iovec(bio, bio->bi_iter)" in kcomp_c

    gf_c = (REPO / "kernel-overlay/net/oplus_net/oplus_game_first.c").read_text()
    assert "register_trace_net_dev_queue(" in gf_c
    assert "marble_register_net_rvh_ops(" in gf_c

    for cfg in ("rootless.config", "nova.config", "marble-cos.fragment"):
        cfg_txt = (REPO / "config/kernels" / cfg).read_text()
        assert 'CONFIG_DEFAULT_TCP_CONG="bbr"' in cfg_txt
        assert "CONFIG_DEFAULT_BBR=y" in cfg_txt

    # Explicit regression guards: rejected Opt18 hunks must stay out
    kopt_c = (REPO / "kernel-overlay/mm/oplus_mm_p5/kswapd_opt/oplus_bsp_kswapd_opt.c").read_text()
    assert "vh_adjust_alloc_flags" not in kopt_c
    memload_c = (REPO / "kernel-overlay/mm/oplus_mm_ext/oplus_bsp_memload_opt.c").read_text()
    assert "vh_mglru_shrink_folio_list" not in memload_c
    lk_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/synchronize/locking_main.c").read_text()
    assert "unsigned int g_opt_enable;" in lk_c
    reclaim_c = (REPO / "kernel-overlay/mm/oplus_mm_ext/oplus_bsp_mm_reclaim_ext.c").read_text()
    assert "marble_balance_anon_file_reclaim" not in reclaim_c


def run_host_c_tests() -> None:
    sa_h = SA_H.read_text()
    sa_abi = SA_ABI_H.read_text()
    fbg_h = FBG_INTERNAL_H.read_text()
    fbg_c = FBG_FREQ_C.read_text()

    im_defs = "\n".join(re.findall(r"^#define MSA_(?:AUDIO|IM_[A-Z_]+)\s+BIT\(\d+\)$", sa_h, re.M))
    update_im = extract_func(sa_abi, "static int msa_update_im(")
    apply_stune = extract_func(fbg_c, "int fbg_freq_apply_stune(")
    init_defaults = extract_func(fbg_c, "static void fbg_init_group_defaults(")
    eff_period = extract_func(fbg_c, "static u64 fbg_effective_period(")
    resolve_ed = extract_func(fbg_c, "static u64 fbg_resolve_ed_duration_ns(")
    ed_boost_u = extract_func(fbg_c, "static unsigned long fbg_ed_boost_util(")
    enum_boost = re.search(r"enum fbg_boost_type \{.*?\};", fbg_h, re.S).group(0)
    struct_stune = re.search(r"struct ofb_stune_data \{.*?\};", fbg_h, re.S).group(0)

    c_code = f"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>

typedef uint32_t u32;
#define BIT(n) (1U << (n))
#define clamp(val, lo, hi) ((val) < (lo) ? (lo) : ((val) > (hi) ? (hi) : (val)))
#define raw_spin_lock_irqsave(l, f) do {{ (void)(l); (f) = 0; }} while (0)
#define raw_spin_unlock_irqrestore(l, f) do {{ (void)(l); (void)(f); }} while (0)

{im_defs}
{update_im}

#define STUNE_DEF 0x444546
#define FBG_ED_DURATION_MAX_NS 100000000
#define STUNE_SF 0x5346
enum {{
    SF_FRAME_GROUP_ID = 2,
    GAME_FRAME_GROUP_ID = 3,
    INPUTMETHOD_FRAME_GROUP_ID = 4,
    MULTI_FBG_ID = 5,
    MAX_NUM_FBG_ID = 10,
}};
{enum_boost}
{struct_stune}
typedef uint64_t u64;
#define NSEC_PER_SEC 1000000000ULL
#define mult_frac(x, numer, denom) (((x) * (numer)) / (denom))
#define div_u64(x, y) ((x) / (y))
struct fbg_group_rt {{
    u64 period;
    int stune[BOOST_MAX_TYPE];
    int vutil_margin;
}};
static int fbg_rt_lock;
static struct fbg_group_rt fbg_rt[MAX_NUM_FBG_ID];

{init_defaults}
{apply_stune}
{eff_period}
{resolve_ed}
{ed_boost_u}

int main(void) {{
    unsigned int cmd = _IOC(_IOC_WRITE, 'i', 0, 'z');
    assert(cmd == 0x407a6900U);
    assert(sizeof(struct ofb_stune_data) == 68);

    u32 next = 0;
    assert(msa_update_im(0, 10, false, &next) == 0 && next == MSA_IM_SS_LOCK_OWNER);
    assert(msa_update_im(next, 74, false, &next) == 0 && next == 0);
    assert(msa_update_im(0, 11, false, &next) == 0 && next == MSA_IM_FORBID_SET_CPU_AFFINITY);
    assert(msa_update_im(0, 16, false, &next) == 0 && next == MSA_IM_TPD_SET_CPU_AFFINITY);
    assert(msa_update_im(0, 17, false, &next) == 0 && next == MSA_IM_COMPRESS_THREAD);
    assert(msa_update_im(0, 10, true, &next) == -EPERM);
    assert(msa_update_im(0, 11, true, &next) == -EPERM);
    assert(msa_update_im(0, 16, true, &next) == -EPERM);
    assert(msa_update_im(0, 17, true, &next) == -EPERM);
    assert(msa_update_im(0, 6, true, &next) == 0 && next == MSA_AUDIO);
    assert(msa_update_im(0, 0, false, &next) == -EOPNOTSUPP);
    assert(msa_update_im(0, 19, false, &next) == -EOPNOTSUPP);
    assert(msa_update_im(0, 2, false, &next) == -EOPNOTSUPP);
    assert(msa_update_im(0, 9, false, &next) == -EOPNOTSUPP);

    for (int i = SF_FRAME_GROUP_ID; i < MAX_NUM_FBG_ID; i++)
        fbg_init_group_defaults(i);

    /* Simulate OplusUIFirstManager.setTaskAnimation() start */
    struct ofb_stune_data start = {{
        .m_rtg = {{ .level = 0 }},
        .boost_freq = 50,
        .boost_migr = 50,
        .vutil_margin = 255,
        .util_frame_rate = -1,
        .util_min_threshold = -1,
        .util_min_obtain_view = -1,
        .util_min_timeout = -1,
        .ed_task_boost_mid_duration = -1,
        .ed_task_boost_mid_util = -1,
        .ed_task_boost_max_duration = -1,
        .ed_task_boost_max_util = -1,
        .ed_task_boost_timeout_duration = -1,
        .boost_sf_freq_nongpu = -1,
        .boost_sf_migr_nongpu = -1,
        .boost_sf_freq_gpu = -1,
        .boost_sf_migr_gpu = -1,
    }};
    int id = MULTI_FBG_ID + 1;
    fbg_rt[id].vutil_margin = 12;
    assert(fbg_freq_apply_stune(&start) == 0);
    assert(fbg_rt[id].stune[BOOST_DEF_FREQ] == 50);
    assert(fbg_rt[id].stune[BOOST_DEF_MIGR] == 50);
    assert(fbg_rt[id].vutil_margin == 12);
    assert(fbg_rt[id].stune[BOOST_UTIL_MIN_OBTAIN_VIEW] == 300);
    assert(fbg_rt[id].stune[BOOST_UTIL_MIN_TIMEOUT] == 600);
    assert(fbg_rt[id].stune[BOOST_ED_TASK_MID_DURATION] == 6000000);
    assert(fbg_rt[id].stune[BOOST_ED_TASK_MAX_DURATION] == 8000000);
    assert(fbg_rt[id].stune[BOOST_ED_TASK_TIME_OUT_DURATION] == 20000000);

    /* Simulate OplusUIFirstManager.setTaskAnimation() end */
    struct ofb_stune_data end = start;
    end.boost_freq = STUNE_DEF;
    end.boost_migr = -1;
    assert(fbg_freq_apply_stune(&end) == 0);
    assert(fbg_rt[id].stune[BOOST_DEF_FREQ] == 0);
    assert(fbg_rt[id].stune[BOOST_DEF_MIGR] == 0);
    assert(fbg_rt[id].vutil_margin == 12);
    assert(fbg_rt[id].stune[BOOST_ED_TASK_MID_DURATION] == 6000000);

    /* Negative vutil_margin still applies when not 0xff/STUNE_DEF, and STUNE_DEF resets it */
    struct ofb_stune_data vm = start;
    vm.boost_freq = -1;
    vm.boost_migr = -1;
    vm.vutil_margin = -15;
    assert(fbg_freq_apply_stune(&vm) == 0);
    assert(fbg_rt[id].vutil_margin == -15);
    vm.vutil_margin = STUNE_DEF;
    assert(fbg_freq_apply_stune(&vm) == 0);
    assert(fbg_rt[id].vutil_margin == 0);

    /* Verify upper-bound clamp on ed_task_boost_*_duration */
    struct ofb_stune_data ed = start;
    ed.boost_freq = -1;
    ed.boost_migr = -1;
    ed.ed_task_boost_mid_duration = 500000000;
    ed.ed_task_boost_max_duration = 600000000;
    ed.ed_task_boost_timeout_duration = 700000000;
    assert(fbg_freq_apply_stune(&ed) == 0);
    assert(fbg_rt[id].stune[BOOST_ED_TASK_MID_DURATION] == FBG_ED_DURATION_MAX_NS);
    assert(fbg_rt[id].stune[BOOST_ED_TASK_MAX_DURATION] == FBG_ED_DURATION_MAX_NS);
    assert(fbg_rt[id].stune[BOOST_ED_TASK_TIME_OUT_DURATION] == FBG_ED_DURATION_MAX_NS);

    /* Verify dual-unit (% and ns) 2-tier ED boost util + timeout cutoff + frame rate period */
    fbg_init_group_defaults(id);
    fbg_rt[id].period = 16666667ULL;
    fbg_rt[id].stune[BOOST_UTIL_FRAME_RATE] = 120;
    u64 p120 = fbg_effective_period(&fbg_rt[id]);
    assert(p120 == 8333333ULL);
    assert(fbg_ed_boost_util(&fbg_rt[id], p120, 5000000ULL) == 0);
    assert(fbg_ed_boost_util(&fbg_rt[id], p120, 6500000ULL) == 300UL);
    assert(fbg_ed_boost_util(&fbg_rt[id], p120, 9000000ULL) == 600UL);
    assert(fbg_ed_boost_util(&fbg_rt[id], p120, 20000000ULL) == 0);

    /* Percentage unit (OPlus SM8635 style: 60%, 80%, 200% of 8.33ms @ 120Hz) */
    fbg_rt[id].stune[BOOST_ED_TASK_MID_DURATION] = 60;
    fbg_rt[id].stune[BOOST_ED_TASK_MAX_DURATION] = 80;
    fbg_rt[id].stune[BOOST_ED_TASK_TIME_OUT_DURATION] = 200;
    assert(fbg_ed_boost_util(&fbg_rt[id], p120, 4900000ULL) == 0);
    assert(fbg_ed_boost_util(&fbg_rt[id], p120, 5100000ULL) == 300UL);
    assert(fbg_ed_boost_util(&fbg_rt[id], p120, 6700000ULL) == 600UL);
    assert(fbg_ed_boost_util(&fbg_rt[id], p120, 16700000ULL) == 0);

    puts("PASS: sched_assist IM_FLAG, binder ux_flag ABI, frame_boost 2-tier ED, stune sentinels, KGSL & vetted Opt18");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="marble_sa_abi_") as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(c_code)
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    check_static_invariants()
    run_host_c_tests()
