#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run fault-injection tests against C from a prepared Marble src/ + modules/ tree.

Hardware, work queues and locks are stubs. Races are injected at specific API
boundaries; these tests do not replace suspend/resume or real-device testing.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


PREAMBLE = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
typedef unsigned int u32;
#define atomic_read(x) (*(x))
#define mutex_lock(x)
#define mutex_unlock(x)
#define pr_err(...)
#define pr_info(...)
#define dev_dbg(...)
#define dev_err(...)
#define unlikely(x) (x)
"""


def function(source, name):
    match = re.search(r"^\w[\w *]*\b" + name + r"\([^;{}]*\)\n\{", source, re.M)
    assert match, f"missing function definition: {name}"
    return source[match.start():source.index("\n}", match.end()) + 2] + "\n"


def check(folder, case, source, names, harness, extra=""):
    functions = "\n".join(function(source, name) for name in names)
    body = PREAMBLE + extra + harness.replace("@functions@", functions)
    exe = folder / case
    subprocess.run([os.getenv("HOSTCC", "cc"), "-std=gnu11", "-O2", "-Werror",
                    "-x", "c", "-", "-o", exe], input=body, text=True, check=True,
                   env={**os.environ, "TMPDIR": str(folder)})
    subprocess.run([exe], cwd=folder, check=True)
    print(f"PASS: {case} ({', '.join(names)})")


BINDER = r"""
#include <stdlib.h>
typedef uint64_t u64;
struct mutex { int unused; } procs_lock, *obs_binder_procs_lock;
struct list_head { int count; };
struct binder_proc { u64 android_oem_data1; struct list_head todo; } proc;
struct hlist_head { struct binder_proc *first; } procs, *obs_binder_procs;
struct obs_binder_proc {
    struct list_head fg_todo;
    struct binder_proc *proc;
    int fg_count, continuous_fg, fg_inited;
};
static int locked, obs_obp_count, wakes, drains, fail;
#define GFP_NOWAIT 1
#define kzalloc(n,flags) (fail ? NULL : calloc(1, n))
#define kfree(p) free(p)
#define spin_lock(x) assert(!locked++)
#define spin_unlock(x) assert(locked-- == 1)
#define spin_lock_irqsave(...)
#define spin_unlock_irqrestore(...)
#define smp_load_acquire(x) (*(x))
#define smp_store_release(x,v) (*(x) = (v))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,v) ((x) = (v))
#define atomic_inc(x) (++*(x))
#define atomic_dec_and_test(x) (--*(x) == 0)
#define INIT_LIST_HEAD(l) ((l)->count = 0)
#define list_empty(l) (!(l)->count)
#define WARN_ON_ONCE(x) assert(!(x))
#define hash_add(...)
#define hash_del(...)
#define hlist_for_each_entry(p,h,n) for (p = (h)->first; p; p = NULL)
#define obs_lookup_obp_tracked(p) ((struct obs_binder_proc *)(uintptr_t)(p)->android_oem_data1)
#define obs_wakeup_proc_ilocked(p) (++wakes)
#define wake_up_all(x) (++drains)
static void list_splice_tail_init(struct list_head *src, struct list_head *dst)
{
    assert(locked);
    dst->count += src->count;
    src->count = 0;
}
@functions@
int main(void)
{
    struct list_head *special = NULL;
    fail = 1;
    obs_vh_binder_preset(NULL, &procs, &procs_lock, &proc);
    assert(!proc.android_oem_data1 && !obs_obp_count);
    fail = 0;
    for (int unlinked = 0; unlinked < 2; unlinked++) {
        wakes = drains = proc.todo.count = 0;
        procs.first = &proc;
        obs_vh_binder_preset(NULL, &procs, &procs_lock, &proc);
        assert(obs_obp_count == 1);
        obs_lookup_obp_tracked(&proc)->fg_todo.count = 3;
        if (unlinked) procs.first = NULL;
        obs_fg_splice_live_procs(true);
        assert(obs_obp_count == unlinked && wakes == !unlinked);
        obs_vh_binder_release_special_work(NULL, &proc, &special);
        assert(special == (unlinked ? &proc.todo : NULL));
        obs_vh_binder_free_proc(NULL, &proc);
        assert(proc.todo.count == 3 && !proc.android_oem_data1);
        assert(!locked && !obs_obp_count && drains == 1);
    }
}
"""

MHI = r"""
enum mhi_pm_state { MHI_PM_DISABLE, MHI_PM_M0, MHI_PM_M3_ENTER, MHI_PM_M3,
                    MHI_PM_SYS_ERR_DETECT, MHI_PM_SHUTDOWN_PROCESS };
struct device { int unused; };
struct mhi_device { struct device dev; } device;
struct mhi_chan { int mhi_dev; } channel = {1};
struct mhi_controller {
    struct mhi_device *mhi_dev;
    enum mhi_pm_state pm_state;
    int dev_wake, pending_pkts;
    void (*wake_get)(struct mhi_controller *, bool);
    void (*wake_put)(struct mhi_controller *, bool);
};
static void noop(struct mhi_controller *ctrl, bool force) {}
static int locked, recoveries, notifications;
static enum mhi_pm_state at_timeout;
#define MHI_PM_IN_ERROR_STATE(s) ((s) >= MHI_PM_SYS_ERR_DETECT)
#define MHI_ERR(...)
#define MHI_VERB(...)
#define read_lock_bh(x)
#define read_unlock_bh(x)
#define write_lock_irq(x) assert(!locked++)
#define write_unlock_irq(x) assert(locked-- == 1)
#define mhi_set_mhi_state(...)
#define mhi_debug_reg_dump(x)
#define mhi_flush_events(x)
#define mhi_force_reg_write(x)
#define list_for_each_entry_safe(it, ...) for (it = &channel; it; it = NULL)
#define mhi_notify(...) notifications++
#define wait_event_timeout(...) (mhi_cntrl->pm_state == MHI_PM_M0 ? 1 : \
                                  (mhi_cntrl->pm_state = at_timeout, 0))
static enum mhi_pm_state mhi_tryset_pm_state(struct mhi_controller *c, enum mhi_pm_state next)
{
    assert(locked);
    assert((c->pm_state == MHI_PM_M0 && next == MHI_PM_M3_ENTER) ||
           (c->pm_state == MHI_PM_M3_ENTER && next == MHI_PM_SYS_ERR_DETECT));
    return c->pm_state = next;
}
static void mhi_pm_sys_err_handler(struct mhi_controller *c)
{
    assert(!locked && c->pm_state == MHI_PM_SYS_ERR_DETECT);
    recoveries++;
}
@functions@
int main(void)
{
    for (at_timeout = MHI_PM_M3_ENTER; at_timeout <= MHI_PM_SHUTDOWN_PROCESS; at_timeout++) {
        struct mhi_controller c = { &device, MHI_PM_M0, 0, 0, noop, noop };
        recoveries = notifications = 0;
        assert(mhi_pm_suspend(&c) == (at_timeout == MHI_PM_M3 ? 0 : -EIO));
        assert(!locked && notifications == (at_timeout == MHI_PM_M3));
        assert(recoveries == (at_timeout == MHI_PM_M3_ENTER));
    }
}
"""

SWR = r"""
typedef int irqreturn_t;
enum { IRQ_NONE, IRQ_HANDLED, SWR_MSTR_DOWN, SWR_MSTR_UP, SWR_MSTR_SSR };
#define CONFIG_PM 1
#define SWRM_VERSION_1_7 17
#define LPASS_HW_CORE 0
#define LPASS_AUDIO_CORE 1
struct swr_master { int unused; };
struct device { struct { int runtime_error; } power; int count, enabled; } dev;
struct swr_mstr_ctrl {
    struct device *dev;
    struct swr_master master;
    int req_clk_switch, state, dev_up, clk_stop_mode0_supp, wake_irq, ipc_wakeup;
    int swrm_hctl_reg, version, ee_val, intr_mask, is_always_on;
} ctrl;
struct irq_data { int depth; } line;
static int fail_hw, fail_clock, sleep_votes, ssr, missing_irq;
#define platform_get_drvdata(x) (&ctrl)
#define to_platform_device(x) NULL
#define swrm_lock_sleep(x) (++sleep_votes)
#define swrm_unlock_sleep(x) (--sleep_votes)
#define pm_runtime_mark_last_busy(x)
#define pm_runtime_put_noidle(x) (--(x)->count)
#define pm_runtime_put_autosuspend(x) (--(x)->count)
#define pm_runtime_enabled(x) ((x)->enabled)
#define pm_runtime_set_suspended(x) ((x)->power.runtime_error = 0)
#define pm_runtime_set_autosuspend_delay(...)
#define list_for_each_entry(...) for (; 0;)
#define swr_device_up(x) 0
#define swr_master_write(...)
#define swrm_master_init(x)
#define usleep_range(...)
#define swrm_check_link_status(...) 1
#define swrm_cmd_fifo_wr_cmd(...)
#define enable_bank_switch(...)
#define ioread32(x) 0
#define iowrite32(...)
#define irq_get_irq_data(x) (missing_irq ? NULL : &line)
#define irqd_irq_disabled(x) ((x)->depth > 0)
#define disable_irq_nosync(x) (++line.depth)
#define enable_irq(x) assert(line.depth-- == 1)
#define swrm_request_hw_vote(x,core,on) (((core)==LPASS_HW_CORE && (on) && fail_hw) ? -EBUSY : 0)
#define swrm_clk_request(x,on) (((on) && fail_clock) ? -EIO : 0)
static int pm_runtime_get_sync(struct device *d);
@functions@
static int pm_runtime_get_sync(struct device *d)
{
    d->count++;
    if (!d->enabled) return -EACCES;
    int rc = swrm_runtime_resume(d);
    if (ssr) ctrl.dev_up = false;
    return d->power.runtime_error = rc;
}
int main(void)
{
    ctrl.dev = &dev;
    ctrl.dev_up = ctrl.clk_stop_mode0_supp = 1;
    ctrl.wake_irq = 8;
    ctrl.state = SWR_MSTR_UP;
    assert(!swrm_pm_runtime_get_sync(&ctrl) && dev.count == 1);
    pm_runtime_put_autosuspend(&dev);
    ctrl.state = SWR_MSTR_DOWN;
    assert(swrm_pm_runtime_get_sync(&ctrl) == -EACCES && !dev.count);
    dev.enabled = 1;
    missing_irq = 1;
    assert(swrm_wakeup_interrupt(8, &ctrl) == IRQ_NONE && !sleep_votes);
    missing_irq = 0;
    for (int i = 0; i < 8; i++) {
        fail_clock = i & 1;
        fail_hw = !fail_clock;
        line.depth = !!(i & 2);
        ssr = !!(i & 4);
        ctrl.dev_up = true;
        assert(swrm_wakeup_interrupt(8, &ctrl) == IRQ_HANDLED);
        assert(!sleep_votes && !dev.count && !dev.power.runtime_error);
        assert(ctrl.state == SWR_MSTR_DOWN && line.depth == !!(i & 6));
    }
    line.depth = ssr = fail_clock = fail_hw = 0;
    ctrl.dev_up = true;
    assert(swrm_wakeup_interrupt(8, &ctrl) == IRQ_HANDLED);
    assert(ctrl.state == SWR_MSTR_UP && line.depth == 1 && !dev.count && !sleep_votes);
}
"""

IPA = r"""
#define IPA_PM_MAX_CLIENTS 4
#define IPA_PM_GROUP_APPS 1
#define IPA_PM_CLIENT_ACTIVATED 0
#define IPA_PM_DEFERRED_TIMEOUT 10
#define IPA_HW_MODE_VIRTUAL 1
#define IPA_HW_MODE_EMULATION 2
#define IPA_PM_ERR(...)
#define IPA_PM_DBG_STATE(...)
#define spin_lock_irqsave(...) assert(!locked++)
#define spin_unlock_irqrestore(...) assert(locked-- == 1)
#define fallthrough __attribute__((fallthrough))
#define __pm_stay_awake(...) (++wake)
#define __pm_relax(...) (--wake)
#define reinit_completion(x) (*(x) = 0)
#define complete_all(x) do { assert(locked); *(x) = 1; } while (0)
#define wait_for_completion(x) assert(0)
#define queue_delayed_work(...) assert(0)
#define queue_work(...) queued++
#define ipa3_inc_client_enable_clks_no_block(x) 0
#define activate_client(x) (active = 1)
#define do_clk_scaling()
#define IPA_ACTIVE_CLIENTS_PREP_SPECIAL(...)
struct work_struct { int unused; };
struct ipa_active_client_logging_info { int unused; };
struct ipa_pm_client {
    int state, complete, skip_clk_vote, group, async_pending;
    void (*callback)(int, int);
    int callback_params;
} cl;
struct pm_ctx { struct ipa_pm_client *clients[4]; int ipa3_hw_mode; } pm, *ipa_pm_ctx = &pm, *ipa3_ctx = &pm;
static int votes, active, queued, race, locked, wake;
#define container_of(...) (&cl)
#define WARN_ON(x) assert(!(x))
int ipa_pm_deferred_deactivate(u32 hdl);
int ipa_pm_activate(u32 hdl);
#define IPA_ACTIVE_CLIENTS_INC_SPECIAL(...) do { ++votes; if (race) assert(!ipa_pm_deferred_deactivate(1)); } while (0)
#define IPA_ACTIVE_CLIENTS_DEC_SPECIAL(...) do { --votes; if (race == 2) assert(ipa_pm_activate(1) == -EINPROGRESS); } while (0)
@functions@
int main(void)
{
    pm.clients[1] = &cl;
    for (int i = 0; i < 3; i++) {
        race = i;
        cl = (struct ipa_pm_client){ .state = IPA_PM_DEACTIVATED, .group = IPA_PM_GROUP_APPS };
        votes = active = queued = wake = 0;
        assert(ipa_pm_activate_sync(1) == (i ? -EAGAIN : 0));
        assert(!locked && votes == !i && active == !i && wake == !i);
        assert(queued == (i == 2) && cl.complete == (i != 2));
        if (queued) {
            race = 0;
            activate_work_func(NULL);
            assert(!locked && active && votes == 1 && wake == 1 && cl.complete);
        }
    }
}
"""

CAM = r"""
#define CAM_SYNC_MAX_OBJS 4
enum { CAM_SYNC_STATE_INVALID, CAM_SYNC_STATE_ACTIVE, CAM_SYNC_STATE_SIGNALED_SUCCESS,
       CAM_SYNC_STATE_SIGNALED_ERROR, CAM_SYNC_STATE_SIGNALED_CANCEL };
#define CAM_SYNC_TYPE_GROUP 2
#define spin_lock_bh(x) assert(!locked++)
#define spin_unlock_bh(x) assert(locked-- == 1)
#define atomic_inc(x) (++*(x))
#define atomic_dec_and_test(x) (--*(x) == 0)
#define INIT_LIST_HEAD(x)
#define list_splice_init(...)
#define CAM_ERR(...)
#define CAM_DBG(...)
struct list_head { int unused; };
struct sync_table_row { int state, ref_cnt, type; };
struct device { struct sync_table_row sync_table[4]; } dev, *sync_dev = &dev;
static uint32_t row_pending_status[4], row_pending_cause[4];
static int locked, dispatched, parent, expected;
static void cam_sync_util_dispatch_signaled_cb(int id, int status, int cause)
{
    assert(locked && !dispatched++ && status == expected && cause == 41);
}
static void cam_sync_signal_parents(struct list_head *list, int status, int cause)
{
    assert(!locked && !parent++ && status == expected && cause == 41);
}
@functions@
int main(void)
{
    for (int i = 0; i < 4; i++) {
        dispatched = parent = 0;
        expected = (i & 1) ? CAM_SYNC_STATE_SIGNALED_ERROR : CAM_SYNC_STATE_SIGNALED_CANCEL;
        dev.sync_table[1].state = CAM_SYNC_STATE_ACTIVE;
        for (int j = 0; j < 3; j++) assert(!cam_sync_get_obj_ref(1));
        assert(!cam_sync_signal(1, expected, 41));
        if (i & 2) assert(!cam_sync_put_obj_ref(1));
        assert(!cam_sync_signal(1, CAM_SYNC_STATE_SIGNALED_SUCCESS, 42));
        if (!(i & 2)) assert(!cam_sync_put_obj_ref(1));
        assert(!locked && dispatched == 1 && parent == 1);
        assert(!dev.sync_table[1].ref_cnt && dev.sync_table[1].state == expected);
        assert(!row_pending_status[1] && !row_pending_cause[1]);
    }
}
"""

DRM = r"""
enum dma_resv_usage { DMA_RESV_USAGE_KERNEL, DMA_RESV_USAGE_WRITE };
struct dma_fence { int refs, mask; struct dma_fence *left, *right; };
struct dma_fence_chain { struct dma_fence base; } mock_chain;
struct drm_gem_object { struct dma_fence *resv; } objects[2];
struct format { int num_planes; } format = {2};
struct fb { struct format *format; } fb = {&format};
struct drm_plane_state { struct fb *fb; struct dma_fence *fence; };
#define msm_framebuffer_bo(fb,i) (&objects[i])
#define to_msm_bo(obj) (obj)
#define IS_ERR_OR_NULL(obj) (!(obj))
static int oom, lookup_error;
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
    if (f) ++f->refs;
    return f;
}
static void dma_fence_put(struct dma_fence *f)
{
    if (!f) return;
    assert(f->refs > 0);
    if (!--f->refs) { dma_fence_put(f->left); dma_fence_put(f->right); }
}
#define dma_fence_chain_alloc() (oom ? NULL : &mock_chain)
static void dma_fence_chain_init(struct dma_fence_chain *c, struct dma_fence *a, struct dma_fence *b, int seq)
{
    c->base = (struct dma_fence){ 1, a->mask | b->mask, a, b };
}
static int dma_resv_get_singleton(struct dma_fence *f, enum dma_resv_usage u, struct dma_fence **out)
{
    if (lookup_error && f == objects[1].resv) return -ENOMEM;
    *out = u == DMA_RESV_USAGE_WRITE ? dma_fence_get(f) : NULL;
    return 0;
}
@functions@
int main(void)
{
    struct dma_fence a = {1, 1}, b = {1, 2}, input = {1, 4};
    objects[0].resv = &a;
    objects[1].resv = &b;
    for (int i = 0; i < 4; i++) {
        struct drm_plane_state state = { &fb, i == 1 ? dma_fence_get(&input) : NULL };
        oom = i == 2;
        lookup_error = i == 3;
        assert(msm_atomic_collect_fences(&state) == (i >= 2 ? -ENOMEM : 0));
        if (i >= 2) assert(!state.fence);
        else assert(state.fence->mask == (i == 1 ? 4 : 3));
        dma_fence_put(state.fence);
        assert(a.refs == 1 && b.refs == 1 && input.refs == 1 && !mock_chain.base.refs);
    }
}
"""

BT = r"""
struct pid { int nr; } pid[2], *bt_client_pid, *uwb_client_pid;
struct btpower_file_ctx { struct pid *bt_pid, *uwb_pid; };
struct file { struct btpower_file_ctx *private_data; };
struct kernel_siginfo { int si_signo, si_code, si_int; };
enum grant_states { NO_GRANT_FOR_ANY_SS, BT_HAS_GRANT, UWB_HAS_GRANT,
                    NO_OTHER_CLIENT_WAITING_FOR_GRANT, BT_WAITING_FOR_GRANT, UWB_WAITING_FOR_GRANT } grant, mock_pending;
enum plt_pwr_state { BT_ACCESS_REQ, UWB_ACCESS_REQ, BT_RELEASE_ACCESS, UWB_RELEASE_ACCESS };
enum { SUB_STATE_IDLE, BLUETOOTH, UWB, REG_BT_PID, REG_UWB_PID, SIGIO, SI_QUEUE };
enum { ACCESS_GRANTED, ACCESS_DENIED, ACCESS_RELEASED, ACCESS_DISALLOWED = -1 };
#define SIGIO_SOC_ACCESS_SIGNAL 0x10
static int current, signals, fail;
#define put_pid(p)
#define get_pid(p) (p)
#define spin_lock_irqsave(...)
#define spin_unlock_irqrestore(...)
#define get_task_pid(...) (&pid[current])
#define client_state_notified(x)
#define btpower_get_grant_state() grant
#define btpower_get_grant_pending_state() mock_pending
#define btpower_set_grant_pending_state(p) (mock_pending=(p))
#define btpower_set_grant_state(s) (grant=(s))
#define get_sub_state() SUB_STATE_IDLE
static int btpower_send_sig_to_client(struct pid **slot, struct kernel_siginfo *info, const char *name)
{
    assert(info->si_int == (SIGIO_SOC_ACCESS_SIGNAL | 1));
    assert(*slot == &pid[grant == BT_HAS_GRANT]);
    ++signals;
    return fail ? -ESRCH : 0;
}
@functions@
int main(void)
{
    struct btpower_file_ctx a = {0}, b = {0};
    struct file fa = {&a}, fb = {&b};
    current = 0; btpower_register_client(&fa, BLUETOOTH, REG_BT_PID);
    current = 1; btpower_register_client(&fb, UWB, REG_UWB_PID);
    for (int i = 0; i < 4; i++) {
        bool uwb_first = i & 1;
        fail = i & 2;
        grant = NO_GRANT_FOR_ANY_SS;
        mock_pending = NO_OTHER_CLIENT_WAITING_FOR_GRANT;
        signals = 0;
        assert(btpower_access_ctrl(uwb_first ? UWB_ACCESS_REQ : BT_ACCESS_REQ) == ACCESS_GRANTED);
        assert(btpower_access_ctrl(uwb_first ? BT_ACCESS_REQ : UWB_ACCESS_REQ) == ACCESS_DENIED);
        assert(btpower_access_ctrl(uwb_first ? UWB_RELEASE_ACCESS : BT_RELEASE_ACCESS) == ACCESS_RELEASED);
        assert(signals == 1 && mock_pending == NO_OTHER_CLIENT_WAITING_FOR_GRANT);
        assert(grant == (fail ? NO_GRANT_FOR_ANY_SS : uwb_first ? BT_HAS_GRANT : UWB_HAS_GRANT));
    }
}
"""


WLAN_IDLE = r"""
#include <stddef.h>
#undef errno
struct device { int unused; } dev;
struct osif_psoc_sync { int unused; } trans;
enum pld_bus_type { PLD_BUS_TYPE_PCIE };
enum cnss_driver_event_type { CNSS_DRIVER_EVENT_RECOVERY, CNSS_DRIVER_EVENT_IDLE_RESTART,
                              CNSS_DRIVER_EVENT_IDLE_SHUTDOWN, CNSS_DRIVER_EVENT_POWER_DOWN };
enum { CNSS_DRIVER_RECOVERY, CNSS_DEV_ERR_NOTIFY, CNSS_DRIVER_IDLE_RESTART, DRIVER_MODULES_CLOSED, DRIVER_MODULES_ENABLED };
struct cnss_plat_data {
    unsigned int recovery_events, driver_state;
    int power_up_complete, power_up_error, event_lock;
} plat;
struct hdd_context { struct device *parent_dev; int driver_status; } hdd;
static int opened, reopen, stopped, busy, held, recovering, fw_down, next_down;
static int hdd_fw_down_lock, hdd_recovery_trans_held, restart_rc, done, last_result;
static u32 hdd_fw_down_seq;
static bool is_mode_change_psoc_idle_shutdown;
#define lockdep_assert_held(p) assert(*(p))
#define spin_lock_irqsave(l,f) assert(!(*(l))++)
#define spin_unlock_irqrestore(l,f) assert((*(l))-- == 1)
#define test_bit(b,p) (!!(*(p) & (1U << (b))))
#define qdf_atomic_test_bit test_bit
#define test_and_clear_bit(b,p) (__sync_fetch_and_and(p, ~(1U << (b))) & (1U << (b)))
#define reinit_completion(p) (*(p) = 0)
#define complete_all(p) (++*(p))
#define cnss_bus_dev_powerup(p) (restart_rc)
#define hdd_enter()
#define hdd_exit()
#define hdd_debug(...)
#define hdd_info(...)
#define cds_get_context(id) (&hdd)
#define cds_is_driver_recovering() (recovering)
#define cds_set_recovery_in_progress(v) (recovering = (v))
#define qdf_is_fw_down() (fw_down)
#define hdd_start_complete(rc) do { done++; last_result = (rc); } while (0)
#define hdd_is_any_interface_open(c) (opened)
#define osif_psoc_sync_wait_for_ops(t) do { if (reopen) opened = 1; } while (0)
#define osif_psoc_sync_trans_stop(t) assert(held-- == 1)
static int osif_psoc_sync_trans_start(struct device *d, struct osif_psoc_sync **t)
{
    if (busy) return -EBUSY;
    assert(!held++); *t = &trans; return 0;
}
static int hdd_wlan_stop_modules(struct hdd_context *c, bool forced)
{
    assert(held && !opened); c->driver_status = DRIVER_MODULES_CLOSED;
    stopped++; return 0;
}
static int hdd_psoc_idle_restart(struct device *d)
{
    assert(!hdd_fw_down_lock);
    if (next_down) hdd_fw_down_seq++;
    if (!restart_rc) hdd.driver_status = DRIVER_MODULES_ENABLED;
    return restart_rc;
}
int hdd_psoc_idle_shutdown(struct device *d);
#define cnss_bus_dev_shutdown(p) hdd_psoc_idle_shutdown(&dev)
@functions@
int main(void)
{
    plat.event_lock = 1;
    plat.power_up_complete = 1;
    assert(cnss_admit_driver_event(&plat, CNSS_DRIVER_EVENT_RECOVERY));
    assert(plat.recovery_events == 1);
    for (int active = 0; active < 3; active++) {
        plat.recovery_events = active == 0;
        plat.driver_state = active == 1 ? (1U << CNSS_DRIVER_RECOVERY) :
                            active == 2 ? (1U << CNSS_DEV_ERR_NOTIFY) : 0;
        assert(cnss_recovery_pending(&plat));
        assert(!cnss_admit_driver_event(&plat, CNSS_DRIVER_EVENT_IDLE_SHUTDOWN));
        assert(!cnss_admit_driver_event(&plat, CNSS_DRIVER_EVENT_IDLE_RESTART));
        assert(plat.power_up_complete == 1);
    }
    plat.recovery_events = 0;
    plat.driver_state = 0;
    assert(!cnss_recovery_pending(&plat));
    assert(cnss_admit_driver_event(&plat, CNSS_DRIVER_EVENT_IDLE_RESTART));
    assert(!plat.power_up_complete);
    plat.event_lock = 0;
    plat.driver_state = 1U << CNSS_DRIVER_IDLE_RESTART;
    restart_rc = -EIO;
    assert(cnss_power_up_hdlr(&plat) == -EIO && plat.power_up_error == -EIO);
    assert(!plat.driver_state && plat.power_up_complete == 1);
    cnss_complete_failed_idle_restart(&plat);
    assert(plat.power_up_complete == 1);
    hdd.driver_status = DRIVER_MODULES_ENABLED;
    busy = 1;
    assert(cnss_power_down_hdlr(&plat, CNSS_DRIVER_EVENT_IDLE_SHUTDOWN) == -EAGAIN);
    busy = 0; reopen = 1;
    assert(cnss_power_down_hdlr(&plat, CNSS_DRIVER_EVENT_IDLE_SHUTDOWN) == -EAGAIN);
    assert(cnss_power_down_hdlr(&plat, CNSS_DRIVER_EVENT_IDLE_SHUTDOWN) == -EAGAIN);
    assert(!held && !stopped);
    reopen = opened = 0;
    assert(!cnss_power_down_hdlr(&plat, CNSS_DRIVER_EVENT_IDLE_SHUTDOWN));
    assert(!held && stopped == 1);
    recovering = 1;
    assert(wlan_hdd_pld_idle_restart(&dev, PLD_BUS_TYPE_PCIE) == -EIO);
    assert(done == 1 && last_result == -EIO && !recovering);
    restart_rc = 0;
    for (int i = 0; i < 5; i++) {
        hdd.driver_status = DRIVER_MODULES_CLOSED;
        done = 0; recovering = i != 0;
        hdd_recovery_trans_held = i == 1; fw_down = i == 2; next_down = i == 3;
        assert(!wlan_hdd_pld_idle_restart(&dev, PLD_BUS_TYPE_PCIE));
        assert(!hdd_fw_down_lock && done == (i == 4));
        assert(recovering == (i > 0 && i < 4));
    }
    assert(!last_result);
}
"""


PMIC_GLINK = r"""
#include <stddef.h>
enum pmic_glink_state { PMIC_GLINK_STATE_DOWN, PMIC_GLINK_STATE_UP };
enum { NOTIFY_DONE, QCOM_SSR_BEFORE_SHUTDOWN, QCOM_SSR_AFTER_POWERUP,
       SERVREG_SERVICE_STATE_DOWN, SERVREG_SERVICE_STATE_UP, EPROBE_DEFER };
struct notifier_block { int unused; };
struct rpmsg_device { struct { const char *name; } id; } ep = {{"test"}}, next = {{"test"}};
struct work_struct { bool pending; };
struct pmic_glink_client { void *priv; void (*state_cb)(void *, enum pmic_glink_state); };
struct pmic_glink_dev {
    struct device *dev;
    struct notifier_block ssr_nb;
    struct rpmsg_device *rpdev;
    const char *channel_name;
    int state, client_lock, rpdev_sem;
    bool pdr_down, clients_up, child_probed;
    struct work_struct init_work, rx_work;
    struct pmic_glink_client *client_dev_list;
} pg = { .channel_name = "test" }, *pmic_glink_dev_list = &pg;
static int pmic_glink_dev_lock, events, drains, populated;
#define container_of(p,t,f) ((t *)((char *)(p) - offsetof(t,f)))
#define list_for_each_entry(p,list,link) for (p = *(list); p; p = NULL)
#define pmic_glink_dbg(...)
#define pm_stay_awake(...)
#define pm_relax(...)
#define WRITE_ONCE(x,v) ((x) = (v))
#define atomic_set(x,v) (*(x) = (v))
#define atomic_cmpxchg(x,old,new) __sync_val_compare_and_swap(x,old,new)
#undef mutex_lock
#undef mutex_unlock
#define mutex_lock(x) assert(!(*(x))++)
#define mutex_unlock(x) assert((*(x))-- == 1)
#define lockdep_assert_held(x) assert(*(x))
#define down_read mutex_lock
#define up_read mutex_unlock
#define down_write mutex_lock
#define up_write mutex_unlock
#define schedule_work(w) ((w)->pending = true)
#define synchronize_rcu() assert(!pg.client_lock && !pg.rpdev_sem)
#define flush_work(w) do { assert(!pg.clients_up); drains++; } while (0)
#define of_platform_populate(...) (populated++, 0)
@functions@
static void notify(void *priv, enum pmic_glink_state state)
{
    assert(pg.client_lock && !pmic_glink_dev_lock && !pg.rpdev_sem);
    assert(state == (events % 2));
    if (state == PMIC_GLINK_STATE_UP) assert(pg.rpdev && drains == events / 2 + 1);
    events++;
}
static void run(void)
{
    assert(pg.init_work.pending);
    pg.init_work.pending = false;
    pmic_glink_init_work(&pg.init_work);
}
#define pd(s) pmic_glink_pdr_notifier_cb(SERVREG_SERVICE_STATE_##s, NULL, &pg)
int main(void)
{
    struct pmic_glink_client client = { .state_cb = notify };
    /* A PD outage can predate the very first channel. */
    pd(DOWN);
    assert(!pg.init_work.pending && !pmic_glink_rpmsg_probe(&ep));
    run();
    assert(!pg.clients_up && !populated && pg.state != PMIC_LINK_UP);
    pd(UP);
    run();
    assert(pg.clients_up && populated == 1);
    pg.client_dev_list = &client;
    /* Reprobe may coalesce with detach before the DOWN worker ran. */
    pmic_glink_rpmsg_remove(&ep);
    assert(!pmic_glink_rpmsg_probe(&next));
    run();
    assert(events == 2 && pg.rpdev == &next);
    pd(DOWN); pd(DOWN); pd(UP); pd(UP);
    assert(events == 3 && !pg.clients_up);
    run();
    assert(events == 4 && pg.rpdev == &next);
    /* SSR invalidates both a queued restart and subsequent PDR events. */
    pd(DOWN); pd(UP);
    pmic_glink_ssr_notifier_cb(&pg.ssr_nb, QCOM_SSR_BEFORE_SHUTDOWN, NULL);
    pd(DOWN); pd(UP);
    run();
    assert(events == 5 && pg.state == PMIC_LINK_DOWN);
    pmic_glink_rpmsg_remove(&next);
    assert(!pmic_glink_rpmsg_probe(&ep));
    run();
    assert(events == 6);
    pd(DOWN);
    pmic_glink_detach(&pg);
    pd(UP);
    assert(events == 7 && !pg.init_work.pending && populated == 1);
    /* DOWN while disconnected must also gate a later replacement. */
    pd(DOWN);
    assert(!pmic_glink_rpmsg_probe(&next));
    run();
    assert(events == 7 && !pg.clients_up && pg.state != PMIC_LINK_UP);
    pd(UP); pd(UP);
    run();
    assert(events == 8 && pg.clients_up && populated == 1);
    pd(DOWN);
    pmic_glink_rpmsg_remove(&next);
    assert(!pmic_glink_rpmsg_probe(&ep));
    run();
    assert(events == 9 && !pg.clients_up && !pg.init_work.pending);
    pd(UP);
    run();
    assert(events == 10 && pg.clients_up && populated == 1);
}
"""


GOODIX = r"""
#include <stddef.h>
#undef mutex_lock
#undef mutex_unlock
static bool goodix_fw_lock, reject;
static int queued;
#define mutex_lock(l) do { assert(!*(l)); *(l) = true; } while (0)
#define mutex_unlock(l) do { assert(*(l)); *(l) = false; } while (0)
#define mutex_trylock(l) (!*(l) && (*(l) = true))
#define lockdep_assert_held(l) assert(*(l))
#define queue_work(wq, work) (!reject && ++queued)
#define UPDATE_MODE_DEFAULT 0
#define UPDATE_MODE_BLOCK 2
#define CORE_INIT_STAGE2 2
#define READ_ONCE(x) (x)
#define completion_done(c) (*(c))
struct goodix_ts_core {
    bool ready;
    int init_done;
    int init_stage;
};
struct goodix_ic_config { int id; };
struct fw_update_ctrl {
    int mode;
    bool initialized, busy;
    struct goodix_ts_core *core_data;
    struct goodix_ic_config *ic_config;
} goodix_fw_update_ctrl;
static int goodix_fw_update_run(struct fw_update_ctrl *ctrl);
@functions@
static int goodix_fw_update_run(struct fw_update_ctrl *ctrl)
{
    assert(ctrl->busy && !goodix_fw_lock);
    assert(goodix_do_fw_update(NULL, 0) == -EBUSY);
    mutex_lock(&goodix_fw_lock);
    goodix_fw_unreserve(ctrl);
    mutex_unlock(&goodix_fw_lock);
    return -EIO;
}
int main(void)
{
    struct fw_update_ctrl *u = &goodix_fw_update_ctrl;
    struct goodix_ic_config cfg;
    struct goodix_ts_core cd = { .ready = true, .init_done = 1, .init_stage = CORE_INIT_STAGE2 };
    u->core_data = &cd;
    assert(!goodix_fw_lock_idle(NULL, false));
    assert(!goodix_fw_lock_idle(&cd, false)); /* !initialized */
    assert(goodix_do_fw_update(NULL, 0) == -ENODEV);
    u->initialized = true;
    assert(goodix_fw_lock_idle(&cd, false));
    assert(goodix_fw_lock && !goodix_fw_lock_idle(&cd, false));
    goodix_fw_unlock();
    cd.ready = false;
    assert(!goodix_fw_lock_idle(&cd, true) && !goodix_fw_lock);
    cd.ready = true;
    cd.init_done = 0;
    assert(!goodix_fw_lock_idle(&cd, false) && !goodix_fw_lock);
    cd.init_done = 1;
    cd.init_stage = 1;
    assert(!goodix_fw_lock_idle(&cd, false) && !goodix_fw_lock);
    cd.init_stage = CORE_INIT_STAGE2;
    mutex_lock(&goodix_fw_lock);
    assert(goodix_do_fw_update(NULL, 0) == -EBUSY);
    mutex_unlock(&goodix_fw_lock);
    assert(!goodix_do_fw_update(&cfg, 1));
    assert(!goodix_fw_lock_idle(&cd, true) && !goodix_fw_lock);
    assert(goodix_do_fw_update(NULL, 0) == -EBUSY);
    assert(queued == 1 && u->ic_config == &cfg && u->mode == 1);
    assert(goodix_fw_update_run(u) == -EIO);
    reject = true;
    assert(goodix_do_fw_update(&cfg, 1) == -EBUSY);
    assert(!u->busy && !u->ic_config && !u->mode);
    assert(goodix_do_fw_update(NULL, UPDATE_MODE_BLOCK) == -EIO);
    assert(!u->busy && !goodix_fw_lock && queued == 1);
}
"""


RMNET_CTL = r"""
#include <stddef.h>
struct work_struct { int dummy; };
struct sk_buff { unsigned int len; int error; struct sk_buff *next; };
struct rmnet_ctl_ipa3_context {
    int state, retries, rmnet_ctl_pm_hdl;
    bool draining, tx_lock;
    struct sk_buff *tx_queue;
    struct { int tx_pkt_dropped, tx_byte_dropped, outstanding_pkts, tx_pkt_sent, tx_byte_sent; } stats;
} ctl, *rmnet_ctl_ipa3_ctx = &ctl;
#define IPA_RMNET_CTL_START 3
#define READ_ONCE(x) (x)
#define spin_lock_irqsave(l,f) do { assert(!*(l)); *(l) = true; } while (0)
#define spin_unlock_irqrestore(l,f) do { assert(*(l)); *(l) = false; } while (0)
#define atomic_inc(p) (++*(p))
#define ipa_tx_dp(ep, skb, meta) ((skb)->error)
#define ipa_pm_activate_sync(hdl) (pm_error)
#define ipa_pm_deferred_deactivate(hdl) (++unvotes)
#define msecs_to_jiffies(ms) (ms)
#define queue_delayed_work(q, work, ms) do { assert(!delay); delay = (ms); } while (0)
#define kfree_skb(skb) (++drops)
static int pm_error, drops, unvotes, delay;
static struct sk_buff *skb_dequeue(struct sk_buff **q)
{
    struct sk_buff *head = *q;
    if (head) *q = head->next;
    return head;
}
static void skb_queue_head(struct sk_buff **q, struct sk_buff *s)
{
    s->next = *q;
    *q = s;
}
@functions@
int main(void)
{
    struct sk_buff good = { .len = 48 }, bad = { 16, -EINVAL, &good };
    ctl.state = IPA_RMNET_CTL_START;
    ctl.tx_queue = &bad;
    rmnet_ctl_wakeup_ipa(NULL);
    assert(!delay && drops == 1 && ctl.stats.tx_pkt_sent == 1 && !ctl.tx_queue);
    assert(ctl.stats.tx_byte_sent == 48 && ctl.stats.tx_byte_dropped == 16);
    ctl.stats.outstanding_pkts = 0;
    bad.error = -EAGAIN;
    ctl.tx_queue = &bad;
    for (int i = 0; i < 3; i++) {
        rmnet_ctl_wakeup_ipa(NULL);
        assert(delay == (1 << i) && ctl.tx_queue == &bad && !ctl.draining);
        delay = 0;
    }
    rmnet_ctl_wakeup_ipa(NULL);
    assert(!delay && !ctl.tx_queue && drops == 2 && ctl.stats.tx_pkt_sent == 2);
    ctl.tx_queue = &good;
    pm_error = -EPERM;
    rmnet_ctl_wakeup_ipa(NULL);
    assert(!delay && drops == 3 && !ctl.tx_queue && !ctl.retries && !ctl.tx_lock);
    assert(unvotes == 3);
}
"""


VIDC = r"""
#include <poll.h>
typedef uint8_t u8;
struct file;
struct poll_table_struct;
struct hfi_packet { u32 size; };
enum msm_vidc_inst_state { MSM_VIDC_OPEN = 1, MSM_VIDC_START, MSM_VIDC_ERROR };
enum msm_vidc_allow { MSM_VIDC_DISALLOW, MSM_VIDC_ALLOW, MSM_VIDC_DEFER };
enum { INPUT_META_PORT, OUTPUT_META_PORT, INPUT_PORT, OUTPUT_PORT };
enum { DECODE_BATCH_TIMEOUT, MSM_VIDC_ATTR_QUEUED, MSM_VIDC_ATTR_DEFERRED };
enum { HFI_PROP_WORST_COMPRESSION_RATIO, HFI_PROP_WORST_COMPLEXITY_FACTOR,
       HFI_PROP_PICTURE_TYPE, HFI_PROP_DPB_LIST };
struct msm_vidc_core { struct { int value; } capabilities[1]; };
struct msm_vidc_inst {
    enum msm_vidc_inst_state state;
    struct { int vdev, wait; } event_handler;
    struct { int done_wq; } vb2q[4];
    struct msm_vidc_core *core;
    struct { int buffer_counter; } power;
    struct { int size; } decode_batch;
    int capabilities;
    u32 dpb_list_payload[MAX_DPB_LIST_ARRAY_SIZE];
};
static int wakes, queued, deferred, now, due, inject;
#define i_vpr_e(...)
#define i_vpr_l(...)
#define i_vpr_h(...)
#define d_vpr_e(...)
#define trace_msm_vidc_common_state_change(...)
#define READ_ONCE(x) (x)
#define try_cmpxchg(p,o,n) __atomic_compare_exchange_n(p,o,n,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)
#define EPOLLERR POLLERR
#define wake_up_interruptible_poll(w,mask) do { assert((mask) == POLLERR); wakes += *(w); } while (0)
#define poll_wait(f,w,t) do { if (inject) { inject = 0; \
    msm_vidc_change_inst_state(inst, MSM_VIDC_ERROR, __func__); } *(w) = 1; } while (0)
#define get_poll_flags(...) 0
#define v4l2_event_pending(...) 0
#define msm_vidc_update_cap_value(...)
#define msm_vidc_num_buffers(i,t,a) ((a) == MSM_VIDC_ATTR_QUEUED ? queued : deferred)
#define msecs_to_jiffies(ms) (ms)
#define queue_delayed_work(q,w,delay) do { if (!due) due = now + (delay); } while (0)
#define mod_delayed_work(q,w,delay) (due = now + (delay))
@functions@
int main(void)
{
    struct msm_vidc_core core = { .capabilities[0].value = 200 };
    struct msm_vidc_inst s = { .state = MSM_VIDC_START, .core = &core, .capabilities = 1,
        .event_handler.vdev = 1, .power.buffer_counter = SKIP_BATCH_WINDOW + 1,
        .decode_batch.size = MAX_DEC_BATCH_SIZE };
    struct { struct hfi_packet header; u32 data[MAX_DPB_LIST_ARRAY_SIZE]; } msg;
    memset(msg.data, 0xaa, sizeof(msg.data));
    msg.header.size = sizeof(msg);
    assert(!handle_dpb_list_property(&s, &msg.header));
    msg.header.size = sizeof(msg.header) + 4 * sizeof(u32);
    assert(!handle_dpb_list_property(&s, &msg.header));
    assert(s.dpb_list_payload[3] == 0xaaaaaaaa);
    for (int i = 4; i < MAX_DPB_LIST_ARRAY_SIZE; i++) assert(!s.dpb_list_payload[i]);
    msg.header.size = sizeof(msg);
    assert(!handle_dpb_list_property(&s, &msg.header));
    assert(!msm_vidc_update_property_cap(&s, HFI_PROP_DPB_LIST, false));
    for (int i = 0; i < MAX_DPB_LIST_ARRAY_SIZE; i++) assert(!s.dpb_list_payload[i]);

    deferred = 1;
    assert(msm_vdec_allow_queue_deferred_buffers(&s) == MSM_VIDC_ALLOW);
    queued = 2;
    for (; deferred < MAX_DEC_BATCH_SIZE; deferred++, now += 35) {
        assert(msm_vdec_allow_queue_deferred_buffers(&s) == MSM_VIDC_DEFER);
        assert(!schedule_batch_work(&s) && due == 200);
    }
    assert(msm_vdec_allow_queue_deferred_buffers(&s) == MSM_VIDC_ALLOW);

    assert(!msm_vidc_poll(&s, NULL, NULL));
    assert(!msm_vidc_change_inst_state(&s, MSM_VIDC_ERROR, "async"));
    assert(!msm_vidc_change_inst_state(&s, MSM_VIDC_START, "late"));
    assert(wakes == 1 && msm_vidc_poll(&s, NULL, NULL) == POLLERR);
    s.state = MSM_VIDC_START;
    s.event_handler.wait = 0;
    inject = 1; /* error immediately before wait registration */
    assert(msm_vidc_poll(&s, NULL, NULL) == POLLERR && wakes == 1);
}
"""


VIDC_MATH_DQ = r"""
#include <stddef.h>
typedef uint64_t u64;
typedef int32_t s32;
struct list_head { struct list_head *next, *prev; };
static inline void INIT_LIST_HEAD(struct list_head *h) { h->next = h->prev = h; }
static inline void list_add_tail(struct list_head *n, struct list_head *h) {
    n->next = h; n->prev = h->prev; h->prev->next = n; h->prev = n;
}
static inline void list_del(struct list_head *e) {
    e->prev->next = e->next; e->next->prev = e->prev;
}
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define list_for_each_entry(pos, head, member) \
    for (pos = container_of((head)->next, typeof(*pos), member); \
         &pos->member != (head); pos = container_of(pos->member.next, typeof(*pos), member))
#define list_for_each_entry_safe(pos, n, head, member) \
    for (pos = container_of((head)->next, typeof(*pos), member), \
         n = container_of(pos->member.next, typeof(*pos), member); \
         &pos->member != (head); pos = n, n = container_of(n->member.next, typeof(*n), member))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define lower_32_bits(n) ((u32)((n) & 0xffffffffU))
#define upper_32_bits(n) ((u32)(((n) >> 16) >> 16))
#define div_u64(n, d) ((u64)(n) / (u32)(d))
#define div64_u64(n, d) ((u64)(n) / (u64)(d))
#define max(a, b) ({ typeof(a) _a = (a); typeof(b) _b = (b); _a > _b ? _a : _b; })
#define NSEC_PER_MSEC 1000000ULL
#define MSEC_PER_SEC 1000UL
enum { MSM_VIDC_ENCODER = 1, MSM_VIDC_DECODER = 2, MSM_VIDC_VP9 = 4,
       MSM_VIDC_STAGE_1 = 1, MSM_VIDC_STAGE_2 = 2, MSM_VIDC_PRIORITY_LOW = 1,
       V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC = 1 };
enum { PRIORITY, FRAME_RATE, OPERATING_RATE, MB_CYCLES_FW, MB_CYCLES_FW_VPP,
       MB_CYCLES_LP, MB_CYCLES_VPP, MB_CYCLES_VSP, PIPE, B_FRAME, BIT_RATE,
       ENTROPY_MODE, STAGE, CAP_MAX };
enum { MSM_VIDC_ATTR_READ_ONLY = 1 << 1, MSM_VIDC_ATTR_PENDING_RELEASE = 1 << 2,
       MSM_VIDC_ATTR_DEQUEUED = 1 << 4, MSM_VIDC_ATTR_BUFFER_DONE = 1 << 5 };
enum { MSM_VIDC_BUF_FLAG_ERROR = 0x40 };
enum msm_vidc_buffer_type {
    MSM_VIDC_BUF_INPUT = 1, MSM_VIDC_BUF_OUTPUT = 2,
    MSM_VIDC_BUF_INPUT_META = 3, MSM_VIDC_BUF_OUTPUT_META = 4,
};
struct msm_vidc_buffer {
    struct list_head list;
    u64 device_addr;
    u32 data_offset, data_size, flags, attr;
};
struct msm_vidc_buffers { struct list_head list; u32 min_count; };
struct debug_buf_count { u64 etb, ebd, ftb, fbd; };
struct msm_vidc_core { struct { struct { u64 clock_rate; } *allowed_clks_tbl; u32 allowed_clks_tbl_size; } *dt; };
struct msm_vidc_inst {
    struct msm_vidc_core *core;
    struct { struct { s32 value; } cap[CAP_MAX]; } *capabilities;
    u32 domain, codec, priority_level;
    bool has_bframe;
    struct debug_buf_count debug_count;
    struct { struct debug_buf_count count; u64 data_size, time_ms; } stats;
    struct {
        struct msm_vidc_buffers input, output, input_meta, output_meta, read_only, release;
    } buffers;
    u32 dpb_list_payload[MAX_DPB_LIST_ARRAY_SIZE];
};
static u64 fake_ns, last_kbps, last_dt;
static u32 fake_fps, fake_mbpf, stats_prints, released, done_cnt, put_cnt, cache_fail_idx;
#define d_vpr_e(...)
#define i_vpr_e(...)
#define i_vpr_h(...)
#define i_vpr_l(...)
#define i_vpr_p(...)
#define print_vidc_buffer(...)
#define i_vpr_hp(inst, fmt, e1, e2, f1, f2, te1, te2, tf1, tf2, kbps, fps, fr, op, pr, dt) \
    do { stats_prints++; last_kbps = (kbps); last_dt = (dt); } while (0)
static bool is_realtime_session(struct msm_vidc_inst *i) { return true; }
static bool is_low_power_session(struct msm_vidc_inst *i) { return false; }
static u32 msm_vidc_get_mbs_per_frame(struct msm_vidc_inst *i) { return fake_mbpf; }
static u32 msm_vidc_get_fps(struct msm_vidc_inst *i) { return fake_fps; }
static u32 msm_vidc_calc_window_avg_framerate(struct msm_vidc_inst *i) { return fake_fps; }
static u64 msm_vidc_max_freq(struct msm_vidc_inst *i) { return 720000000ULL; }
static u64 ktime_get_ns(void) { return fake_ns; }
static int venus_hfi_release_buffer(struct msm_vidc_inst *i, struct msm_vidc_buffer *b) {
    assert(b->attr & MSM_VIDC_ATTR_READ_ONLY);
    released++;
    return 0;
}
static struct msm_vidc_buffers *msm_vidc_get_buffers(struct msm_vidc_inst *inst,
    enum msm_vidc_buffer_type type, const char *fn) {
    if (type == MSM_VIDC_BUF_OUTPUT) return &inst->buffers.output;
    if (type == MSM_VIDC_BUF_INPUT) return &inst->buffers.input;
    if (type == MSM_VIDC_BUF_INPUT_META) return &inst->buffers.input_meta;
    return &inst->buffers.output_meta;
}
static int msm_vidc_dqbuf_cache_operation(struct msm_vidc_inst *inst, struct msm_vidc_buffer *b) {
    return b->data_offset == cache_fail_idx ? -EINVAL : 0;
}
static void msm_vidc_vb2_buffer_done(struct msm_vidc_inst *inst, struct msm_vidc_buffer *b) {
    done_cnt++;
}
static void msm_vidc_put_driver_buf(struct msm_vidc_inst *inst, struct msm_vidc_buffer *b) {
    list_del(&b->list);
    put_cnt++;
}
@functions@
int main(void)
{
    typeof(*((struct msm_vidc_core *)0)->dt) dt = { .allowed_clks_tbl = (void *)1, .allowed_clks_tbl_size = 1 };
    struct msm_vidc_core core = { .dt = &dt };
    typeof(*((struct msm_vidc_inst *)0)->capabilities) caps = { 0 };
    caps.cap[MB_CYCLES_VPP].value = 200;
    caps.cap[MB_CYCLES_VSP].value = 25;
    caps.cap[PIPE].value = 1;
    caps.cap[ENTROPY_MODE].value = V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC;
    caps.cap[STAGE].value = MSM_VIDC_STAGE_2;
    struct msm_vidc_inst s = { .core = &core, .capabilities = &caps, .domain = MSM_VIDC_DECODER };
    INIT_LIST_HEAD(&s.buffers.input.list);
    INIT_LIST_HEAD(&s.buffers.output.list);
    INIT_LIST_HEAD(&s.buffers.input_meta.list);
    INIT_LIST_HEAD(&s.buffers.output_meta.list);
    INIT_LIST_HEAD(&s.buffers.read_only.list);
    INIT_LIST_HEAD(&s.buffers.release.list);

    /* 64-bit VSP bitrate and VPP cycle products must not wrap at 2^32. */
    fake_mbpf = 8160;
    fake_fps = 120;
    assert(msm_vidc_calc_freq_iris2(&s, 5000000) > 6000000000ULL);
    fake_mbpf = 32400;
    fake_fps = 700;
    assert(msm_vidc_calc_freq_iris2(&s, 1000) > 4500000000ULL);

    /* Zero-duration stats must return early; positive interval must use 64-bit math. */
    s.stats.time_ms = 5000;
    s.stats.data_size = 1024ULL * 1024ULL * 1024ULL;
    fake_ns = 5000ULL * NSEC_PER_MSEC;
    msm_vidc_print_stats(&s);
    assert(stats_prints == 0);
    fake_ns = 6000ULL * NSEC_PER_MSEC;
    msm_vidc_print_stats(&s);
    assert(stats_prints == 1 && last_dt == 1000 && last_kbps == 8388608ULL && s.stats.data_size == 0);

    /* 64-bit DPB device_addr matching and READ_ONLY restoration across passes. */
    struct msm_vidc_buffer ro[MAX_DPB_COUNT + 2];
    memset(ro, 0, sizeof(ro));
    s.buffers.output.min_count = 2;
    for (int i = 0; i < MAX_DPB_COUNT + 2; i++) {
        ro[i].device_addr = 0x100000000ULL + (u64)i * 0x1000ULL;
        ro[i].attr = MSM_VIDC_ATTR_READ_ONLY;
        list_add_tail(&ro[i].list, &s.buffers.read_only.list);
    }
    /* Pass 1: ro[0] omitted so its READ_ONLY is cleared, but count stays below threshold. */
    for (int i = 0; i < 16; i++) {
        u64 a = ro[i + 1].device_addr;
        s.dpb_list_payload[i * 4] = lower_32_bits(a);
        s.dpb_list_payload[i * 4 + 1] = upper_32_bits(a);
    }
    s.buffers.output.min_count = MAX_DPB_COUNT + 2;
    assert(!msm_vdec_release_nonref_buffers(&s));
    assert(!(ro[0].attr & MSM_VIDC_ATTR_READ_ONLY) && released == 0);
    /* Pass 2: ro[0] is back in dpb_list_payload and must be re-marked and NOT released. */
    s.dpb_list_payload[0] = lower_32_bits(ro[0].device_addr);
    s.dpb_list_payload[1] = upper_32_bits(ro[0].device_addr);
    s.buffers.output.min_count = 1;
    assert(!msm_vdec_release_nonref_buffers(&s));
    assert((ro[0].attr & MSM_VIDC_ATTR_READ_ONLY) && released == MAX_DPB_COUNT + 2 - 16);

    /* Cache-op failure on one output buffer must mark ERROR and still drain the rest. */
    struct msm_vidc_buffer dq1 = { .data_offset = 1, .data_size = 4096, .attr = MSM_VIDC_ATTR_DEQUEUED };
    struct msm_vidc_buffer dq2 = { .data_offset = 2, .data_size = 4096, .attr = MSM_VIDC_ATTR_DEQUEUED };
    list_add_tail(&dq1.list, &s.buffers.output.list);
    list_add_tail(&dq2.list, &s.buffers.output.list);
    cache_fail_idx = 1;
    assert(!handle_dequeue_buffers(&s));
    assert(done_cnt == 2 && put_cnt == 2);
    assert((dq1.flags & MSM_VIDC_BUF_FLAG_ERROR) && dq1.data_size == 0);
    assert(!(dq2.flags & MSM_VIDC_BUF_FLAG_ERROR) && dq2.data_size == 4096);
}
"""


SDE_VSYNC = r"""
enum sde_intr_idx { INTR_IDX_VSYNC, INTR_IDX_WB_DONE, INTR_IDX_MAX };
enum { SDE_ENC_DISABLED, EVT_TIME_OUT_SPLIT = 2 };
struct sde_encoder_irq { int irq_idx; struct { void (*func)(void *, int); } cb; };
struct sde_encoder_phys { int hw_pp, enable_state; struct sde_encoder_irq irq[2]; };
struct sde_encoder_wait_info { int *atomic_cnt, count_check; };
static int pending, flushed, irq_pending, dispatched;
#define SDE_ERROR(...)
#define SDE_ERROR_PHYS(...)
#define SDE_DEBUG_PHYS(...)
#define SDE_EVT32(...)
#define SDE_EVT32_VERBOSE(...)
#define local_irq_save(x)
#define local_irq_restore(x)
#define _sde_encoder_wait_timeout(...) 0
#define sde_core_irq_read(...) irq_pending
#define sde_core_irq_dispatch_pending_wb(...) (++dispatched)
static void vsync(void *p, int irq) { if (flushed && pending) pending--; }
@functions@
int main(void)
{
    struct sde_encoder_phys phys = { .hw_pp = 1, .enable_state = 1, .irq[0].cb.func = vsync };
    struct sde_encoder_wait_info info = { .atomic_cnt = &pending };
    pending = 1;
    assert(sde_encoder_helper_wait_for_irq(&phys, INTR_IDX_VSYNC, &info) == -ETIMEDOUT);
    irq_pending = 1;
    assert(sde_encoder_helper_wait_for_irq(&phys, INTR_IDX_VSYNC, &info) == -ETIMEDOUT);
    assert(pending == 1);
    flushed = 1;
    assert(!sde_encoder_helper_wait_for_irq(&phys, INTR_IDX_VSYNC, &info) && !pending);
    pending = 1;
    assert(!sde_encoder_helper_wait_for_irq(&phys, INTR_IDX_WB_DONE, &info) && dispatched == 1);
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="prepared Marble root containing src/ and modules/")
    args = parser.parse_args()
    vendor = args.root / "modules/qcom/opensource"
    scratch = Path(os.getenv("TMPDIR") or os.getenv("RUNNER_TEMP") or Path.home() / "work-tmp")
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch, prefix="optfix29-host-") as work:
        folder = Path(work).resolve()
        binder = args.root / "src/kernel/sched/oplus_cpu_p5/ipc/binder_sched.c"
        check(folder, "binder", binder.read_text(), ["obs_drop_obp", "obs_vh_binder_preset",
              "obs_fg_splice_live_procs", "obs_vh_binder_release_special_work", "obs_vh_binder_free_proc"], BINDER)
        check(folder, "mhi", (args.root / "src/drivers/bus/mhi/host/pm.c").read_text(),
              ["mhi_pm_suspend"], MHI)
        wlan = vendor / "wlan"
        cnss = (wlan / "platform/cnss2/main.c").read_text()
        hdd = wlan / "qcacld-3.0/core/hdd/src"
        post = function(cnss, "cnss_driver_event_post")
        work = function(cnss, "cnss_driver_event_work")
        assert post.index("cnss_admit_driver_event(") < post.index("list_add_tail(")
        assert "plat_priv->recovery_events--;" in work
        assert work.index("cnss_recovery_pending(") < work.index("cnss_power_down_hdlr(")
        check(folder, "wlan-idle", cnss + "\n" + (hdd / "wlan_hdd_main.c").read_text() +
              "\n" + (hdd / "wlan_hdd_driver_ops.c").read_text(),
              ["cnss_recovery_pending", "cnss_admit_driver_event", "cnss_complete_failed_idle_restart",
               "cnss_power_up_hdlr", "__hdd_psoc_idle_shutdown", "__hdd_mode_change_psoc_idle_shutdown",
               "hdd_psoc_idle_shutdown", "cnss_power_down_hdlr", "wlan_hdd_pld_idle_restart"], WLAN_IDLE)
        glink = (args.root / "src/drivers/soc/qcom/qti_pmic_glink.c").read_text()
        start = glink.index("enum pmic_glink_transport_state {")
        check(folder, "pmic-glink", glink, ["pmic_glink_notify_clients", "pmic_glink_restart",
              "pmic_glink_ssr_notifier_cb", "pmic_glink_pdr_notifier_cb", "pmic_glink_detach",
              "pmic_glink_rpmsg_remove", "pmic_glink_rpmsg_probe", "pmic_glink_init_work"],
              PMIC_GLINK, glink[start:glink.index("};", start) + 2])
        check(folder, "swr", (vendor / "audio-kernel/soc/swr-mstr-ctrl.c").read_text(),
              ["swrm_rearm_wake_irq", "swrm_runtime_resume", "swrm_pm_runtime_get_sync", "swrm_wakeup_interrupt"], SWR)
        ipa = (vendor / "dataipa/drivers/platform/msm/ipa/ipa_v3/ipa_pm.c").read_text()
        states = ipa[ipa.index("enum ipa_pm_state {"):ipa.index("/*\n * struct ipa_pm_client -")]
        check(folder, "ipa", ipa, ["ipa_pm_activate_helper", "ipa_pm_activate", "ipa_pm_activate_sync",
                                   "ipa_pm_deferred_deactivate", "activate_work_func"], IPA, states)
        check(folder, "rmnet-ctl", (vendor / "dataipa/drivers/platform/msm/ipa/ipa_v3/rmnet_ctl_ipa.c").read_text(),
              ["rmnet_ctl_wakeup_ipa"], RMNET_CTL)
        check(folder, "goodix", (vendor / "touch-drivers/goodix_berlin_driver/goodix_brl_fwupdate.c").read_text(),
              ["goodix_fw_lock_idle", "goodix_fw_unlock", "goodix_fw_unreserve", "goodix_do_fw_update"], GOODIX)
        check(folder, "camera", (vendor / "camera-kernel/drivers/cam_sync/cam_sync.c").read_text(),
              ["cam_sync_get_obj_ref", "cam_sync_signal", "cam_sync_put_obj_ref"], CAM)
        check(folder, "drm", (vendor / "display-drivers/msm/msm_atomic.c").read_text(),
              ["msm_atomic_collect_fences"], DRM)
        check(folder, "sde-vsync", (vendor / "display-drivers/msm/sde/sde_encoder.c").read_text(),
              ["sde_encoder_helper_wait_for_irq"], SDE_VSYNC)
        vidc = vendor / "video-driver/driver/vidc"
        video = "\n".join((vidc / path).read_text() for path in (
            "inc/msm_vidc_internal.h", "inc/msm_vidc_driver.h", "src/msm_vidc_driver.c",
            "src/msm_vidc.c", "src/msm_vdec.c", "src/venus_hfi_response.c"))
        limits = "\n".join(re.findall(r"^#define (?:MAX_DPB_LIST_\w+|SKIP_BATCH_WINDOW|MAX_DEC_BATCH_SIZE) .+$",
                                      video, re.M))
        check(folder, "vidc-playback", video, ["is_session_error", "msm_vidc_change_inst_state",
              "msm_vidc_poll", "handle_dpb_list_property", "msm_vidc_update_property_cap",
              "msm_vdec_allow_queue_deferred_buffers", "schedule_batch_work"], VIDC, limits + "\n")
        iris2 = (vendor / "video-driver/driver/variant/iris2/src/msm_vidc_power_iris2.c").read_text()
        dpb_limits = "\n".join(re.findall(r"^#define MAX_DPB_(?:COUNT|LIST_ARRAY_SIZE) .+$", video, re.M))
        check(folder, "vidc-math-dq", video + "\n" + iris2,
              ["msm_vidc_calc_freq_iris2", "msm_vidc_print_stats",
               "msm_vdec_release_nonref_buffers", "handle_dequeue_buffers"],
              VIDC_MATH_DQ, dpb_limits + "\n")
        check(folder, "bt", (vendor / "bt-kernel/pwr/btpower.c").read_text(),
              ["btpower_register_client", "btpower_handoff_grant", "btpower_access_ctrl"], BT)


if __name__ == "__main__":
    main()
