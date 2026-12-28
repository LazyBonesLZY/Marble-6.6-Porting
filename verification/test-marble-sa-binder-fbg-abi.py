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
        "MSA_IM_GC_DAEMON\tBIT(19)",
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
    assert "marble_sa_set_binder_ux_mode(task, (u8)enable);" in bsched
    assert "marble_sa_set_binder_ux_mode(evict_t, 0);" in bsched
    assert "marble_sa_clear_all_binder_ux_flag();" in bsched
    assert "Reclaim exited or PID-reused entries before evicting a live task" in bsched
    assert "marble_sa_unset_inherit_ux(st, MSA_INH_BINDER_ASYNC);" in bsched
    assert "if (start_time && e->start_time != start_time)\n\t\t\t\tcontinue;" in bsched

    sab = SA_BINDER_C.read_text()
    assert "bflag = marble_sa_binder_ux_flag(current);" in sab
    assert "if (prio < 0 && !bflag && !relay)" in sab
    assert "if (prio >= 0 || bflag == 2U)" in sab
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
    assert "(err_details_0 == 0x10008e06 || err_details_0 == 0x10008e07)" in kp
    assert "(err_details[0] == 0x10008e06 || err_details[0] == 0x10008e07)" in kp
    assert "dev_warn_once(" in kp
    assert "marble-kgsl-a725-ahb-nowarn.patch" in SOURCES_SH.read_text()
    assert "char fault_block[40];" in kp
    assert "DEFINE_PER_CPU(char[36], gen7_fault_block_str)" not in kp
    assert "raw_cpu_ptr(gen7_fault_block_str)" not in kp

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

    aod_p = (REPO / "patches/drivers/marble-oplus-touch-aod-gestures.patch").read_text()
    assert "marble-oplus-touch-aod-gestures.patch" in SOURCES_SH.read_text()
    assert aod_p.count("input_report_key(cd->input_dev, KEY_GOTO, 1);") >= 2
    assert "((eff & GESTURE_SINGLE_TAP) && oplus_st_en)" in aod_p
    assert "pm_wakeup_event(cd->bus->dev, 500);" in aod_p
    assert "goodix_record_oplus_gesture(cd, 1, gs_event.gesture_data);" in aod_p
    assert "else if (xiaomi_touch_notify_double_tap())" in aod_p
    assert "res = hw_ops->gesture(core_data, 0);" in aod_p
    assert "-\tres = hw_ops->gesture(core_data, target_gesture_type);" in aod_p
    assert '"double_tap_enable_indep", 0660, &goodix_double_tap_indep_ops, true' in aod_p
    assert '"coordinate", 0444, &goodix_coordinate_ops, true' in aod_p
    assert "goodix_effective_gesture_type(cd)" in aod_p
    assert "KEY_F4" not in aod_p
    assert '"0,0:0,0:0,0:0,0:0,0:0,0:0,0"' in aod_p
    assert "cd->game.indep_configured = true;" in aod_p

    # Goodix deep-sleep SPI/wakeup reliability invariants
    gspi_p = (REPO / "patches/drivers/marble-goodix-spi-pm-resume-wait.patch").read_text()
    assert "marble-goodix-spi-pm-resume-wait.patch" in SOURCES_SH.read_text()
    assert "device_init_wakeup(&spi->dev, true);" in gspi_p
    assert "device_init_wakeup(&spi->dev, false);" in gspi_p
    assert "goodix_spi_xfer_active" in gspi_p
    assert ".suspend_noirq = goodix_spi_pm_suspend_noirq," in gspi_p
    assert "pm_wakeup_dev_event(&spi->dev, 1000, true);" in gspi_p
    assert "pm_wakeup_dev_event(cd->bus->dev, 1000, true);" in gspi_p
    assert "goodix_pm_stay_awake(cd);" in gspi_p
    assert "goodix_pm_stay_awake(core_data);" in gspi_p
    assert "wakeup_source_register(bus_interface->dev, \"goodix_ts_wake\");" in gspi_p
    assert "mutex_lock(&core_data->pm_mutex);" in gspi_p
    assert "cancel_delayed_work(&core_data->gesture_work);" in gspi_p
    assert "synchronize_irq(core_data->irq);" in gspi_p
    assert "hw_ops->after_event_handler(cd);" in gspi_p
    assert "goodix_queue_gesture_work(" in gspi_p
    assert "+\tmutex_init(&core_data->tui_transition_lock);" in gspi_p
    relax_pos = gspi_p.index("+\tgoodix_pm_relax(cd);")
    wake_after_pos = gspi_p.index("+\t\tpm_wakeup_dev_event(cd->bus->dev, wake_ms, true);")
    assert relax_pos < wake_after_pos, "goodix_pm_relax() must precede post-event pm_wakeup_dev_event()"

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
    assert "MSA_SCENE_EXT\tBIT(8)" in sa_h
    assert "bool (*apply_util)(int cpu, unsigned long *util);" in sa_h
    assert "marble_register_mm_rvh_ops" not in sa_h
    assert "if (im & MSA_IM_COMPRESS_THREAD)" in sa_walt
    assert "MSA_LAUNCHER_SI | MSA_SCENE_EXT" in sa_walt
    assert "app_rt || (app_im & MSA_IM_RENDER_THREAD)" in sa_walt
    assert "if ((im & MSA_IM_SYSTEMSERVER) &&" in sa_walt
    assert ".skip_migration = fbg_skip_migration," in fbg_c
    assert "BIT(SF_FRAME_GROUP_ID) |" not in fbg_c
    assert ".apply_util = stune_apply_util," in stune_c
    assert "if (d->capacity_need == 0 && ret == -ENOENT)\n\t\t\treturn 0;" in fbm
    assert "return d->capacity_need == 0 ? 0 : -ESRCH;" in fbm
    assert "return ret ?: id;" not in fbm

    gpu_tz_p = (REPO / "patches/kernel/marble-gpu-adreno-tz-120hz-ramp.patch").read_text()
    assert "marble-gpu-adreno-tz-120hz-ramp.patch" in SOURCES_SH.read_text()
    assert "#define MARBLE_GPU_BUS_CLIFF_HZ\t\t439000000UL" in gpu_tz_p
    assert "marble_gpu_bus_cliff_level(struct devfreq *devfreq)" in gpu_tz_p
    assert "raw_total = priv->bin.total_time;" in gpu_tz_p
    assert "raw_busy = priv->bin.busy_time;" in gpu_tz_p
    assert "READ_ONCE(marble_sa.scene) & MARBLE_GPU_ANIM_SCENES" in gpu_tz_p

    girq_p = (REPO / "patches/drivers/marble-goodix-gesture-reset-irq-clear.patch").read_text()
    assert "marble-goodix-gesture-reset-irq-clear.patch" in SOURCES_SH.read_text()
    assert "+\tif (hw_ops->after_event_handler)\n+\t\thw_ops->after_event_handler(core_data);" in girq_p
    assert "+\tirq_set_irqchip_state(core_data->irq, IRQCHIP_STATE_PENDING, false);" in girq_p
    assert girq_p.index("IRQCHIP_STATE_PENDING, false") < girq_p.index("hw_ops->irq_enable(core_data, true);")

    kcomp_c = (REPO / "kernel-overlay/drivers/block/zram/hybridswap/kcompressd.c").read_text()
    assert "static bool g_kcomp_enable = true;" in kcomp_c
    assert "static unsigned int nr_kcompressd = 4;" in kcomp_c
    assert "#define KCOMP_DEFAULT_QUEUE_SIZE\t2048U" in kcomp_c
    assert "bio_iter_iovec(bio, bio->bi_iter)" in kcomp_c
    # Typed kfifo prevents 8-byte partial-write corruption on 24B struct kcomp_work -> CFI panic.
    assert "DECLARE_KFIFO_PTR(fifo, struct kcomp_work);" in kcomp_c
    assert "kfifo_alloc(&kcomp_workers[i].fifo, qsize, GFP_KERNEL)" in kcomp_c
    assert "kfifo_put(&w->fifo, item)" in kcomp_c
    assert "kfifo_get(&w->fifo, &item)" in kcomp_c
    assert "kfifo_in(" not in kcomp_c and "kfifo_out(" not in kcomp_c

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
    assert "!(*alloc_gfp & __GFP_NORETRY)" in kopt_c
    memload_c = (REPO / "kernel-overlay/mm/oplus_mm_ext/oplus_bsp_memload_opt.c").read_text()
    assert "vh_mglru_shrink_folio_list" not in memload_c
    assert "if (lru_gen_enabled() || !atomic_read(&mapcount_protect_ready))" in memload_c
    assert "oplus_mglru_inc_refs_lockless(folio)" in memload_c
    assert "smp_load_acquire(&last_jiffies)" in memload_c
    assert "smp_store_release(&last_jiffies" in memload_c
    assert "folio_mark_accessed(folio);" not in memload_c
    lk_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/synchronize/locking_main.c").read_text()
    assert "unsigned int g_opt_enable;" in lk_c
    reclaim_c = (REPO / "kernel-overlay/mm/oplus_mm_ext/oplus_bsp_mm_reclaim_ext.c").read_text()
    assert "marble_balance_anon_file_reclaim" not in reclaim_c
    assert "zone->_watermark[WMARK_PROMO] += delta;" in reclaim_c

    # OptFix19 post-7e2f7ef full-review invariants
    assert "WRITE_ONCE(ext->fbg_wake_ts, sched_clock());" in fbm
    assert "wake_ts = fbg_task_wake_ts(tsk);" in fbg_c
    assert "return kmalloc_flags == ((flags | __GFP_NOWARN) & ~__GFP_DIRECT_RECLAIM);" in p7
    assert "oplus_game_first_claim_thread_report(&s_last_rx_thread" in gf_c
    assert "oplus_game_first_claim_thread_report(&s_last_tx_thread" in gf_c
    for cfg in ("rootless.config", "nova.config", "marble-cos.fragment"):
        cfg_txt = (REPO / "config/kernels" / cfg).read_text()
        assert "CONFIG_NET_SCH_DEFAULT=y" in cfg_txt
        assert "CONFIG_DEFAULT_FQ=y" in cfg_txt
        assert 'CONFIG_DEFAULT_NET_SCH="fq"' in cfg_txt

    ti_c = (REPO / "kernel-overlay/kernel/sched/walt/marble_task_info.c").read_text()
    assert "TI_WAIT_STALE_NS" in ti_c and "w->birth = current->start_boottime;" in ti_c
    lks_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/synchronize/kern_lock_stat.c").read_text()
    assert "if (start && !need_stat && !need_rel && !need_osq)" in lks_c
    sal_c = (REPO / "kernel-overlay/kernel/sched/walt/sa_locking.c").read_text()
    assert "sa_inh_remove_waiter(" in sal_c and "sa_inh_add_waiter(" in sal_c
    assert "sa_inh_has_other_waiter(" in sal_c and "get_task_pid(owner, PIDTYPE_PID)" in sal_c
    assert "register_trace_android_vh_mutex_unlock_slowpath_bf_wakeq(" in sal_c
    assert "overflow_waiters" not in sal_c
    sba_c = (REPO / "kernel-overlay/kernel/sched/walt/sa_binder_async.c").read_text()
    assert "get_task_pid(task, PIDTYPE_PID)" in sba_c
    assert "GAME_WLAN_DSCP_EF" in gf_c and "oplus_game_first_mark_wlan_dscp(" in gf_c
    assert "READ_ONCE(sk->android_oem_data1)" in gf_c
    cb_c = (REPO / "kernel-overlay/kernel/sched/walt/cpufreq_bouncing.c").read_text()
    assert "c->req_min_limit_idx" in cb_c and "cb_game_bypass" in cb_c
    assert "MSA_SCENE_EXT" in cb_c
    go_c = (REPO / "kernel-overlay/kernel/sched/walt/oplus_bsp_game_opt_main.c").read_text()
    assert "walt_cb_set_game_bypass(owner != NULL);" in go_c
    assert "if (!READ_ONCE(stune_enable) || !p" not in stune_c
    fgio_p = (REPO / "patches/kernel/marble-oplus-fgio-01-bio-bfq.patch").read_text()
    assert 'if (!cpu && !strcmp(name, "foreground"))' in fgio_p
    # Fix20 post-48422ea adversarial review invariants
    bs_c = BINDER_SCHED_C.read_text()
    sam_c = (REPO / "kernel-overlay/kernel/sched/walt/oplus_bsp_sched_assist_main.c").read_text()
    assert "get_pid(task_pid(" not in bs_c
    assert "pid_ref = get_task_pid(task, PIDTYPE_PID);" in bs_c
    assert "fail_binder:\n\tsa_binder_async_exit();\n\tmarble_sa_clear_all_inherit();" in sam_c
    # ColorOS 17 ART gc_priority_optimize ux_task_app ("p <pid> <tid> <val>" + MSA_RESET) & same-TGID permission invariants
    assert "msa_update_ux(READ_ONCE(*field), val, ioctl || app, &next);" in sam_c
    assert "msa_parse_ux_app(s, task_tgid_vnr(current), task_pid_vnr(current)," in sam_c
    msa_perm_fn = extract_func(sam_c, "static int msa_permission(")
    assert "same_thread_group(p, current) && uid_eq(task_uid(p), current_uid())" in msa_perm_fn
    assert "uid != 1000 && (uid < 10000 || uid > 19999)" not in msa_perm_fn
    assert "rcu_access_pointer(p->thread_pid)" in ti_c
    assert memload_c.count("lru_gen_enabled() || !atomic_read(&mapcount_protect_ready)") == 3
    aiz_s = (REPO / "kernel-overlay/mm/oplus_mm_p5/aizerofs/aizerofs_shrink.c").read_text()
    assert "alloc_pages > done_pages" in aiz_s
    assert aiz_s.count("dmabuf_cache_destroy(dbuf_cache);") >= 3
    hybs_c = (REPO / "kernel-overlay/drivers/block/zram/hybridswap/hybridswap_core.c").read_text()
    assert hybs_c.count("hybs_drain_xa();") == 2
    assert "xa_for_each(&hybs_xa" not in hybs_c  # A disk reset must not clear other devices.
    assert "list_del_rcu(&zram->hybs_node);" in hybs_c and "g_hybs_zram" not in hybs_c
    assert "atomic64_dec_if_positive(&zram->hybs_tracked_slots);" in hybs_c
    rb_c = (REPO / "kernel-overlay/net/oplus_net/oplus_routerboost_game_monitor.c").read_text()
    assert "if (!READ_ONCE(rb_dscp_enable) || !is_fast_udp)" in rb_c
    assert "pskb_may_pull(skb, nh_off + sizeof(struct iphdr))" in rb_c
    assert "pskb_may_pull(skb, nh_off + sizeof(struct iphdr))" in gf_c

    # OptFix21 post-b1b5b73 selective stability & OPlus feature invariants
    assert "bool afs_config_get_scene(int scene_type, int *anim_type, int *enhance_level);" in sa_h
    assert "msa_put_reserved" in p1 and "msa_refresh_cpu_offline" in p1
    assert "#define SA_INH_BITS\t8" in sal_c
    saddl_c = (REPO / "kernel-overlay/kernel/sched/walt/sa_ddl.c").read_text()
    assert "marble_walt_sa_refresh_deferred(p);" in saddl_c
    hans_c = (REPO / "kernel-overlay/kernel/sched/walt/oplus_hans.c").read_text()
    assert "IPPROTO_UDP" in hans_c and "ipv6_find_hdr(" in hans_c
    assert ".len = sizeof(struct hans_message) + 1" in hans_c
    assert "nla_len(attr) > sizeof(req) + 1" in hans_c
    assert "BOOST_CLIENT_COMPOSITION" in fbm and "CMD_ID_SF_COMPOSE_HINT" in fbm
    assert "afs_config_get_scene(" in fbg_c
    grt_c = (REPO / "kernel-overlay/kernel/sched/walt/game_rt_task.c").read_text()
    assert "game_rt_try_promote_tid(" in grt_c and "marble_sa_set_pref_cluster(p, pref_cluster);" in grt_c

    osv_h = (REPO / "kernel-overlay/include/linux/marble_mm_osvelte.h").read_text()
    assert "marble_osvelte_register_scene_cb(" in osv_h
    osv_c = (REPO / "kernel-overlay/mm/oplus_mm/oplus_bsp_mm_osvelte.c").read_text()
    assert "marble_osvelte_notify_scene(" in osv_c
    assert "if (hdr.private_data == MM_SCENE_CAMERA_PREOPEN)\n\t\t\treturn 0;" not in osv_c
    bp_c = (REPO / "kernel-overlay/mm/oplus_mm_ext/oplus_bsp_boost_pool.c").read_text()
    assert "bp_on_scene_change" in bp_c and "bp_mem_emergency()" in bp_c
    uxm_c = (REPO / "kernel-overlay/mm/oplus_mm/oplus_bsp_uxmem_opt.c").read_text()
    assert "oplus_uxmem_pool_shrinker" in uxm_c and "PageHWPoison(page)" in uxm_c
    ar_c = (REPO / "kernel-overlay/mm/oplus_mm_ext/oplus_bsp_async_reclaim.c").read_text()
    assert "ar_suspend_or_freezing()" in ar_c and "!(gfp_mask & __GFP_FS)" in ar_c
    erofs_p = (REPO / "patches/kernel/marble-erofs-zstd-read.patch").read_text()
    assert "pending_wksp" in erofs_p
    p2_p = (REPO / "patches/kernel/marble-p2-mm-storage.patch").read_text()
    assert "alloc_percpu(struct io_mon_cpu)" in p2_p
    assert "DEFINE_PER_CPU(struct io_mon_cpu, io_mon_pcpu)" not in p2_p
    assert "alloc_percpu(struct msa_refresh_cpu)" in p1
    assert "DEFINE_PER_CPU(struct msa_refresh_cpu, msa_refresh_q)" not in p1
    assert "EXPORT_SYMBOL_GPL(marble_osvelte_notify_scene);" in p2_p
    assert 'strncmp(trimmed, "high_frame_rate", 15)' in sec_p and "goodix_apply_report_rate(cd, high)" in sec_p
    intree_p = (REPO / "patches/kernel/marble-intree-driver-hardening.patch").read_text()
    assert "oplus_wired_lock" in intree_p and "glink state went down while waiting for rw_lock" in intree_p
    gro_p = (REPO / "patches/kernel/marble-oplus-net-gro-linear-head.patch").read_text()
    assert "NAPI_GRO_CB(skb)->frag0_len >= hlen" in gro_p
    p1_patch = (REPO / "patches/kernel/marble-p1-walt-hooks.patch").read_text()
    assert "cpufreq_cpu_get_raw(" in p1_patch and "!policy_is_inactive(pol)" in p1_patch
    assert "cpufreq_cpu_get(" not in p1_patch

    # FullReviewFix22 post-0e3e3b6 adversarial review invariants
    assert "void marble_sa_upgrade_inherit_ux(" in sa_h
    assert "#define MSA_AFS_SCENE_BITS\t7U" in sa_h
    assert "EXPORT_SYMBOL_GPL(marble_sa_upgrade_inherit_ux);" in p1
    assert "msa_refresh_cpu_online" in p1 and "irq_work_queue_on(&tq->work, dst_cpu);" in p1
    assert "marble_sa_upgrade_inherit_ux(owner, type," in sal_c
    assert "sa_rwsem_write_finished" in sal_c and "MARBLE_RWSEM_FLAG_WAITERS" in sal_c
    assert "while (cnt-- > 0)\n\t\t\tmarble_sa_unset_inherit_ux(task, MSA_INH_BINDER);" in sab
    afs_c = (REPO / "kernel-overlay/kernel/sched/walt/afs_config.c").read_text()
    assert "(s8)tbl->scenes[scene_type].animation_type" in afs_c
    assert "(s8)tbl->scenes[scene_type].enhance_level" in afs_c
    assert "for (bit = 0; bit < MSA_AFS_SCENE_BITS; bit++)" in fbg_c
    assert "c->acc_ns >= c->limit_thres_ns" in cb_c and "c->down_limit_ns" in cb_c
    assert "c->min_limit_idx > 0 && c->min_limit_idx < c->nr_freqs" in cb_c
    assert "if (limit_lvl >= 1000)" in cb_c
    # Prevent self-locking at min_limit_idx, honor interactive scenes & policy->min in cb_cap.
    assert "if (idx > c->min_limit_idx)" in cb_c
    assert "if (idx >= c->min_limit_idx)" not in cb_c
    assert "MSA_SLIDE | MSA_ANIM_START | MSA_ANIM | MSA_INPUT | MSA_LAUNCHER_SI" in cb_c
    assert "unsigned int min_khz = READ_ONCE(policy->min);" in cb_c
    assert "cap = max(c->freqs[c->limit_idx], min_khz);" in cb_c
    # Prevent cold-launch 16 KiB readahead crushing when GiB of MemAvailable remain.
    assert "si_mem_available()" in reclaim_c
    assert "ra_live_high_wm()" in reclaim_c
    assert "clamp(win / 4, 1U, 4U)" not in reclaim_c
    assert "clamp(ractl->file->f_ra.ra_pages / 4, 1UL, 4UL)" not in reclaim_c
    assert "if (plevel == 1 && !oplus_background_task(current, 250))" in reclaim_c
    assert "heavy_target = boosted_nr + (rem + 1U) / 2U;" in grt_c
    assert "DEFINE_MUTEX(game_rt_boost_lock);" in grt_c
    assert "for (i = BP_NUM_ORDERS - 1; i >= 0 && to_scan > 0; i--)" in bp_c
    assert "Release camera prefill ceiling once camera/preopen exits." in bp_c

    # WholeKernelAuditFix23 post-0bf03d9 deadlock, suspend, CMA & netlink invariants
    assert "lk_defer_debug_log(" in lks_c and "irq_work_sync(&lk_dbg_irq_work);" in lks_c
    assert "sa_put_pid_safe(" in sal_c and sal_c.count("sa_put_pid_safe(") == 6
    assert "refcount_dec_not_one(&pid->count)" in sal_c
    si_m = (REPO / "kernel-overlay/kernel/sched/oplus_cpu/oplus_bsp_schedinfo_main.c").read_text()
    assert "\tspinlock_t lock;" not in si_m and si_m.count("\traw_spinlock_t lock;") == 2
    wi_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu/si_waker_identify.c").read_text()
    assert "wi_defer_debug_log(" in wi_c and "irq_work_sync(&wi_dbg_irq_work);" in wi_c
    assert "cb_defer_debug_log(" in cb_c and "irq_work_sync(&cb_dbg_irq_work);" in cb_c
    eff_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/cpufreq/oplus_bsp_cpufreq_effiency.c").read_text()
    assert "eff_defer_debug_log(" in eff_c and "irq_work_sync(&eff_dbg_irq_work);" in eff_c
    fqm_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu/oplus_bsp_freqqos_main.c").read_text()
    assert "struct mfqm_stale_warn" in fqm_c and "u32 thresh[NR_CPUS];" in fqm_c
    assert "putback_lruvecd_queue();" in ar_c and "folio_add_lru(folio);" in ar_c
    assert "bp_page_poolable(page)" in bp_c and "!is_migrate_cma_page(page)" in bp_c
    wdog_c = (REPO / "kernel-overlay/kernel/oplus_dfr_p5/dfr_qcom/oplus_enhance_watchdog.c").read_text()
    assert "snapshot_top10_irqs_locked(" in wdog_c
    phn_c = (REPO / "kernel-overlay/kernel/oplus_dfr_power/power_hook_netlink.c").read_text()
    assert "nl_dump_work_fn" in phn_c and "stack_trace_print(" in phn_c
    sth_c = (REPO / "kernel-overlay/kernel/oplus_dfr_power/oplus_stability_helper.c").read_text()
    assert "sig_log_work_fn" in sth_c and "KUIDT_INIT(1000)" in sth_c
    frr_c = (REPO / "kernel-overlay/mm/oplus_mm_p5/file_read_record/file_read_record.c").read_text()
    assert 'pr_err("io_info_buffer is full\\n")' not in frr_c
    assert 'pr_err("io_monitor_record_check fail\\n")' not in frr_c
    dns_c = (REPO / "kernel-overlay/net/oplus_net_ext/oplus_dns_hook.c").read_text()
    assert "get_unaligned_be16(qdata + pos) == 1" in dns_c
    assert "ip_route_me_harder(state->net, NULL, rsp, RTN_UNSPEC)" in dns_c
    assert "ip6_route_me_harder(state->net, NULL, rsp)" in dns_c
    olc_c = (REPO / "kernel-overlay/drivers/oplus_p5_misc/dft/olc_main.c").read_text()
    assert "olc_genl_privileged()" in olc_c and "GENL_ADMIN_PERM" not in olc_c
    assert "__ro_after_init" not in olc_c
    assert "GENL_ADMIN_PERM" not in hans_c
    wlog_h = (REPO / "kernel-overlay/net/oplus_net_p5/wonder/wonder_log.h").read_text()
    wmac_c = (REPO / "kernel-overlay/net/oplus_net_p5/wonder/mac80211.c").read_text()
    assert "wonder_err_rl(" in wlog_h and "wonder_err_rl(" in wmac_c

    # OptFix27 MM & Networking invariants
    assert "if (!lru_gen_enabled()) {\n\t\tret = register_classic_lru_hooks();" not in memload_c
    assert "ret = register_classic_lru_hooks();" in memload_c
    assert "register_trace_android_vh_folio_add_file_rmap(" in memload_c
    assert "unregister_trace_android_vh_folio_add_file_rmap(" in memload_c
    assert "register_trace_android_vh_folio_remove_rmap(" in memload_c
    assert "unregister_trace_android_vh_folio_remove_rmap(" in memload_c
    assert "*success = false;" in memload_c and "folio_lru_gen(folio) >= 0" in memload_c
    assert "atomic_long_sub_floor0(" in memload_c
    assert "for (tries = 0; tries < cnt; tries++)" in kcomp_c
    assert "current_is_kswapd() || (current->flags & PF_MEMALLOC)" in uxm_c
    assert "high_wmark_pages(zone)" in uxm_c and "ux_normal_zone_above_high()" in uxm_c
    assert "atomic_inc(&ux_shrinking);" in uxm_c and "atomic_dec(&ux_shrinking);" in uxm_c
    fc_p = (REPO / "patches/kernel/marble-mm-fault-control.patch").read_text()
    assert '+	{ "kswapd_debug", 0644, debug_show, debug_set, CAP_SYS_ADMIN },' in fc_p
    stats_c = (REPO / "kernel-overlay/net/oplus_net_ext/oplus_stats_calc.c").read_text()
    assert "OPLUS_STATS_CALC_MSG_SET_ENABLED," in stats_c
    assert ".policy = s_stats_genl_policy," in stats_c
    assert "READ_ONCE(s_stats_enable)" in stats_c
    p4_net = (REPO / "patches/kernel/marble-p4-net.patch").read_text()
    assert "OPLUS_SYNC_DYNAMIC_MCC_ONOFF_SET," in p4_net
    assert "OPLUS_SYNC_DYNAMIC_MCC_QUOTA_SET," in p4_net
    opt27_mn = (REPO / "patches/kernel/marble-optfix27-mm-net.patch").read_text()
    assert "if (!info->send_nl_msg)" in opt27_mn
    assert "kobject_uevent(idletimer_tg_kobj, KOBJ_ADD);" in opt27_mn

    # SM8975 Slice-1 invariants (D1-B fg_todo + HANS RCU bridge, D1-C mode=3 + poll_idle,
    # D1-D HANS -9000/-9001/-200/-100, D3-A F2FS checkpoint UX inherit)
    sa_core = (REPO / "kernel-overlay/kernel/sched/marble_sa_core.c").read_text()
    obs_h = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/ipc/obs_internal.h").read_text()

    # D3-A: MSA_INH_IO=5 + F2FS checkpoint hooks
    assert "MSA_INH_IO = 5," in sa_h
    assert "MSA_INH_MAX = 6," in sa_h
    assert "#define MSA_INH_ANY_MASK\tGENMASK_ULL(23, 0)" in sa_h
    assert "marble_sa_try_inc_io_inherit(" in sa_h
    assert "register_trace_android_vh_f2fs_improve_priority(sa_f2fs_improve_priority, NULL)" in sal_c
    assert "register_trace_android_vh_f2fs_restore_priority(sa_f2fs_restore_priority, NULL)" in sal_c
    assert "unregister_trace_android_vh_f2fs_restore_priority(sa_f2fs_restore_priority, NULL)" in sal_c
    assert "unregister_trace_android_vh_f2fs_improve_priority(sa_f2fs_improve_priority, NULL)" in sal_c
    f2fs_imp = extract_func(sal_c, "static void sa_f2fs_improve_priority(")
    assert "if (!marble_sa_normal(p))" in f2fs_imp
    assert f2fs_imp.index("if (!marble_sa_normal(p))") < f2fs_imp.index("*skip = true;")
    assert "rt_task(current)" in f2fs_imp and "MSA_PRIO_MAX" in f2fs_imp
    assert "marble_sa_unset_inherit_ux(p, MSA_INH_IO);" in sal_c

    # D1-B: Binder fg_todo + built-in RCU bridge + HANS fg_todo scan
    assert "struct marble_binder_fg_ops {" in sa_h
    assert "marble_register_binder_fg_ops(" in sa_h
    assert "marble_unregister_binder_fg_ops(" in sa_h
    assert "marble_binder_fg_list_head(" in sa_h
    assert "EXPORT_SYMBOL_GPL(marble_register_binder_fg_ops);" in sa_core
    assert "EXPORT_SYMBOL_GPL(marble_unregister_binder_fg_ops);" in sa_core
    assert "EXPORT_SYMBOL_GPL(marble_binder_fg_list_head);" in sa_core
    for hook in (
        "android_vh_binder_preset",
        "android_vh_binder_list_add_work",
        "android_vh_binder_has_special_work_ilocked",
        "android_vh_binder_has_proc_work_ilocked",
        "android_vh_binder_select_special_worklist",
        "android_vh_binder_release_special_work",
        "android_vh_binder_free_proc",
        "android_vh_binder_special_task",
    ):
        assert f"register_trace_{hook}(" in bsched, f"Missing register for {hook}"
        assert f"unregister_trace_{hook}(" in bsched, f"Missing unregister for {hook}"
    assert "unsigned int obs_fg_list_enable;" in bsched
    preset = extract_func(bsched, "static void obs_vh_binder_preset(")
    assert "kzalloc(sizeof(*obp), GFP_NOWAIT)" in preset
    assert "GFP_KERNEL" not in preset and "if (!obp)" in preset
    assert preset.index("atomic_inc(&obs_obp_count)") < preset.index("smp_store_release(&proc->")
    hooks = extract_func(bsched, "static int obs_sched_register_hooks(")
    assert hooks.rindex("ret = register_trace_") == hooks.index("ret = register_trace_android_vh_binder_preset(")
    stop = extract_func(bsched, "void oplus_binder_sched_unregister_hooks(")
    drain = stop.index("obs_fg_splice_live_procs(true)")
    barrier = stop.index("tracepoint_synchronize_unregister()")
    wait = stop.index("wait_event(obs_obp_drained, !atomic_read(&obs_obp_count))")
    for hook in ("preset", "special_task"):
        assert stop.index("unregister_trace_android_vh_binder_" + hook + "(") < barrier < drain
    for hook in ("release_special_work", "free_proc"):
        assert drain < wait < stop.index("unregister_trace_android_vh_binder_" + hook + "(")
    release = extract_func(bsched, "static void obs_vh_binder_release_special_work(")
    assert release.index("list_splice_tail_init(") < release.index("*special_list = &proc->todo;") < release.index("obs_drop_obp(")
    assert "obs_drop_obp(proc, obp)" in extract_func(bsched, "static void obs_fg_splice_live_procs(")
    drop = extract_func(bsched, "static void obs_drop_obp(")
    assert drop.index("hash_del(") < drop.index("atomic_dec_and_test(&obs_obp_count)") < drop.index("wake_up_all(")
    assert "list_first_entry_or_null(&proc->todo," in bsched
    assert "list_first_entry(&proc->todo," not in bsched
    assert "list_splice_tail_init(&obp->fg_todo, &proc->todo);" in bsched
    assert "obs_wakeup_proc_ilocked(proc);" in bsched
    assert "marble_register_binder_fg_ops(&obs_binder_fg_ops)" in bsched
    assert "marble_unregister_binder_fg_ops(&obs_binder_fg_ops);" in bsched
    assert "obs_fg_list_set_enable(val);" in bsys
    # binder_sched.c must NEVER touch binder_transaction::android_oem_data1
    oem_refs = re.findall(r"\b(\w+)->android_oem_data1\b", bsched)
    assert oem_refs and set(oem_refs) <= {"proc", "w"}, f"Unexpected oem_data1 owners in binder_sched.c: {oem_refs}"
    # 0 B static percpu across all Slice-1 files
    for s1_txt, s1_name in (
        (sa_core, "marble_sa_core.c"),
        (sal_c, "sa_locking.c"),
        (sab, "sa_binder_async.c"),
        (hans_c, "oplus_hans.c"),
        (bsched, "binder_sched.c"),
        (bsys, "binder_sysfs.c"),
    ):
        assert "DEFINE_PER_CPU" not in s1_txt, f"Static DEFINE_PER_CPU forbidden in {s1_name}"

    # D1-C: ux_flag mode=3 multi-level async relay + poll_idle fallback
    assert "OBS_ASYNC_UX_MULTI_LEVEL = 3," in obs_h
    assert "OBS_ASYNC_UX_MAX = 4," in obs_h
    assert "#define OBS_BINDER_LOOPER_STATE_POLL\t0x20" in obs_h
    assert "#define MSA_BINDER_MULTI_RELAY\tBIT_ULL(58)" in sa_h
    assert "marble_sa_set_binder_ux_mode(" in sa_h
    assert "#define MBUX_MULTI_LEVEL\tBIT_ULL(5)" in sab
    assert "marble_sa_set_binder_multi_relay(" in sab
    assert "OBS_BINDER_LOOPER_STATE_POLL" in bsched
    assert "poll_nodes < OBS_CHECK_MAX_NODES" in bsched

    # D1-D + D1-B HANS invariants (0 hard dep on oplus_binder_strategy, -9000/-9001/-8000/-200/-100)
    assert "SKIP_TRANS_BINDER_REPLY\t\t(-9000)" in hans_c
    assert "UNSKIP_TRANS_BINDER_REPLY\t(-9001)" in hans_c
    assert "HANS_TRANS_BINDER_REPLY\t\t(-100)" in hans_c
    assert "HANS_TRANS_BINDER_TRANSACTION\t(-200)" in hans_c
    assert "marble_binder_fg_list_head(proc)" in hans_c
    assert '"FROZEN_TRANS_FG_PROC2"' in hans_c and '"FROZEN_TRANS_FG_PROC"' in hans_c
    assert "oplus_binder_strategy" not in hans_c and "obs_fg_" not in hans_c
    hans_chk = extract_func(hans_c, "static int hans_check(")
    neg_guard = hans_chk.index("if (req->target_uid < 0)")
    assert hans_chk.index("CHECK_KERN_SUPPORT_CGRPV2") < neg_guard
    assert hans_chk.index("SKIP_TRANS_BINDER_REPLY") < neg_guard
    assert hans_chk.index("UNSKIP_TRANS_BINDER_REPLY") < neg_guard
    assert "FROZEN_TRANS_FG_PROTECT" in hans_c and "FROZEN_TRANS_AUDIO_PROTECT" in hans_c
    assert "DEFINE_KFIFO(hans_events" in hans_c


def run_host_c_tests() -> None:
    sa_h = SA_H.read_text()
    sa_abi = SA_ABI_H.read_text()
    fbg_h = FBG_INTERNAL_H.read_text()
    fbg_c = FBG_FREQ_C.read_text()

    im_defs = "\n".join(re.findall(r"^#define MSA_(?:AUDIO|IM_[A-Z_]+)\s+BIT\(\d+\)$", sa_h, re.M))
    update_ux = extract_func(sa_abi, "static int msa_update_ux(")
    update_im = extract_func(sa_abi, "static int msa_update_im(")
    sam_c = (REPO / "kernel-overlay/kernel/sched/walt/oplus_bsp_sched_assist_main.c").read_text()
    msa_tok_fn = extract_func(sam_c, "static char *msa_token(")
    msa_parse_ux_app_fn = extract_func(sam_c, "static int msa_parse_ux_app(")
    apply_stune = extract_func(fbg_c, "int fbg_freq_apply_stune(")
    init_defaults = extract_func(fbg_c, "static void fbg_init_group_defaults(")
    eff_period = extract_func(fbg_c, "static u64 fbg_effective_period(")
    resolve_ed = extract_func(fbg_c, "static u64 fbg_resolve_ed_duration_ns(")
    ed_boost_u = extract_func(fbg_c, "static unsigned long fbg_ed_boost_util(")
    wake_ts_fn = extract_func(fbg_c, "static inline u64 fbg_task_wake_ts(")
    is_ed_fn = extract_func(fbg_c, "static bool fbg_is_ed_task(")
    gf_c = (REPO / "kernel-overlay/net/oplus_net/oplus_game_first.c").read_text()
    gf_claim_fn = extract_func(gf_c, "static bool oplus_game_first_claim_thread_report(")
    gf_prio_fn = extract_func(gf_c, "static inline u32 oplus_game_first_skb_prio(")
    memload_c = (REPO / "kernel-overlay/mm/oplus_mm_ext/oplus_bsp_memload_opt.c").read_text()
    mglru_inc_fn = extract_func(memload_c, "static inline bool oplus_mglru_inc_refs_lockless(")
    sal_c = (REPO / "kernel-overlay/kernel/sched/walt/sa_locking.c").read_text()
    sal_add_fn = extract_func(sal_c, "static inline void sa_inh_add_waiter(")
    sal_rem_fn = extract_func(sal_c, "static inline bool sa_inh_remove_waiter(")
    sal_oth_fn = extract_func(sal_c, "static inline bool sa_inh_has_other_waiter(")
    cb_c = (REPO / "kernel-overlay/kernel/sched/walt/cpufreq_bouncing.c").read_text()
    cb_struct = re.search(r"struct cb_cluster \{.*?\};", cb_c, re.S).group(0)
    cb_cid_fn = extract_func(cb_c, "static int cb_cluster_id(")
    cb_find_fn = extract_func(cb_c, "static unsigned int cb_find_idx(")
    cb_bypass_fn = extract_func(cb_c, "static inline bool cb_should_bypass(")
    cb_upd_fn = extract_func(cb_c, "static void marble_cb_update(")
    cb_cap_fn = extract_func(cb_c, "static unsigned int marble_cb_cap(")
    cb_game_fn = extract_func(cb_c, "static void marble_cb_game_bypass(")
    fgio_lines = [
        ln[1:] for ln in (REPO / "patches/kernel/marble-oplus-fgio-01-bio-bfq.patch").read_text().splitlines()
        if ln.startswith("+") and not ln.startswith("+++")
    ]
    fg_grp_fn = extract_func("\n".join(fgio_lines), "static bool marble_fg_group(")
    gpu_tz_lines = [
        ln[1:] for ln in (REPO / "patches/kernel/marble-gpu-adreno-tz-120hz-ramp.patch").read_text().splitlines()
        if ln.startswith("+") and not ln.startswith("+++")
    ]
    gpu_tz_added = "\n".join(gpu_tz_lines)
    gpu_cliff_fn = extract_func(gpu_tz_added, "static inline int marble_gpu_bus_cliff_level(")
    gpu_ramp_block = re.search(r"if \(raw_total > 0\) \{.*?\n\t\}\n", gpu_tz_added, re.S).group(0)
    bsched_c = BINDER_SCHED_C.read_text()
    obs_seq_before_fn = extract_func(bsched_c, "static inline bool obs_seq_before(")
    obs_fg_dec_fn = extract_func(bsched_c, "static bool obs_fg_select_decision(")
    msa_fair_fn = extract_func(sa_h, "static inline bool marble_sa_fair_alive(")
    msa_norm_fn = extract_func(sa_h, "static inline bool marble_sa_normal(")
    msa_inh_w_fn = extract_func(sa_h, "static inline u64 marble_sa_inherit_word(")
    msa_bf_get_fn = extract_func(sa_h, "static inline u8 marble_sa_binder_ux_flag(")
    msa_mr_get_fn = extract_func(sa_h, "static inline bool marble_sa_binder_multi_relay(")
    msa_mr_set_fn = extract_func(sa_h, "static inline void marble_sa_set_binder_multi_relay(")
    msa_mode_set_fn = extract_func(sa_h, "static inline void marble_sa_set_binder_ux_mode(")
    msa_io_inc_fn = extract_func(sa_h, "static inline bool marble_sa_try_inc_io_inherit(")
    hans_c_src = (REPO / "kernel-overlay/kernel/sched/walt/oplus_hans.c").read_text()
    hans_inc_fn = extract_func(hans_c_src, "static bool hans_incoming(")
    enum_boost = re.search(r"enum fbg_boost_type \{.*?\};", fbg_h, re.S).group(0)
    struct_stune = re.search(r"struct ofb_stune_data \{.*?\};", fbg_h, re.S).group(0)

    c_code = f"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

typedef uint32_t u32;
#define BIT(n) (1U << (n))
#define GENMASK(h, l) (((~0U) - (1U << (l)) + 1U) & (~0U >> (31 - (h))))
#define MSA_LIGHT BIT(0)
#define MSA_HEAVY BIT(1)
#define MSA_ANIMATOR BIT(2)
#define MSA_LISTPICK BIT(3)
#define MSA_TYPES GENMASK(3, 0)
#define MSA_PRIO GENMASK(31, 24)
#define MSA_PRIO_MAX 10U
#define MSA_SET BIT(7)
#define MSA_RESET BIT(8)
#define MSA_SET_PRIO BIT(9)
#define clamp(val, lo, hi) ((val) < (lo) ? (lo) : ((val) > (hi) ? (hi) : (val)))
#define raw_spin_lock_irqsave(l, f) do {{ (void)(l); (f) = 0; }} while (0)
#define raw_spin_unlock_irqrestore(l, f) do {{ (void)(l); (void)(f); }} while (0)

static char *host_strsep(char **stringp, const char *delim) {{
    char *s = *stringp, *p;
    if (!s) return NULL;
    p = strpbrk(s, delim);
    if (p) {{ *p = '\\0'; *stringp = p + 1; }} else {{ *stringp = NULL; }}
    return s;
}}
#define strsep host_strsep
static int kstrtoint(const char *s, unsigned int base, int *res) {{
    char *end = NULL;
    long v;
    if (!s || !*s) return -EINVAL;
    errno = 0;
    v = strtol(s, &end, (int)base);
    if (errno || end == s || *end != '\\0' || v < INT_MIN || v > INT_MAX) return -EINVAL;
    *res = (int)v;
    return 0;
}}

{im_defs}
{update_ux}
{update_im}
{msa_tok_fn}
{msa_parse_ux_app_fn}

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

typedef int64_t s64;
typedef uint8_t u8;
typedef int32_t s32;
typedef int pid_t;
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define likely(x) (x)
#define unlikely(x) (x)
#define max(a, b) ((a) > (b) ? (a) : (b))
#define __ffs(x) (__builtin_ctz(x))
#define BIT_ULL(n) (1ULL << (n))
#define GENMASK_ULL(h, l) (((~0ULL) - (1ULL << (l)) + 1ULL) & (~0ULL >> (63 - (h))))
#define SCHED_NORMAL 0
#define SCHED_FIFO 1
#define MAX_RT_PRIO 100
#define PF_EXITING 0x00000004U
#define PF_KTHREAD 0x00200000U
#define MSA_INH_IO 5U
#define MSA_INH_SHIFT(t) ((unsigned int)(t) * 4U)
#define MSA_INH_MASK(t) (0xFULL << MSA_INH_SHIFT(t))
#define MSA_INH_ANY_MASK GENMASK_ULL(23, 0)
#define MSA_INH_DEPTH_SHIFT 40U
#define MSA_INH_DEPTH_MASK GENMASK_ULL(43, 40)
#define MSA_INH_DEPTH_MAX 5U
#define MSA_INH_PRIO_SHIFT 44U
#define MSA_INH_PRIO_MASK GENMASK_ULL(47, 44)
#define MSA_BINDER_UX_SHIFT 56U
#define MSA_BINDER_UX_MASK GENMASK_ULL(57, 56)
#define MSA_BINDER_MULTI_RELAY BIT_ULL(58)
#define MSA_WALT_SA_MVP_MIN 4
#define MSA_WALT_SA_MVP_MAX 13
typedef struct {{ s64 counter; }} atomic64_t;
static inline s64 atomic64_read(const atomic64_t *v) {{ return v->counter; }}
static inline void atomic64_set(atomic64_t *v, s64 i) {{ v->counter = i; }}
static inline void atomic64_or(s64 i, atomic64_t *v) {{ v->counter |= i; }}
static inline void atomic64_andnot(s64 i, atomic64_t *v) {{ v->counter &= ~i; }}
static inline bool atomic64_try_cmpxchg(atomic64_t *v, s64 *oldp, s64 newv) {{
    if (v->counter == *oldp) {{ v->counter = newv; return true; }}
    *oldp = v->counter;
    return false;
}}
struct walt_task_struct {{ u64 last_wake_ts; u32 sa_im; atomic64_t sa_inherit_ux; int mvp_prio; }};
struct marble_p1_task_ext {{ u64 fbg_wake_ts; u32 fbg_state; }};
struct task_struct {{ struct walt_task_struct wts; struct marble_p1_task_ext ext; bool is_ux; unsigned int policy; int prio; unsigned int flags; }};
static inline struct walt_task_struct *marble_sa_wts(struct task_struct *p) {{ return &p->wts; }}
static inline struct marble_p1_task_ext *marble_p1_ext(struct task_struct *p) {{ return &p->ext; }}
static bool fbg_sysctl_enabled(void) {{ return true; }}
{wake_ts_fn}
{is_ed_fn}

#define HZ 250
#define GAME_REPORT_COOLDOWN_JIFFIES (HZ / 4)
static int s_report_lock;
static inline bool time_before(unsigned long a, unsigned long b) {{ return (long)(a - b) < 0; }}
{gf_claim_fn}

#define IPPROTO_UDP 17
#define IPPROTO_TCP 6
#define TC_PRIO_INTERACTIVE 6
#define TC_PRIO_CONTROL 7
#define GAME_SKB_PRIORITY TC_PRIO_INTERACTIVE
#define GAME_FAST_UDP_MAX_LEN 512U
struct sock {{ uint8_t sk_protocol; }};
struct sk_buff {{ unsigned int len; bool gso; }};
static inline bool skb_is_gso(const struct sk_buff *skb) {{ return skb->gso; }}
{gf_prio_fn}

#define CONFIG_LRU_GEN 1
#define PG_lru 0
#define PG_referenced 1
#define PG_workingset 2
#define PG_unevictable 3
#define LRU_REFS_PGOFF 4
#define LRU_REFS_MASK (3UL << LRU_REFS_PGOFF)
struct folio {{ unsigned long flags; }};
static inline bool folio_test_unevictable(const struct folio *f) {{ return !!(f->flags & BIT(PG_unevictable)); }}
static inline bool folio_test_referenced(const struct folio *f) {{ return !!(f->flags & BIT(PG_referenced)); }}
static inline void folio_set_referenced(struct folio *f) {{ f->flags |= BIT(PG_referenced); }}
static inline bool folio_test_workingset(const struct folio *f) {{ return !!(f->flags & BIT(PG_workingset)); }}
static inline void folio_set_workingset(struct folio *f) {{ f->flags |= BIT(PG_workingset); }}
static inline bool try_cmpxchg(unsigned long *ptr, unsigned long *oldp, unsigned long newv) {{
    if (*ptr == *oldp) {{ *ptr = newv; return true; }}
    *oldp = *ptr;
    return false;
}}
{mglru_inc_fn}

#define SA_INH_WAITERS 8
struct sa_inh_slot {{ const struct task_struct *waiters[SA_INH_WAITERS]; }};
{sal_add_fn}
{sal_rem_fn}
{sal_oth_fn}

#define CONFIG_MARBLE_SA_CORE 1
struct cgroup {{ int level; const char *nm; }};
static struct {{ int enabled; u32 scene; }} marble_sa = {{ .enabled = 1, .scene = 0 }};
static struct task_struct *current_mock;
#define current current_mock
static inline bool marble_sa_task_ux(struct task_struct *p) {{ return p->is_ux; }}
static inline bool marble_sa_current(const struct walt_task_struct *w) {{ (void)w; return true; }}
static int cgroup_name(struct cgroup *g, char *buf, size_t sz) {{
    size_t l = strlen(g->nm);
    if (l >= sz) return (int)l;
    memcpy(buf, g->nm, l + 1);
    return (int)l;
}}
{fg_grp_fn}

#define NSEC_PER_MSEC 1000000ULL
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(type, a, b) ((type)(a) < (type)(b) ? (type)(a) : (type)(b))
#define max_t(type, a, b) ((type)(a) > (type)(b) ? (type)(a) : (type)(b))
#define MSA_LAUNCH BIT(0)
#define MSA_SLIDE BIT(1)
#define MSA_ANIM_START BIT(3)
#define MSA_ANIM BIT(4)
#define MSA_INPUT BIT(5)
#define MSA_LAUNCHER_SI BIT(6)
#define MSA_SCENE_EXT BIT(8)
#define CB_MAX_CLUSTERS 3
#define CB_MAX_FREQS 48
#define CB_BYPASS_SCENES (MSA_LAUNCH | MSA_SLIDE | MSA_ANIM_START | MSA_ANIM | MSA_INPUT | MSA_LAUNCHER_SI | MSA_SCENE_EXT)
#define MARBLE_GPU_BUS_CLIFF_HZ 439000000UL
#define MARBLE_GPU_ANIM_SCENES (MSA_LAUNCH | MSA_SLIDE | MSA_ANIM_START | MSA_ANIM | MSA_LAUNCHER_SI | MSA_SCENE_EXT)
struct devfreq_dev_profile {{ int max_state; unsigned long *freq_table; }};
struct devfreq {{ struct devfreq_dev_profile *profile; }};
{gpu_cliff_fn}
static int marble_gpu_ramp_sim(struct devfreq *devfreq, int level, u64 raw_busy, u64 raw_total)
{{
    {gpu_ramp_block}
    return level;
}}
typedef int raw_spinlock_t;
typedef struct {{ int counter; }} atomic_t;
static inline int atomic_read(const atomic_t *v) {{ return v->counter; }}
static inline void atomic_set(atomic_t *v, int i) {{ v->counter = i; }}
#define pr_info_ratelimited(...) do {{}} while (0)
struct cpufreq_policy {{ unsigned int cpu; unsigned int cur; unsigned int min; }};
{cb_struct}
static struct cb_cluster cb_clusters[CB_MAX_CLUSTERS];
static bool cb_global_enable = true;
static bool cb_debug = false;
static atomic_t cb_free_ceiling = {{ 0 }};
static atomic_t cb_game_bypass = {{ 0 }};
static void cb_defer_debug_log(int cid, unsigned int idx, unsigned int freq)
{{
    (void)cid;
    (void)idx;
    (void)freq;
}}
{cb_cid_fn}
{cb_find_fn}
{cb_bypass_fn}
{cb_upd_fn}
{cb_cap_fn}
{cb_game_fn}

/* SM8975 Slice-1 production helpers (marble_sa.h, binder_sched.c, oplus_hans.c) */
{msa_fair_fn}
{msa_norm_fn}
{msa_inh_w_fn}
{msa_bf_get_fn}
{msa_mr_get_fn}
{msa_mr_set_fn}
{msa_mode_set_fn}
{msa_io_inc_fn}

#define OBS_MAX_CONTINUOUS_FG 3
{obs_seq_before_fn}
{obs_fg_dec_fn}

#define TF_ONE_WAY 0x01U
#define HANS_TRANS_BINDER_REPLY (-100)
#define HANS_TRANS_BINDER_TRANSACTION (-200)
#define HANS_STACK_TIMEOUT_MS (30 * 60 * 1000)
typedef int64_t ktime_t;
static inline ktime_t ktime_get(void) {{ return 1000000LL; }}
static inline int64_t ktime_ms_delta(ktime_t later, ktime_t earlier) {{ return (later - earlier) / 1000000LL; }}
static int hans_skip_trans_binder_reply = 0;
typedef struct {{ s32 val; }} kuid_t;
static inline s32 __kuid_val(kuid_t uid) {{ return uid.val; }}
#define spin_lock(l) do {{ (void)(l); }} while (0)
#define spin_unlock(l) do {{ (void)(l); }} while (0)
struct binder_thread {{ int dummy; }};
struct binder_transaction {{
    unsigned int flags;
    unsigned int need_reply;
    struct binder_thread *to_thread;
    ktime_t start_time;
    kuid_t sender_euid;
    int from_pid;
    int lock;
}};
struct hans_message {{
    s32 type, port, caller_uid, caller_pid, target_pid, target_uid, pkg_cmd, code;
    char rpc_name[140];
    s32 persistent;
}};
{hans_inc_fn}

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
    assert(msa_update_im(0, 18, true, &next) == 0 && next == MSA_IM_RENDER_THREAD);
    assert(msa_update_im(next, 82, true, &next) == 0 && next == 0);
    assert(msa_update_im(0, 19, true, &next) == 0 && next == MSA_IM_GC_DAEMON);
    assert(msa_update_im(next, 83, true, &next) == 0 && next == 0);
    assert(msa_update_im(0, 19, false, &next) == 0 && next == MSA_IM_GC_DAEMON);
    assert(msa_update_im(0, 6, true, &next) == 0 && next == MSA_AUDIO);
    assert(msa_update_im(0, 0, false, &next) == -EOPNOTSUPP);
    assert(msa_update_im(0, 20, false, &next) == -EOPNOTSUPP);
    assert(msa_update_im(0, 2, false, &next) == -EOPNOTSUPP);
    assert(msa_update_im(0, 9, false, &next) == -EOPNOTSUPP);

    /* ColorOS 17 ART gc_priority_optimize: ux_task_app parser & MSA_SET/MSA_RESET ABI */
    {{
        int pid = 0, tid = 0, val = 0;
        char b1[] = "p 2546 2806 136";
        assert(msa_parse_ux_app(b1, 99, 100, &pid, &tid, &val) == 0 && pid == 2546 && tid == 2806 && val == 136);
        char b2[] = "p 2546 2806 256";
        assert(msa_parse_ux_app(b2, 99, 100, &pid, &tid, &val) == 0 && pid == 2546 && tid == 2806 && val == 256);
        char b3[] = "p 2806 136";
        assert(msa_parse_ux_app(b3, 2546, 2546, &pid, &tid, &val) == 0 && pid == 2546 && tid == 2806 && val == 136);
        char b4[] = "2546 2806 136";
        assert(msa_parse_ux_app(b4, 99, 100, &pid, &tid, &val) == 0 && pid == 2546 && tid == 2806 && val == 136);
        char b5[] = "136";
        assert(msa_parse_ux_app(b5, 2546, 2806, &pid, &tid, &val) == 0 && pid == 2546 && tid == 2806 && val == 136);
        char bad1[] = "p 2546 2806 136 999";
        char bad2[] = "p 2546";
        char bad3[] = "2546 2806";
        char bad4[] = "x 2546 2806 136";
        char bad5[] = "";
        assert(msa_parse_ux_app(bad1, 1, 1, &pid, &tid, &val) == -EINVAL);
        assert(msa_parse_ux_app(bad2, 1, 1, &pid, &tid, &val) == -EINVAL);
        assert(msa_parse_ux_app(bad3, 1, 1, &pid, &tid, &val) == -EINVAL);
        assert(msa_parse_ux_app(bad4, 1, 1, &pid, &tid, &val) == -EINVAL);
        assert(msa_parse_ux_app(bad5, 1, 1, &pid, &tid, &val) == -EINVAL);

        u32 ux = 0;
        /* ART ScopedRaiseThreadPriority enter (0x88 = MSA_SET|MSA_LISTPICK) and exit (0x100 = MSA_RESET) */
        assert(msa_update_ux(0, 0x88, true, &ux) == 0 && ux == MSA_LISTPICK);
        assert(msa_update_ux(ux, 0x100, true, &ux) == 0 && ux == 0);
        assert(msa_update_ux(0, 0x100, true, &ux) == 0 && ux == 0);
        /* Mutual exclusion of MSA_SET | MSA_RESET */
        assert(msa_update_ux(0, MSA_SET | MSA_RESET, true, &ux) == -EINVAL);
        /* Legacy ux_task text path still rejects MSA_RESET and preserves MSA_ANIMATOR on 0 */
        assert(msa_update_ux(0, 0x100, false, &ux) == -EINVAL);
        assert(msa_update_ux(MSA_ANIMATOR | MSA_LIGHT, 0, false, &ux) == 0 && ux == MSA_ANIMATOR);
        assert(msa_update_ux(MSA_ANIMATOR | MSA_LIGHT, 0, true, &ux) == 0 && ux == 0);
    }}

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

    /* OptFix19 Test 1: fbg_is_ed_task refreshes per-wakeup in sched_clock() domain */
    fbg_init_group_defaults(id);
    fbg_rt[id].period = 16666667ULL;
    struct task_struct ed_tsk = {{
        .wts = {{ .last_wake_ts = 100000000ULL }},
        .ext = {{ .fbg_wake_ts = 120000000ULL, .fbg_state = BIT(id) }},
    }};
    /* Pre-vote wake_ts is clamped up to vote_start (120ms): 125ms -> 5ms (<6ms) => false; 127ms -> 7ms => true */
    assert(!fbg_is_ed_task(&ed_tsk, 125000000ULL));
    assert(fbg_is_ed_task(&ed_tsk, 127000000ULL));
    /* Many frames later (500ms), WALT updates wts.last_wake_ts on wakeup so ED still triggers instead of timing out! */
    ed_tsk.wts.last_wake_ts = 500000000ULL;
    assert(!fbg_is_ed_task(&ed_tsk, 504000000ULL));
    assert(fbg_is_ed_task(&ed_tsk, 507000000ULL));
    assert(!fbg_is_ed_task(&ed_tsk, 521000000ULL));

    /* OptFix19 Test 2: oplus_game_first independent RX & TX reporting + cooldown re-report */
    atomic64_t rx_k = {{0}}, tx_k = {{0}};
    unsigned long rx_j = 0, tx_j = 0;
    assert(oplus_game_first_claim_thread_report(&tx_k, &tx_j, 2000, 2005, 1000UL));
    /* TX firing first must NOT suppress RX UDP thread report! */
    assert(oplus_game_first_claim_thread_report(&rx_k, &rx_j, 2000, 2009, 1000UL));
    /* Same TID does not re-report; rapid TID flip inside cooldown is suppressed; respawn after cooldown re-reports */
    assert(!oplus_game_first_claim_thread_report(&rx_k, &rx_j, 2000, 2009, 1500UL));
    assert(!oplus_game_first_claim_thread_report(&rx_k, &rx_j, 2000, 2012, 1010UL));
    assert(oplus_game_first_claim_thread_report(&rx_k, &rx_j, 2000, 2012, 1000UL + GAME_REPORT_COOLDOWN_JIFFIES));

    /* OptFix19 Test 3: sa_locking 8-slot waiter identity caps gracefully without overflow leak */
    struct sa_inh_slot slot = {{0}};
    struct task_struct ux1 = {{0}}, ux2 = {{0}}, ux3 = {{0}}, ux4 = {{0}},
                       ux5 = {{0}}, ux6 = {{0}}, ux7 = {{0}}, ux8 = {{0}},
                       ux9 = {{0}}, bg = {{0}};
    bool still = false;
    sa_inh_add_waiter(&slot, &ux1);
    sa_inh_add_waiter(&slot, &ux2);
    sa_inh_add_waiter(&slot, &ux3);
    sa_inh_add_waiter(&slot, &ux4);
    sa_inh_add_waiter(&slot, &ux5);
    sa_inh_add_waiter(&slot, &ux6);
    sa_inh_add_waiter(&slot, &ux7);
    sa_inh_add_waiter(&slot, &ux8);
    sa_inh_add_waiter(&slot, &ux9);
    assert(!sa_inh_remove_waiter(&slot, &bg, &still) && still);
    assert(sa_inh_remove_waiter(&slot, &ux1, &still) && still);
    assert(sa_inh_remove_waiter(&slot, &ux2, &still) && still);
    assert(sa_inh_remove_waiter(&slot, &ux3, &still) && still);
    assert(sa_inh_remove_waiter(&slot, &ux4, &still) && still);
    assert(sa_inh_remove_waiter(&slot, &ux5, &still) && still);
    assert(sa_inh_remove_waiter(&slot, &ux6, &still) && still);
    assert(sa_inh_remove_waiter(&slot, &ux7, &still) && still);
    assert(!sa_inh_remove_waiter(&slot, &bg, &still) && still);
    assert(sa_inh_remove_waiter(&slot, &ux8, &still) && !still);
    /* Pass-3 handoff / spinner-steal waiter retention checks */
    sa_inh_add_waiter(&slot, &ux1);
    assert(!sa_inh_has_other_waiter(&slot, &ux1));
    assert(sa_inh_has_other_waiter(&slot, &bg));
    sa_inh_add_waiter(&slot, &ux2);
    assert(sa_inh_has_other_waiter(&slot, &ux1));

    /* OptFix19 Test 4: marble_fg_group allows SF/RenderEngine/UX in root, /system & /systemui blkcg while blocking non-UX */
    struct cgroup cg_root = {{ .level = 0, .nm = "/" }};
    struct cgroup cg_sys = {{ .level = 1, .nm = "system" }};
    struct cgroup cg_sysui = {{ .level = 1, .nm = "systemui" }};
    struct cgroup cg_bg = {{ .level = 1, .nm = "background" }};
    struct task_struct sf_tsk = {{ .wts = {{ .sa_im = MSA_IM_SF }}, .is_ux = false }};
    struct task_struct bg_tsk = {{ .wts = {{ .sa_im = 0 }}, .is_ux = false }};
    current_mock = &sf_tsk;
    assert(marble_fg_group(&cg_sys, false) && marble_fg_group(&cg_sys, true));
    assert(marble_fg_group(&cg_sysui, false) && marble_fg_group(&cg_sysui, true));
    assert(!marble_fg_group(&cg_bg, false));
    assert(marble_fg_group(&cg_root, false) && marble_fg_group(&cg_root, true));
    current_mock = &bg_tsk;
    assert(!marble_fg_group(&cg_sys, false) && !marble_fg_group(&cg_sys, true));
    assert(marble_fg_group(&cg_root, false) && !marble_fg_group(&cg_root, true));

    /* OptFix19 Test 5: sch_fq priority classification for small interactive UDP vs bulk/TCP */
    struct sock udp_sk = {{ .sk_protocol = IPPROTO_UDP }};
    struct sock tcp_sk = {{ .sk_protocol = IPPROTO_TCP }};
    struct sk_buff fast_udp = {{ .len = 180, .gso = false }};
    struct sk_buff bulk_udp = {{ .len = 1200, .gso = false }};
    struct sk_buff gso_udp = {{ .len = 256, .gso = true }};
    assert(oplus_game_first_skb_prio(&udp_sk, &fast_udp) == TC_PRIO_CONTROL);
    assert(oplus_game_first_skb_prio(&udp_sk, &bulk_udp) == GAME_SKB_PRIORITY);
    assert(oplus_game_first_skb_prio(&udp_sk, &gso_udp) == GAME_SKB_PRIORITY);
    assert(oplus_game_first_skb_prio(&tcp_sk, &fast_udp) == GAME_SKB_PRIORITY);

    /* OptFix19 Test 6: lockless MGLRU ref-tier promotion progression, !PG_lru skip & saturation */
    struct folio mf_iso = {{ .flags = 0 }};
    assert(!oplus_mglru_inc_refs_lockless(&mf_iso) && mf_iso.flags == 0);
    struct folio mf = {{ .flags = BIT(PG_lru) }};
    assert(oplus_mglru_inc_refs_lockless(&mf));
    assert(folio_test_referenced(&mf) && !folio_test_workingset(&mf));
    assert(oplus_mglru_inc_refs_lockless(&mf));
    assert(folio_test_workingset(&mf) && ((mf.flags & LRU_REFS_MASK) == 0));
    int bumps = 0;
    for (int r = 0; r < 8; r++)
        if (oplus_mglru_inc_refs_lockless(&mf))
            bumps++;
    assert(bumps == 3 && !oplus_mglru_inc_refs_lockless(&mf));
    assert((mf.flags & LRU_REFS_MASK) == LRU_REFS_MASK);

    /* FullReviewFix22 Test 7: ARM64 unsigned-char AFS -1 sentinel + multi-bit scene max */
    {{
        unsigned char raw_neg1 = (unsigned char)0xff;
        unsigned char raw_lvl3 = (unsigned char)3;
        int enh_neg1 = (int)(int8_t)raw_neg1;
        int enh_lvl3 = (int)(int8_t)raw_lvl3;
        assert(enh_neg1 == -1 && !(enh_neg1 > 0));
        assert(enh_lvl3 == 3 && clamp(enh_lvl3 * 5, 0, 25) == 15);
    }}
    /* FullReviewFix22 Test 8: game_rt_task remaining-slot heavy quota at k=1..4 */
    {{
        /* With RenderThread taking slot 1 (boosted_nr=1): k=2 -> heavy_target=2 (1 RHI worker!) */
        unsigned int b1 = 1;
        assert((b1 + ((2U - b1) + 1U) / 2U) == 2U);
        assert((b1 + ((3U - b1) + 1U) / 2U) == 2U); /* slot2=heavy, slot3=wake */
        assert((b1 + ((4U - b1) + 1U) / 2U) == 3U); /* slot2..3=heavy, slot4=wake */
    }}
    /* Crash/Launch Fix Test 9: cpufreq_bouncing no self-lock + interactive bypass + policy->min floor */
    {{
        struct cb_cluster *c = &cb_clusters[1];
        memset(c, 0, sizeof(*c));
        c->enable = true;
        c->bound = true;
        c->nr_freqs = 4;
        c->freqs[0] = 1000000;
        c->freqs[1] = 1766400; /* min_limit_idx = 1 */
        c->freqs[2] = 2100000;
        c->freqs[3] = 2496000;
        c->min_limit_idx = 1;
        c->limit_idx = 3;
        c->limit_thres_ns = 50ULL * NSEC_PER_MSEC;
        c->down_limit_ns = 50ULL * NSEC_PER_MSEC;
        c->up_limit_ns = 50ULL * NSEC_PER_MSEC;
        c->down_speed = 1;
        c->up_speed = 1;

        struct cpufreq_policy pol = {{ .cpu = 4, .cur = 2496000, .min = 633600 }};
        u64 t = 1000ULL * NSEC_PER_MSEC;
        marble_cb_update(&pol, t);
        /* Sustained max-freq burst steps ceiling down to min_limit_idx = 1 */
        for (int s = 0; s < 12; s++) {{
            t += 20ULL * NSEC_PER_MSEC;
            marble_cb_update(&pol, t);
        }}
        assert(c->limit_idx == 1);
        assert(marble_cb_cap(&pol, 2496000) == 1766400);

        /* Interactive gesture/launch scenes & policy->min boost bypass immediately in cb_cap! */
        marble_sa.scene = MSA_LAUNCHER_SI;
        assert(marble_cb_cap(&pol, 2496000) == 2496000);
        marble_sa.scene = MSA_SLIDE;
        assert(marble_cb_cap(&pol, 2496000) == 2496000);
        marble_sa.scene = MSA_SCENE_EXT;
        assert(marble_cb_cap(&pol, 2496000) == 2496000);
        marble_sa.scene = 0;
        pol.min = 1766400;
        assert(marble_cb_cap(&pol, 2496000) == 2496000);
        pol.min = 1900000;
        c->limit_idx = 1;
        assert(marble_cb_cap(&pol, 2496000) == 2496000);
        pol.min = 633600;

        /* Running clamped AT min_limit_idx (1766400) MUST decay acc_ns and recover, NOT self-lock! */
        pol.cur = 1766400;
        for (int s = 0; s < 20; s++) {{
            t += 20ULL * NSEC_PER_MSEC;
            marble_cb_update(&pol, t);
        }}
        assert(c->limit_idx == 3);
        assert(marble_cb_cap(&pol, 2496000) == 2496000);

        /* Active game bypass immediately lifts clamp and stays uncapped under sustained max load */
        pol.cur = 2496000;
        for (int s = 0; s < 12; s++) {{
            t += 20ULL * NSEC_PER_MSEC;
            marble_cb_update(&pol, t);
        }}
        assert(c->limit_idx == 1);
        assert(marble_cb_cap(&pol, 2496000) == 1766400);
        marble_cb_game_bypass(true);
        assert(c->limit_idx == 3 && c->acc_ns == 0);
        assert(marble_cb_cap(&pol, 2496000) == 2496000);
        for (int s = 0; s < 20; s++) {{
            t += 20ULL * NSEC_PER_MSEC;
            marble_cb_update(&pol, t);
        }}
        assert(c->limit_idx == 3 && marble_cb_cap(&pol, 2496000) == 2496000);
        marble_cb_game_bypass(false);
        for (int s = 0; s < 12; s++) {{
            t += 20ULL * NSEC_PER_MSEC;
            marble_cb_update(&pol, t);
        }}
        assert(c->limit_idx == 1 && marble_cb_cap(&pol, 2496000) == 1766400);
    }}
    /* SM8975 Slice-1 Test 10: D3-A F2FS checkpoint kthread MSA_INH_IO refcount & marble_sa_normal */
    {{
        struct task_struct kworker = {{ .policy = SCHED_NORMAL, .prio = 120, .flags = PF_KTHREAD, .wts = {{ .mvp_prio = -1 }} }};
        struct task_struct ckpt = {{ .policy = SCHED_NORMAL, .prio = 112, .flags = PF_KTHREAD, .wts = {{ .mvp_prio = -1 }} }};
        struct task_struct rt_ckpt = {{ .policy = SCHED_FIFO, .prio = 50, .flags = PF_KTHREAD, .wts = {{ .mvp_prio = -1 }} }};
        struct task_struct exiting = {{ .policy = SCHED_NORMAL, .prio = 120, .flags = PF_EXITING, .wts = {{ .mvp_prio = -1 }} }};
        assert(!marble_sa_normal(&kworker));
        assert(!marble_sa_normal(&ckpt));
        assert(!marble_sa_try_inc_io_inherit(&rt_ckpt, 10, 0));
        assert(!marble_sa_try_inc_io_inherit(&exiting, 10, 0));
        assert(!marble_sa_try_inc_io_inherit(&ckpt, 10, MSA_INH_DEPTH_MAX));
        /* 15 concurrent UX waiters succeed (1:1 refcount); 16th fails without setting *skip! */
        for (int w = 1; w <= 15; w++) {{
            assert(marble_sa_try_inc_io_inherit(&ckpt, 10, 0));
            u64 word = marble_sa_inherit_word(&ckpt);
            assert(((word & MSA_INH_MASK(MSA_INH_IO)) >> MSA_INH_SHIFT(MSA_INH_IO)) == (u64)w);
            assert(marble_sa_normal(&ckpt));
        }}
        assert(!marble_sa_try_inc_io_inherit(&ckpt, 10, 0));
        assert(((marble_sa_inherit_word(&ckpt) & MSA_INH_MASK(MSA_INH_IO)) >> MSA_INH_SHIFT(MSA_INH_IO)) == 15ULL);
        /* Simulate MVP active during unset -> refresh deactivation -> back to non-normal kthread */
        ckpt.wts.mvp_prio = 13;
        atomic64_set(&ckpt.wts.sa_inherit_ux, 0);
        assert(marble_sa_normal(&ckpt));
        ckpt.wts.mvp_prio = -1;
        assert(!marble_sa_normal(&ckpt));
    }}
    /* SM8975 Slice-1 Test 11: D1-C ux_flag mode=3 preservation & MSA_BINDER_MULTI_RELAY isolation */
    {{
        struct task_struct app = {{ .policy = SCHED_NORMAL, .prio = 120, .wts = {{ .mvp_prio = -1 }} }};
        assert(marble_sa_try_inc_io_inherit(&app, 6, 0));
        marble_sa_set_binder_ux_mode(&app, 3);
        assert(marble_sa_binder_ux_flag(&app) == 3);
        marble_sa_set_binder_multi_relay(&app, true);
        assert(marble_sa_binder_multi_relay(&app));
        assert(marble_sa_binder_ux_flag(&app) == 3);
        marble_sa_set_binder_multi_relay(&app, false);
        assert(!marble_sa_binder_multi_relay(&app));
        assert(marble_sa_binder_ux_flag(&app) == 3);
        assert(((marble_sa_inherit_word(&app) & MSA_INH_MASK(MSA_INH_IO)) >> MSA_INH_SHIFT(MSA_INH_IO)) == 1ULL);
        marble_sa_set_binder_ux_mode(&app, 9);
        assert(marble_sa_binder_ux_flag(&app) == 3);
        marble_sa_set_binder_ux_mode(&app, 0);
        assert(marble_sa_binder_ux_flag(&app) == 0);
    }}
    /* SM8975 Slice-1 Test 12: D1-B fg_todo selection fairness, empty proc->todo safety & wrap-safe seq */
    {{
        int cont = 0;
        /* Empty proc->todo always picks fg_todo without consuming continuous_fg */
        assert(obs_fg_select_decision(true, 10, 0, false, false, false, false, &cont));
        assert(cont == 0);
        /* Up to OBS_MAX_CONTINUOUS_FG (3) consecutive FG picks ahead of older normal proc->todo */
        assert(obs_fg_select_decision(false, 20, 10, true, false, false, false, &cont) && cont == 1);
        assert(obs_fg_select_decision(false, 21, 10, true, false, false, false, &cont) && cont == 2);
        assert(obs_fg_select_decision(false, 22, 10, true, false, false, false, &cont) && cont == 3);
        /* 4th pick yields to older proc->todo and resets continuous_fg */
        assert(!obs_fg_select_decision(false, 23, 10, true, false, false, false, &cont) && cont == 0);
        /* At cap=3, newer proc->todo still yields to older fg_todo */
        cont = 3;
        assert(obs_fg_select_decision(false, 5, 10, true, false, false, false, &cont) && cont == 4);
        /* Older UX/RT txn on proc->todo preempts fg_todo immediately */
        cont = 0;
        assert(!obs_fg_select_decision(false, 20, 10, true, false, true, false, &cont) && cont == 0);
        /* fg_list_async_first=true lets older async proc->todo go first; false keeps fg_todo */
        assert(obs_fg_select_decision(false, 20, 10, true, true, false, false, &cont) && cont == 1);
        assert(!obs_fg_select_decision(false, 20, 10, true, true, false, true, &cont) && cont == 0);
        /* Wrap-safe seq comparison */
        assert(obs_seq_before(UINT64_MAX, 1ULL));
        assert(!obs_seq_before(1ULL, UINT64_MAX));
    }}
    /* SM8975 Slice-1 Test 13: D1-D HANS need_reply (-200/-100) and SKIP_TRANS_BINDER_REPLY filtering */
    {{
        struct binder_transaction req_t = {{ .flags = 0, .need_reply = 1, .sender_euid = {{ 1000 }}, .from_pid = 500 }};
        struct binder_transaction rep_t = {{ .flags = 0, .need_reply = 0, .sender_euid = {{ 1000 }}, .from_pid = 500 }};
        struct binder_transaction oneway_t = {{ .flags = TF_ONE_WAY, .need_reply = 0, .sender_euid = {{ 1000 }}, .from_pid = 500 }};
        struct hans_message msg = {{ .target_uid = 10234, .code = 1 }};
        hans_skip_trans_binder_reply = 0;
        assert(!hans_incoming(&oneway_t, NULL, &msg, true, 900) && msg.code == 1);
        assert(hans_incoming(&req_t, NULL, &msg, true, 900) && msg.code == HANS_TRANS_BINDER_TRANSACTION);
        assert(hans_incoming(&rep_t, NULL, &msg, true, 900) && msg.code == HANS_TRANS_BINDER_REPLY);
        /* With SKIP_TRANS_BINDER_REPLY=1, reply-only txns are skipped while real sync txns still report -200 */
        hans_skip_trans_binder_reply = 1;
        msg.code = 1;
        assert(!hans_incoming(&rep_t, NULL, &msg, true, 900) && msg.code == 1);
        assert(hans_incoming(&req_t, NULL, &msg, true, 900) && msg.code == HANS_TRANS_BINDER_TRANSACTION);
        /* Self-UID detail filter rejects before mutating code */
        msg.target_uid = 1000;
        msg.code = 1;
        assert(!hans_incoming(&req_t, NULL, &msg, true, 900) && msg.code == 1);
    }}
    /* Marble 120Hz GPU Adreno TZ bus-cliff fast-ramp checks */
    {{
        unsigned long marble_gpu_tbl[] = {{
            580000000UL, 515000000UL, 439000000UL, 364000000UL,
            324000000UL, 285000000UL, 220000000UL,
        }};
        struct devfreq_dev_profile prof = {{ .max_state = 7, .freq_table = marble_gpu_tbl }};
        struct devfreq df = {{ .profile = &prof }};
        assert(marble_gpu_bus_cliff_level(&df) == 2);

        unsigned long low_tbl[] = {{ 364000000UL, 220000000UL }};
        struct devfreq_dev_profile low_prof = {{ .max_state = 2, .freq_table = low_tbl }};
        struct devfreq low_df = {{ .profile = &low_prof }};
        assert(marble_gpu_bus_cliff_level(&low_df) == -1);
        assert(marble_gpu_ramp_sim(&low_df, 1, 9000, 10000) == 1);

        /* Idle / slumber (raw_total == 0) and low-load stay strictly at 220 MHz (level 6) */
        marble_sa.enabled = 1;
        marble_sa.scene = 0;
        assert(marble_gpu_ramp_sim(&df, 6, 0, 0) == 6);
        assert(marble_gpu_ramp_sim(&df, 6, 4900, 10000) == 6);
        /* Non-anim sustained >=50% busy jumps to 439 MHz cliff (level 2), >=75% at cliff jumps to 515 MHz (level 1) */
        assert(marble_gpu_ramp_sim(&df, 3, 5000, 10000) == 2);
        assert(marble_gpu_ramp_sim(&df, 2, 7400, 10000) == 2);
        assert(marble_gpu_ramp_sim(&df, 2, 7500, 10000) == 1);
        /* Active animation scene (including MSA_SCENE_EXT): <20% stays idle, >=20% jumps to 439 MHz, >=60% at cliff jumps to 515 MHz */
        marble_sa.scene = MSA_SCENE_EXT;
        assert(marble_gpu_ramp_sim(&df, 6, 1900, 10000) == 6);
        assert(marble_gpu_ramp_sim(&df, 6, 2000, 10000) == 2);
        assert(marble_gpu_ramp_sim(&df, 2, 5900, 10000) == 2);
        assert(marble_gpu_ramp_sim(&df, 2, 6000, 10000) == 1);
        /* Already above cliff (580 MHz = level 0) is never pulled down */
        assert(marble_gpu_ramp_sim(&df, 0, 1000, 10000) == 0);
        marble_sa.scene = 0;
    }}
    puts("PASS: sched_assist IM_FLAG, binder ux_flag ABI, frame_boost 2-tier ED, stune sentinels, KGSL, vetted Opt18, OptFix19, FullReviewFix22, kcomp/cb/ra & SM8975 Slice-1 checks");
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
