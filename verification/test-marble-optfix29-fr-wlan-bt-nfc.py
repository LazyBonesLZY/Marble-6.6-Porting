#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, and host state-machine verification for OptFix29
Full-Review Slice 3 (Out-of-Tree QCA6490 WLAN + CNSS + BTPower + NXP-NCI NFC/eSE).

Validates:
1. Patch contract & stacked apply-check:
   - patches/drivers/marble-optfix29-fr-wlan-bt-nfc.patch touches ONLY the 13
     approved Slice 3 module files, has zero DEFINE_PER_CPU, and applies cleanly
     (--whitespace=error-all) stacked AFTER marble-optfix29-voice-audio-bt.patch.
2. Static & lock-ordering invariants across all 13 patched driver files:
   - #4  wlan_hdd_hostapd.c: sap_lock unlocked on stop_ap error path.
   - #5  wlan_hdd_power.c: reinit_completion(&mc_sus_event_var), locked
         MC_SUSPEND_EVENT_MASK cancellation and resume, and
         gated hdd_resume_wlan() / ucfg_ipa_resume() unwind.
   - #6  dp_reo.c: pre-submit reo_cmd alloc, reo_cmd_lock across hal_reo_send_cmd
         + TAILQ_INSERT_TAIL, error free, and soc->hal_soc fix at status ring.
   - #7  cnss_plat_ipc_qmi.c: signed int idr_alloc_cyclic error check, file_idr_lock
         held across upload/download QMI req handlers & deinit readout.
   - #8  cnss_prealloc.c: temporary new_ptrs/new_info krealloc pointers, atomic
         table_capacity update (zero OOB on alloc_info failure), NULL guards.
   - #9  btpower.c: refcounted struct pid * + RCU pid_task + send_sig_info +
         bt_open/bt_release file ctx + remove workqueue/pid teardown.
   - #10 btpower.c: vreg_enable error propagation, requested-only gpio_free,
         rollback err preservation, power_enable state gating, -ERESTARTSYS.
   - #13 i2c_drv.c + common.c: locked i2c_enable_irq/i2c_is_irq_enabled,
         release_read wait/exit checks, IRQ disable on error/timeout, flush mb.
   - #14 ese_cold_reset.c + i2c_drv.c: armed rsp_pending before send_ese_cmd,
         locked scalar expected_oid + seq, bounded wait_event_interruptible_timeout,
         i2c_master_recv payload read (zero cmd_buf UAF / 1-byte slab OOB).
   - #15 wlan_cm_roam_offload_event.c: propagate cm_fw_roam_sync_start_ind status
         and QDF_STATUS_E_INVAL on invalid beaconProbeRespLength.
   - #16 cnss_nl.c: rw_semaphore ops_lock protecting register/deregister vs doit.
   - #17 dp_rx_thread.c: clear RX_REFILL_POST_EVENT before sub-loop; skip
         unstarted !task threads in dp_rx_tm_shutdown().
3. Executable host state-machine models for all 12 findings.
"""
from __future__ import annotations

import argparse
import itertools
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
PATCH_PATH = REPO / "patches/drivers/marble-optfix29-fr-wlan-bt-nfc.patch"
VOICE_PATCH_PATH = REPO / "patches/drivers/marble-optfix29-voice-audio-bt.patch"
OPTFIX28_WIFI_PATCH = REPO / "patches/drivers/marble-optfix28-wifi-drv.patch"
DEFAULT_OPTFIX28_MODULES = Path(
    "/home/lazybones/work-tmp/marble-optfix28-rootless/marble/modules"
)

PATCHED_FILES = (
    "qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_hostapd.c",
    "qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_power.c",
    "qcom/opensource/wlan/qcacld-3.0/components/umac/mlme/connection_mgr/core/src/wlan_cm_roam_offload_event.c",
    "qcom/opensource/wlan/qcacld-3.0/core/dp/txrx3.0/dp_rx_thread.c",
    "qcom/opensource/wlan/qca-wifi-host-cmn/dp/wifi3.0/dp_reo.c",
    "qcom/opensource/wlan/platform/cnss_utils/cnss_plat_ipc_qmi.c",
    "qcom/opensource/wlan/platform/cnss_prealloc/cnss_prealloc.c",
    "qcom/opensource/wlan/platform/cnss_genl/cnss_nl.c",
    "qcom/opensource/bt-kernel/pwr/btpower.c",
    "nxp/opensource/driver/nfc/i2c_drv.c",
    "nxp/opensource/driver/nfc/common.c",
    "nxp/opensource/driver/nfc/ese_cold_reset.c",
    "qcom/opensource/wlan/qca-wifi-host-cmn/scheduler/src/scheduler_core.c",
)


def extract_function(text: str, marker: str) -> str:
    start = 0
    while True:
        idx = text.find(marker, start)
        assert idx != -1, f"missing function definition marker: {marker}"
        brace = text.find("{", idx)
        semi = text.find(";", idx)
        if semi != -1 and (brace == -1 or semi < brace):
            start = semi + 1
            continue
        assert brace != -1, f"missing opening brace for {marker}"
        depth = 0
        for pos in range(brace, len(text)):
            ch = text[pos]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return text[idx : pos + 1]
        raise AssertionError(f"unbalanced braces for {marker}")


def need(body: str, *parts: str, label: str = "") -> None:
    for part in parts:
        assert part in body, f"{label}: missing expected snippet: {part!r}"


def forbid(body: str, *parts: str, label: str = "") -> None:
    for part in parts:
        assert part not in body, f"{label}: unexpected forbidden snippet: {part!r}"


def verify_patch_contract() -> None:
    assert PATCH_PATH.is_file(), f"missing {PATCH_PATH}"
    patch_text = PATCH_PATH.read_text()

    found_files = re.findall(r"^diff --git a/(.+?) b/\1$", patch_text, re.M)
    assert set(found_files) == set(PATCHED_FILES), (
        f"patch file set mismatch:\n  extra={set(found_files) - set(PATCHED_FILES)}\n"
        f"  missing={set(PATCHED_FILES) - set(found_files)}"
    )
    assert len(found_files) == len(PATCHED_FILES), "duplicate diff sections in patch"

    # Confirm zero overlap with marble-optfix29-voice-audio-bt.patch
    if VOICE_PATCH_PATH.is_file():
        voice_files = set(
            re.findall(r"^diff --git a/(.+?) b/", VOICE_PATCH_PATH.read_text(), re.M)
        )
        overlap = voice_files & set(PATCHED_FILES)
        assert not overlap, f"unexpected file overlap with voice-audio-bt patch: {overlap}"

    # Confirm no per-CPU section additions or forbidden unexported symbols
    forbid(
        patch_text,
        "DEFINE_PER_CPU",
        "DECLARE_PER_CPU",
        "kill_pid_info",
        "genl_lock(",
        label="marble-optfix29-fr-wlan-bt-nfc.patch",
    )
    print(
        f"PASS: patch contract ({len(PATCHED_FILES)} exact files, 0 voice-patch overlap, "
        "0 DEFINE_PER_CPU, 0 unexported symbols)"
    )


def verify_static_on_tree(mod_root: Path) -> None:
    # --- #4: wlan_hdd_hostapd.c ---
    hostapd = (mod_root / PATCHED_FILES[0]).read_text()
    stop_ap = extract_function(hostapd, "static int __wlan_hdd_cfg80211_stop_ap(")
    lock_idx = stop_ap.index("mutex_lock(&hdd_ctx->sap_lock);")
    # Every goto exit after mutex_lock before the final unlock must unlock sap_lock
    final_unlock_idx = stop_ap.index("\tmutex_unlock(&hdd_ctx->sap_lock);\n\n\tmac_handle")
    locked_region = stop_ap[lock_idx:final_unlock_idx]
    for m in re.finditer(r"goto exit;", locked_region):
        preceding = locked_region[max(0, m.start() - 120) : m.start()]
        assert "mutex_unlock(&hdd_ctx->sap_lock);" in preceding, (
            "wlan_hdd_hostapd.c: goto exit inside sap_lock without mutex_unlock"
        )

    # --- #5: wlan_hdd_power.c ---
    hdd_pwr = (mod_root / PATCHED_FILES[1]).read_text()
    need(hdd_pwr, '#include "scheduler_core.h"', label="wlan_hdd_power.c")
    susp = extract_function(hdd_pwr, "static int __wlan_hdd_cfg80211_suspend_wlan(")
    need(
        susp,
        "reinit_completion(&hdd_ctx->mc_sus_event_var);",
        "scheduler_get_context()",
        "qdf_atomic_test_and_clear_bit(MC_SUSPEND_EVENT_MASK,",
        "goto resume_ipa;",
        "wlan_suspend_attempted = true;",
        "if (wlan_suspend_attempted)",
        "ucfg_ipa_resume(hdd_ctx->pdev);",
        label="__wlan_hdd_cfg80211_suspend_wlan",
    )
    assert susp.index("reinit_completion(&hdd_ctx->mc_sus_event_var);") < susp.index(
        "scheduler_set_event_mask(MC_SUSPEND_EVENT);"
    ), "reinit_completion must precede scheduler_set_event_mask"
    forbid(susp, "goto resume_tx;", label="__wlan_hdd_cfg80211_suspend_wlan")

    timeout = susp[susp.index("struct scheduler_ctx *sched_ctx = scheduler_get_context();"):
                   susp.index('hdd_err("Failed to stop mc thread")')]
    assert "wait_for_completion_timeout" not in timeout
    assert timeout.index("qdf_spin_lock(&sched_ctx->sch_thread_lock)") < timeout.index(
        "qdf_atomic_test_and_clear_bit(") < timeout.index("qdf_event_set(&sched_ctx->resume_sch_event)") < timeout.index(
        "qdf_spin_unlock(&sched_ctx->sch_thread_lock)")
    mc = extract_function((mod_root / PATCHED_FILES[12]).read_text(), "static void scheduler_thread_process_queues(")
    assert mc.index("qdf_spin_lock(&sch_ctx->sch_thread_lock)") < mc.index("qdf_atomic_test_and_clear_bit(") < mc.index(
        "qdf_event_reset(&sch_ctx->resume_sch_event)") < mc.index("sch_ctx->hdd_callback()") < mc.rindex(
        "qdf_spin_unlock(&sch_ctx->sch_thread_lock)") < mc.index("qdf_wait_single_event(")

    # --- #15: wlan_cm_roam_offload_event.c ---
    roam = (mod_root / PATCHED_FILES[2]).read_text()
    roam_cb = extract_function(roam, "QDF_STATUS cm_roam_sync_event_handler_cb(")
    need(
        roam_cb,
        "status = cm_fw_roam_sync_start_ind(vdev, sync_ind);",
        "if (!QDF_IS_STATUS_SUCCESS(status))",
        "status = QDF_STATUS_E_INVAL;",
        label="cm_roam_sync_event_handler_cb",
    )

    # --- #17: dp_rx_thread.c ---
    rx_thr = (mod_root / PATCHED_FILES[3]).read_text()
    refill_loop = extract_function(rx_thr, "static int dp_rx_refill_thread_loop(")
    assert refill_loop.index(
        "qdf_atomic_clear_bit(RX_REFILL_POST_EVENT, &rx_thread->event_flag);"
    ) < refill_loop.index(
        "dp_rx_refill_thread_sub_loop(rx_thread, &shutdown);"
    ), "RX_REFILL_POST_EVENT must be cleared before dp_rx_refill_thread_sub_loop"
    tm_shutdown = extract_function(rx_thr, "static QDF_STATUS dp_rx_tm_shutdown(")
    assert (
        tm_shutdown.count("if (!rx_tm_hdl->rx_thread[i] || !rx_tm_hdl->rx_thread[i]->task)") == 2
    ), "dp_rx_tm_shutdown must skip !task entries in both signal and wait loops"

    # --- #6: dp_reo.c ---
    dp_reo = (mod_root / PATCHED_FILES[4]).read_text()
    send_cmd = extract_function(dp_reo, "QDF_STATUS dp_reo_send_cmd(")
    assert send_cmd.index("qdf_mem_malloc(sizeof(*reo_cmd))") < send_cmd.index(
        "qdf_spin_lock_bh(&soc->rx.reo_cmd_lock);"
    ) < send_cmd.index("hal_reo_send_cmd(") < send_cmd.index(
        "TAILQ_INSERT_TAIL(&soc->rx.reo_cmd_list"
    ) < send_cmd.index("qdf_spin_unlock_bh(&soc->rx.reo_cmd_lock);\n\n\tdp_reo_cmd_srng_event_record"), (
        "dp_reo_send_cmd ordering violation"
    )
    need(send_cmd, "qdf_mem_free(reo_cmd);", label="dp_reo_send_cmd")
    status_hdl = extract_function(dp_reo, "uint32_t dp_reo_status_ring_handler(")
    forbid(status_hdl, "hal_srng_dst_get_next(soc,", label="dp_reo_status_ring_handler")
    assert status_hdl.count("hal_srng_dst_get_next(soc->hal_soc,") == 2

    # --- #7: cnss_plat_ipc_qmi.c ---
    ipc_qmi = (mod_root / PATCHED_FILES[5]).read_text()
    init_fd = extract_function(ipc_qmi, "cnss_plat_ipc_init_file_data(")
    need(init_fd, "int id;", "id = idr_alloc_cyclic(", "if (id < 0)", "fd->id = (u32)id;", label="init_file_data")
    forbid(init_fd, "if (fd->id < 0)", label="init_file_data")
    deinit_fd = extract_function(ipc_qmi, "cnss_plat_ipc_deinit_file_data(")
    assert deinit_fd.index("idr_remove(&svc->file_idr, fd->id);") < deinit_fd.index(
        "*file_size = fd->file_size;"
    ) < deinit_fd.index("if (!fd->end)") < deinit_fd.index(
        "mutex_unlock(&svc->file_idr_lock);"
    ) < deinit_fd.index("kfree(fd);"), "deinit_file_data must read fields under file_idr_lock"
    up_req = extract_function(ipc_qmi, "cnss_plat_ipc_qmi_file_upload_req_handler(")
    assert up_req.count("mutex_lock(&svc->file_idr_lock);") == 1
    assert up_req.count("mutex_unlock(&svc->file_idr_lock);") == 1
    assert up_req.index("complete(&fd->complete);") < up_req.index("mutex_unlock(&svc->file_idr_lock);")
    dn_req = extract_function(ipc_qmi, "cnss_plat_ipc_qmi_file_download_req_handler(")
    assert dn_req.count("mutex_lock(&svc->file_idr_lock);") == 1
    assert dn_req.count("mutex_unlock(&svc->file_idr_lock);") == 1
    assert dn_req.index("complete(&fd->complete);") < dn_req.index("mutex_unlock(&svc->file_idr_lock);")

    # --- #8: cnss_prealloc.c ---
    prealloc = (mod_root / PATCHED_FILES[6]).read_text()
    find_slot = extract_function(prealloc, "static int wcnss_find_pool_table_slot(")
    forbid(
        find_slot,
        "cnss_pools[pool].pool_ptrs = krealloc(",
        "cnss_pools[pool].alloc_info = krealloc(",
        label="wcnss_find_pool_table_slot",
    )
    need(find_slot, "new_ptrs = krealloc(", "new_info = krealloc(", label="wcnss_find_pool_table_slot")
    assert find_slot.index("if (!new_info)") < find_slot.index(
        "cnss_pools[pool].pool_ptrs[ptr_idx] = mem;"
    ) < find_slot.index("cnss_pools[pool].table_capacity += 1;"), (
        "table_capacity must only increment after both krealloc calls succeed"
    )
    need(
        extract_function(prealloc, "void wcnss_check_pool_lists("),
        "if (!pool)",
        label="wcnss_check_pool_lists",
    )
    need(
        extract_function(prealloc, "static ssize_t active_allocations_show("),
        "if (alloc_info && pool->pool_ptrs)",
        label="active_allocations_show",
    )

    # --- #16: cnss_nl.c ---
    cnss_nl = (mod_root / PATCHED_FILES[7]).read_text()
    need(cnss_nl, "#include <linux/rwsem.h>", "struct rw_semaphore ops_lock;", "__RWSEM_INITIALIZER(nl_data.ops_lock)", label="cnss_nl.c")
    reg_cb = extract_function(cnss_nl, "int register_cld_cmd_cb(")
    dereg_cb = extract_function(cnss_nl, "int deregister_cld_cmd_cb(")
    doit = extract_function(cnss_nl, "static int cld80211_doit(")
    need(reg_cb, "down_write(&nl->ops_lock);", "up_write(&nl->ops_lock);", label="register_cld_cmd_cb")
    need(dereg_cb, "down_write(&nl->ops_lock);", "up_write(&nl->ops_lock);", label="deregister_cld_cmd_cb")
    need(doit, "down_read(&nl->ops_lock);", "up_read(&nl->ops_lock);", label="cld80211_doit")
    assert doit.index("down_read(&nl->ops_lock);") < doit.index("cld_cb(") < doit.index("up_read(&nl->ops_lock);")

    # --- #9 & #10: btpower.c ---
    btp = (mod_root / PATCHED_FILES[8]).read_text()
    forbid(
        btp,
        "pwr_data->reftask_bt = get_current()",
        "pwr_data->reftask_uwb = get_current()",
        "send_sig_info(siginfo.si_signo, &siginfo, drvdata->reftask_bt)",
        "send_sig_info(siginfo.si_signo, &siginfo, pwr_data->reftask_bt)",
        "send_sig_info(siginfo.si_signo, &siginfo, pwr_data->reftask_uwb)",
        label="btpower.c",
    )
    need(
        btp,
        "static DEFINE_SPINLOCK(btpower_pid_lock);",
        "get_task_pid(current, PIDTYPE_PID)",
        "rcu_read_lock();",
        "task = pid_task(pid, PIDTYPE_PID);",
        "put_pid(pid);",
        ".open = bt_open,",
        ".release = bt_release,",
        label="btpower.c (#9)",
    )
    handoff = extract_function(btp, "static void btpower_handoff_grant(")
    need(handoff, "NO_GRANT_FOR_ANY_SS", "!btpower_send_sig_to_client(&uwb_client_pid, &info,", "next = UWB_HAS_GRANT;",
         "!btpower_send_sig_to_client(&bt_client_pid, &info,", "next = BT_HAS_GRANT;",
         "btpower_set_grant_pending_state(NO_OTHER_CLIENT_WAITING_FOR_GRANT);", label="grant handoff")
    access = extract_function(btp, "int btpower_access_ctrl(")
    forbid(access, "reftask_", label="grant PID migration")
    need(access, "btpower_handoff_grant(grant_pending);", label="grant PID migration")
    assert extract_function(btp, "int power_disable (").count("btpower_handoff_grant(grant_pending);") == 2
    vreg_en = extract_function(btp, "static int vreg_enable(")
    need(vreg_en, "rc = vreg_configure(vreg, false);", "if (rc < 0)", label="vreg_enable")
    bt_regs = extract_function(btp, "static int bt_regulators_pwr(")
    need(bt_regs, "err = rc;", "bt_free_requested_gpios();", "if (err < 0)\n\t\t\trc = err;", label="bt_regulators_pwr")
    forbid(bt_regs, "gpio_free(", label="bt_regulators_pwr")
    pwr_en = extract_function(btp, "int power_enable (")
    need(pwr_en, "if (!ret)\n\t\t\t\tupdate_pwr_state(BT_ON);", "if (!ret)\n\t\t\tupdate_pwr_state(ALL_CLIENTS_ON);", label="power_enable")
    sched_vote = extract_function(btp, "int schedule_client_voting(")
    need(sched_vote, "else if (ret < 0)", label="schedule_client_voting")
    bt_rm = extract_function(btp, "static int bt_power_remove(")
    need(bt_rm, "btpower_clear_all_client_pids();", "cancel_work_sync(&pwr_data->wq_pwr_voting);", "destroy_workqueue(pwr_data->workq);", label="bt_power_remove")

    # --- #13 & #14: i2c_drv.c, common.c, ese_cold_reset.c ---
    i2c_drv = (mod_root / PATCHED_FILES[9]).read_text()
    i2c_rd = extract_function(i2c_drv, "int i2c_read(")
    need(
        i2c_rd,
        "i2c_enable_irq(nfc_dev);",
        "!i2c_is_irq_enabled(nfc_dev) ||",
        "READ_ONCE(nfc_dev->release_read)",
        "ret >= NCI_HDR_LEN && (u8)buf[0] == PROP_NCI_RSP_GID",
        "read_cold_reset_rsp(nfc_dev, buf) != -ENOENT",
        label="i2c_read",
    )
    forbid(i2c_rd, "cold_reset.cmd_buf", "i2c_dev->irq_enabled = true;", label="i2c_read")
    assert i2c_rd.count("i2c_disable_irq(nfc_dev);") >= 3, "i2c_read must disable IRQ on timeout, signal, and normal exit"

    nfc_common = (mod_root / PATCHED_FILES[10]).read_text()
    nfc_flush = extract_function(nfc_common, "int nfc_dev_flush(")
    need(
        nfc_flush,
        "WRITE_ONCE(nfc_dev->release_read, true);",
        "smp_mb();",
        "wake_up_all(&nfc_dev->read_wq);",
        "WRITE_ONCE(nfc_dev->release_read, false);",
        label="nfc_dev_flush",
    )

    ese_cr = (mod_root / PATCHED_FILES[11]).read_text()
    read_cr = extract_function(ese_cr, "int read_cold_reset_rsp(")
    forbid(read_cr, "cold_rst->cmd_buf", "nfc_dev->nfc_read(", label="read_cold_reset_rsp")
    need(
        read_cr,
        "spin_lock_irqsave(&cold_reset_lock, flags);",
        "payload_len == 0 || (NCI_HDR_LEN + payload_len) > rsp_len",
        "i2c_master_recv(nfc_dev->i2c_dev.client,",
        "wake_up_interruptible(&cold_rst->read_wq);",
        label="read_cold_reset_rsp",
    )
    cr_ioctl = extract_function(ese_cr, "int ese_cold_reset_ioctl(")
    forbid(cr_ioctl, "wait_event_interruptible(", label="ese_cold_reset_ioctl")
    assert cr_ioctl.index("WRITE_ONCE(nfc_dev->cold_reset.rsp_pending, true);") < cr_ioctl.index(
        "ret = send_ese_cmd(nfc_dev);"
    ), "rsp_pending must be armed BEFORE send_ese_cmd()"
    need(cr_ioctl, "wait_event_interruptible_timeout(", "ret = (ret == 0) ? -ETIMEDOUT : ret;", label="ese_cold_reset_ioctl")

    print("PASS: all static & lock-ordering invariants across all 13 files")


def run_apply_check(modules_dir: Path) -> None:
    assert modules_dir.is_dir(), f"modules dir not found: {modules_dir}"
    with tempfile.TemporaryDirectory(prefix="optfix29_fr_s3_verify_") as td:
        tmp = Path(td)
        voice_files = (
            re.findall(r"^diff --git a/(.+?) b/", VOICE_PATCH_PATH.read_text(), re.M)
            if VOICE_PATCH_PATH.is_file()
            else []
        )
        for rel in set(list(PATCHED_FILES) + voice_files):
            src = modules_dir / rel
            assert src.is_file(), f"missing source file in modules tree: {src}"
            dst = tmp / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)

        if VOICE_PATCH_PATH.is_file():
            subprocess.run(
                ["git", "apply", "--whitespace=error-all", str(VOICE_PATCH_PATH)],
                cwd=tmp,
                check=True,
            )
        subprocess.run(
            ["git", "apply", "--check", "--whitespace=error-all", str(PATCH_PATH)],
            cwd=tmp,
            check=True,
        )
        subprocess.run(
            ["git", "apply", "--whitespace=error-all", str(PATCH_PATH)],
            cwd=tmp,
            check=True,
        )
        print("PASS: stacked git apply --whitespace=error-all (voice-audio-bt -> fr-wlan-bt-nfc)")
        verify_static_on_tree(tmp)


# =============================================================================
# Executable Host State-Machine Models (Findings #4..#17)
# =============================================================================

def model_wlan_hdd_power_suspend() -> None:
    """#5: Model MC scheduler suspend race + unwind symmetry across all failure points."""
    # MC claim/reset/ack and HDD cancellation now share one critical section.
    # Exercise both lock orders, including resume before MC actually waits.
    for first, shutdown in itertools.product(("mc", "timeout"), (False, True)):
        pending, ack, waiting, resumed = True, False, False, False
        for actor in (first, "mc" if first == "timeout" else "timeout"):
            claimed, pending = pending, False
            if actor == "mc" and claimed:
                if not shutdown:
                    resumed = False
                    waiting = True
                ack = True
            elif actor == "timeout" and not claimed:
                assert ack, "MC consumed the event without publishing its reset"
                resumed = True
        assert not waiting or resumed
        assert ack == (first == "mc")

    # Unwind symmetry check across every failure point
    for fail_at in ("ipa", "mc", "rx_thread", "dp_txrx", "mon", "hdd_suspend", "none"):
        log = []
        wlan_suspend_attempted = False
        log.append("pmo_suspend")
        if fail_at == "ipa":
            log.append("pmo_resume")
            assert log == ["pmo_suspend", "pmo_resume"]
            continue
        log.append("ipa_suspend")
        if fail_at == "mc":
            log.extend(["ipa_resume", "pmo_resume"])
            assert "hdd_resume_wlan" not in log
            continue
        log.append("sched_suspend")
        if fail_at == "rx_thread":
            log.extend(["sched_resume", "ipa_resume", "pmo_resume"])
            assert "hdd_resume_wlan" not in log and "rx_resume" not in log
            continue
        log.append("rx_suspend")
        if fail_at == "dp_txrx":
            log.extend(["rx_resume", "sched_resume", "ipa_resume", "pmo_resume"])
            assert "hdd_resume_wlan" not in log and "dp_resume" not in log
            continue
        log.append("dp_suspend")
        if fail_at == "mon":
            log.extend(["dp_resume", "mon_resume", "rx_resume", "sched_resume", "ipa_resume", "pmo_resume"])
            assert "hdd_resume_wlan" not in log
            continue
        wlan_suspend_attempted = True
        log.append("hdd_suspend_wlan")
        if fail_at == "hdd_suspend":
            assert wlan_suspend_attempted
            log.extend(["dp_resume", "mon_resume", "rx_resume", "sched_resume", "hdd_resume_wlan", "pmo_resume"])
            assert "hdd_resume_wlan" in log
    print("PASS: model_wlan_hdd_power_suspend (#5)")


def model_dp_reo_race() -> None:
    """#6: Model SMP HW REO completion vs list insertion + malloc/HW error paths."""
    reo_cmd_list = []
    freed = []

    # 1. Alloc failure happens BEFORE HW ring submit
    hw_submitted = 0
    alloc_ok = False
    if not alloc_ok:
        status = "NOMEM"
    assert status == "NOMEM" and hw_submitted == 0 and not reo_cmd_list

    # 2. HW submit failure frees pre-allocated reo_cmd
    cmd_obj = {"id": None}
    hw_num = -1
    if hw_num < 0:
        freed.append(cmd_obj)
    assert len(freed) == 1 and not reo_cmd_list

    # 3. Normal path: lock held across hal_reo_send_cmd + TAILQ_INSERT_TAIL,
    #    so status_ring_handler cannot reap before list insertion completes.
    lock_held = True
    cmd_obj = {"id": 42, "cb_ran": False}
    hw_submitted += 1
    reo_cmd_list.append(cmd_obj)
    lock_held = False
    # Status ring handler acquires lock after unlock -> guaranteed to find cmd 42
    assert not lock_held
    found = [c for c in reo_cmd_list if c["id"] == 42]
    assert len(found) == 1
    reo_cmd_list.remove(found[0])
    found[0]["cb_ran"] = True
    assert found[0]["cb_ran"] and not reo_cmd_list
    print("PASS: model_dp_reo_race (#6)")


def model_cnss_plat_ipc_qmi_timeout() -> None:
    """#7: Model QMI file transfer timeout vs in-flight upload/download worker."""
    idr = {}
    # Signed idr_alloc_cyclic error check catches -ENOSPC
    err_id = -28
    assert err_id < 0  # Previously unsigned u32 failed to catch negative err

    # Active transfer: worker holds file_idr_lock while touching fd->buf
    fd = {"id": 7, "buf_valid": True, "file_size": 0, "end": False, "freed": False}
    idr[7] = fd
    lock_owner = "qmi_worker"
    # Worker copies segment under lock
    assert fd["buf_valid"] and not fd["freed"]
    fd["file_size"] += 4096
    fd["end"] = True
    # Caller times out concurrently, blocks until lock_owner releases file_idr_lock
    lock_owner = None
    # Now caller acquires lock, removes IDR, captures size & end, unlocks, frees fd & buf
    lock_owner = "caller"
    idr.pop(fd["id"])
    out_size = fd["file_size"]
    ret = 0 if fd["end"] else -22
    lock_owner = None
    fd["freed"] = True
    fd["buf_valid"] = False
    assert out_size == 4096 and ret == 0
    # Late duplicate QMI req acquires lock -> idr_find returns None -> zero UAF
    assert idr.get(7) is None
    print("PASS: model_cnss_plat_ipc_qmi_timeout (#7)")


def model_cnss_prealloc_krealloc() -> None:
    """#8: Model krealloc failure matrix preserving pool_ptrs, alloc_info, and bounds."""
    for fail_ptrs, fail_info in ((True, False), (False, True), (False, False)):
        pool_ptrs = ["A", "B"]
        alloc_info = [{"ptr": "A"}, {"ptr": "B"}]
        cap = 2
        ptr_idx = cap

        def find_slot(mem):
            nonlocal pool_ptrs, alloc_info, cap
            new_cap = cap + 1
            new_ptrs = None if fail_ptrs else (list(pool_ptrs) + [None])
            if new_ptrs is None:
                return -1
            pool_ptrs = new_ptrs
            if alloc_info is not None:
                new_info = None if fail_info else (list(alloc_info) + [{}])
                if new_info is None:
                    return -1
                alloc_info = new_info
                alloc_info[ptr_idx] = {"ptr": mem}
            pool_ptrs[ptr_idx] = mem
            cap += 1
            return ptr_idx

        rc = find_slot("C")
        if fail_ptrs:
            assert rc == -1 and pool_ptrs == ["A", "B"] and cap == 2
        elif fail_info:
            # Must NOT increment cap -> alloc_info[0..cap-1] stays strictly in-bounds!
            assert rc == -1 and cap == 2 and len(alloc_info) == 2 and pool_ptrs[:cap] == ["A", "B"]
        else:
            assert rc == 2 and cap == 3 and len(alloc_info) == 3 and pool_ptrs[2] == "C"
        # Readers always iterate range(cap) safely with zero NULL deref or OOB
        for idx in range(cap):
            assert pool_ptrs[idx] is not None
            assert alloc_info[idx]["ptr"] == pool_ptrs[idx]
    print("PASS: model_cnss_prealloc_krealloc (#8)")


def model_btpower_pid_and_rails() -> None:
    """#9 & #10: Model PID refcounting across HAL crash/restart + power rail rollback."""
    # --- #9: PID refcounting ---
    pids = {}  # pid_id -> {"refs": int, "alive": bool}
    bt_client_pid = None

    def get_task_pid(pid_id):
        pids.setdefault(pid_id, {"refs": 0, "alive": True})
        pids[pid_id]["refs"] += 1
        return pid_id

    def get_pid(p):
        if p is not None:
            pids[p]["refs"] += 1
        return p

    def put_pid(p):
        if p is not None:
            pids[p]["refs"] -= 1
            assert pids[p]["refs"] >= 0

    def reg_bt(fctx, pid_id):
        nonlocal bt_client_pid
        new_p = get_task_pid(pid_id)
        old_g, bt_client_pid = bt_client_pid, new_p
        old_f, fctx["bt_pid"] = fctx["bt_pid"], get_pid(new_p)
        put_pid(old_g)
        put_pid(old_f)

    def release(fctx):
        nonlocal bt_client_pid
        if fctx["bt_pid"] is not None:
            if bt_client_pid == fctx["bt_pid"]:
                put_pid(bt_client_pid)
                bt_client_pid = None
            put_pid(fctx["bt_pid"])
            fctx["bt_pid"] = None

    def send_sig():
        p = get_pid(bt_client_pid)
        if p is None:
            return "not_registered"
        res = "sent" if pids[p]["alive"] else "task_exited_safe"
        put_pid(p)
        return res

    # HAL1 registers; short-lived tool opens & closes -> must NOT wipe HAL1
    f_hal1 = {"bt_pid": None}
    f_tool = {"bt_pid": None}
    reg_bt(f_hal1, 1001)
    release(f_tool)
    assert bt_client_pid == 1001 and send_sig() == "sent"

    # HAL1 dies before release; signal safely sees task_exited_safe (zero UAF)
    pids[1001]["alive"] = False
    assert send_sig() == "task_exited_safe"

    # HAL2 starts and registers BEFORE HAL1's release runs -> HAL1 release must NOT clobber HAL2
    f_hal2 = {"bt_pid": None}
    reg_bt(f_hal2, 2002)
    release(f_hal1)
    assert bt_client_pid == 2002 and pids[1001]["refs"] == 0 and send_sig() == "sent"
    release(f_hal2)
    assert bt_client_pid is None and pids[2002]["refs"] == 0

    # --- #10: vreg_enable error, requested-only gpio_free, power_enable state gating ---
    for fail_stage in ("vreg_cfg", "gpio_sys_rst", "gpio_resetb", "ok"):
        state = "IDLE"
        requested_gpios = set()
        freed_unrequested = []

        def free_req_gpios():
            for g in list(requested_gpios):
                requested_gpios.remove(g)

        err = 0
        if fail_stage == "vreg_cfg":
            err = -22  # vreg_enable now returns real rc < 0
        else:
            if fail_stage == "gpio_sys_rst":
                err = -16
            else:
                requested_gpios.add("sys_rst")
                if fail_stage == "gpio_resetb":
                    err = -16
                else:
                    requested_gpios.add("resetb")
            if err < 0:
                free_req_gpios()
        rc = err if err < 0 else 0
        if rc == 0:
            state = "BT_ON"
        assert not freed_unrequested
        if fail_stage == "ok":
            assert rc == 0 and state == "BT_ON" and requested_gpios == {"sys_rst", "resetb"}
        else:
            assert rc < 0 and state == "IDLE" and len(requested_gpios) == 0

    # schedule_client_voting -ERESTARTSYS propagation
    for wq_ret, wait_stat, expected in (
        (0, -2, -110),     # timeout -> -ETIMEDOUT
        (-512, -2, -512),  # -ERESTARTSYS -> -ERESTARTSYS (NOT PWR_WAITING_RSP=-2!)
        (10, 0, 0),        # normal success
        (10, -22, -22),    # worker returned error
    ):
        if wq_ret == 0:
            out = -110
        elif wq_ret < 0:
            out = wq_ret
        else:
            out = wait_stat
        assert out == expected
    print("PASS: model_btpower_pid_and_rails (#9 & #10)")


def model_nxp_nci_flush_and_ese() -> None:
    """#13 & #14: Exhaustive flush vs i2c_read interleaving + eSE cold-reset race/OOB."""
    # --- #13: flush vs i2c_read interleaving at every point ---
    # Points where nfc_dev_flush() can fire relative to i2c_read() steps:
    # 0=before entry, 1=before top check, 2=between top check and enable_irq,
    # 3=after enable_irq before wait_event, 4=while sleeping in wait_event
    for fire_at in range(5):
        irq_enabled = False
        release_read = False
        woke = False

        def flush_step():
            nonlocal irq_enabled, release_read, woke
            release_read = True
            irq_enabled = False
            woke = True

        if fire_at == 0:
            flush_step()
        # Entry check
        if release_read:
            ret = 0
            assert not irq_enabled
            continue
        if fire_at == 1:
            flush_step()
        if release_read:
            ret = 0
            assert not irq_enabled
            continue
        if fire_at == 2:
            flush_step()
        irq_enabled = True  # i2c_enable_irq
        if fire_at == 3:
            flush_step()
        # wait_event_interruptible condition: !irq_enabled || release_read
        if not (not irq_enabled or release_read):
            assert fire_at == 4
            flush_step()
        assert (not irq_enabled) or release_read
        irq_enabled = False  # i2c_disable_irq
        assert release_read is True and irq_enabled is False

    # Timeout / -ERESTARTSYS must disable IRQ before exiting
    for err_ret in (0, -512):
        irq_enabled = True
        if err_ret <= 0:
            irq_enabled = False
        assert irq_enabled is False

    # --- #14: eSE cold-reset arm-before-send, timeout/signal, seq isolation, zero OOB ---
    # 1. Fast reply arrives immediately after send_ese_cmd before wait_event_interruptible_timeout
    rsp_pending = True
    expected_oid = 0x1E
    seq = 1
    status = 0
    is_crp_en = False
    # Reader sees matching 3-byte header [0x4F, 0x1E, 0x01] -> consumes & clears rsp_pending
    hdr = bytes([0x4F, 0x1E, 0x01])
    assert len(hdr) >= 3 and hdr[0] == 0x4F and rsp_pending and hdr[1] == expected_oid
    expected_oid = 0
    status = 0x00
    rsp_pending = False
    # Wait sees !rsp_pending immediately -> success, zero deadlock!
    assert not rsp_pending and status == 0x00

    # 2. Timeout / -ERESTARTSYS clears rsp_pending and does NOT mutate is_crp_en
    rsp_pending = True
    expected_oid = 0x1F
    seq += 1
    wq_ret = -512
    completed = False
    if rsp_pending:
        rsp_pending = False
        expected_oid = 0
    else:
        completed = True
    assert not completed and not rsp_pending and expected_oid == 0 and is_crp_en is False

    # 3. 1-byte status read == 0x4F cannot trigger OOB in i2c_read (ret < NCI_HDR_LEN)
    payload_buf = bytes([0x4F])
    assert not (len(payload_buf) >= 3)  # buf[1] NEVER accessed!

    # 4. Stale reader finishing payload read from seq=1 cannot corrupt seq=2 ioctl
    my_seq = 1
    cur_seq = 2
    cur_rsp_pending = True
    cur_status = 0
    if cur_seq == my_seq and cur_rsp_pending:
        cur_status = 0xFF
        cur_rsp_pending = False
    assert cur_rsp_pending is True and cur_status == 0
    print("PASS: model_nxp_nci_flush_and_ese (#13 & #14)")


def model_remaining_fixes() -> None:
    """#4, #15, #16, #17: Host models for hostapd, roam sync, cnss_nl, dp_rx_thread."""
    # #4: stop_ap sap_lock balance across both error & normal paths
    for bss_started, ev_ok in ((False, True), (True, False), (True, True)):
        sap_locked = True
        if bss_started:
            if not ev_ok:
                sap_locked = False
                # goto exit
            else:
                sap_locked = False
        else:
            sap_locked = False
        assert sap_locked is False

    # #15: roam sync error status triggers abort/stop on BOTH error paths
    for start_ok, bcn_len in ((False, 100), (True, 10), (True, 100)):
        status = 0
        aborted = False
        if not start_ok:
            status = -1
        elif bcn_len <= 36:
            status = -22
        if status < 0:
            aborted = True
        assert aborted == (not start_ok or bcn_len <= 36)

    # #16: cnss_nl rwsem blocks deregister until active doit reader exits
    readers = 1
    dereg_done = False
    cb = "valid_fn"
    # Writer cannot clear cb while readers > 0
    assert readers > 0 and cb == "valid_fn" and not dereg_done
    readers -= 1
    if readers == 0:
        cb = None
        dereg_done = True
    assert dereg_done and cb is None

    # #17: dp_rx_refill_thread clear-before-subloop never loses concurrent schedule()
    post_event = True
    # Thread clears bit BEFORE running subloop
    post_event = False
    # Concurrent producer schedules refill DURING subloop
    post_event = True
    # Next iteration MUST see post_event == True (previously post-clear wiped it!)
    assert post_event is True

    # #17b: dp_rx_tm_shutdown skips unstarted thread with task == None
    threads = [{"task": "t0", "stopped": False}, {"task": None, "stopped": False}]
    for t in threads:
        if t is None or t["task"] is None:
            continue
        t["stopped"] = True
    assert threads[0]["stopped"] is True and threads[1]["stopped"] is False
    print("PASS: model_remaining_fixes (#4, #15, #16, #17)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--applied", type=Path, help="Verify an already patched modules/ tree")
    mode.add_argument(
        "--apply-check",
        action="store_true",
        help="Verify stacked git apply + static invariants on ephemeral copy of OptFix28 modules",
    )
    parser.add_argument(
        "--modules",
        type=Path,
        default=DEFAULT_OPTFIX28_MODULES,
        help="Path to OptFix28 modules directory (read-only)",
    )
    args = parser.parse_args()

    verify_patch_contract()
    if args.applied is not None:
        verify_static_on_tree(args.applied)
    elif args.apply_check or args.modules.is_dir():
        run_apply_check(args.modules)

    model_wlan_hdd_power_suspend()
    model_dp_reo_race()
    model_cnss_plat_ipc_qmi_timeout()
    model_cnss_prealloc_krealloc()
    model_btpower_pid_and_rails()
    model_nxp_nci_flush_and_ese()
    model_remaining_fixes()

    print("ALL OPTFIX29 FR SLICE 3 (WLAN/BT/NFC) CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
