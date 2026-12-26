#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, and host state-machine verification for OptFix28 WiFi fixes.

Validates:
1. Repo wiring: patches/drivers/marble-optfix28-wifi-drv.patch,
   patches/kernel/marble-optfix28-wifi-core.patch, ci/marble-sources.sh,
   config/platform-build-plan.json, and ci/marble-verify.py (MODNAME=qca6490).
2. All OptFix28 driver & kernel invariants (either against patches or against
   applied --src / --modules trees).
3. Executable host state-machine models for:
   - CNSS2 <-> HDD SSR recovery (`osif_psoc_sync` pairing, failed `reinit()`
     non-double-shutdown + next-recovery retry, FW-boot timeout / powerup fail
     `CNSS_RECOVERY_ABORT` unwind + `/dev/wlan "ON"` recovery).
   - `hal_reg_write_work` delayed-write queue drain on `prevent_l1` failure.
   - `hif_force_wake_request` / `hif_force_wake_release` RTPM & MHI refcount balance.
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]


def extract_function(text: str, marker: str) -> str:
    idx = text.find(marker)
    assert idx != -1, f"missing function marker: {marker}"
    brace = text.find("{", idx)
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


def verify_repo_wiring() -> None:
    drv_patch = REPO / "patches/drivers/marble-optfix28-wifi-drv.patch"
    kern_patch = REPO / "patches/kernel/marble-optfix28-wifi-core.patch"
    sources_sh = (REPO / "ci/marble-sources.sh").read_text()
    verify_py = (REPO / "ci/marble-verify.py").read_text()
    plan = json.loads((REPO / "config/platform-build-plan.json").read_text())

    assert drv_patch.is_file(), f"missing {drv_patch}"
    assert kern_patch.is_file(), f"missing {kern_patch}"

    # Verify both OptFix28 patches are wired in ci/marble-sources.sh after OptFix27
    drv_idx_27 = sources_sh.index("patches/drivers/marble-optfix27-drv.patch")
    drv_idx_28 = sources_sh.index("patches/drivers/marble-optfix28-wifi-drv.patch")
    assert drv_idx_28 > drv_idx_27, "optfix28 driver patch must apply after optfix27-drv"

    kern_idx_27 = sources_sh.index("patches/kernel/marble-optfix27-mm-net.patch")
    kern_idx_28 = sources_sh.index("patches/kernel/marble-optfix28-wifi-core.patch")
    assert kern_idx_28 > kern_idx_27, "optfix28 kernel patch must apply after optfix27-mm-net"

    # Verify MODNAME=qca6490 alignment across platform-build-plan.json and ci/marble-verify.py
    qcacld_entries = [
        b for b in plan.get("historical_build_order", [])
        if b.get("path") == "qcom/opensource/wlan/qcacld-3.0"
    ]
    assert len(qcacld_entries) == 1, f"expected 1 qcacld-3.0 build entry, got {len(qcacld_entries)}"
    qcacld = qcacld_entries[0]
    assert "MODNAME=qca6490" in qcacld["command"], "platform-build-plan.json must set MODNAME=qca6490"
    assert "MODNAME=qca_cld3_qca6490" not in qcacld["command"], "stale MODNAME=qca_cld3_qca6490 in build plan"
    assert qcacld["modules"] == ["qca6490.ko"], f"unexpected qcacld modules list: {qcacld['modules']}"

    need(
        verify_py,
        '"qca6490.ko"',
        '"qca_cld3_qca6490.ko": "qca6490.ko"',
        label="ci/marble-verify.py",
    )
    forbid(verify_py, 'by_name["qca_cld3_qca6490.ko"]', label="ci/marble-verify.py")

    # Sanity-check patch diff headers and key hunks
    drv_text = drv_patch.read_text()
    for rel in (
        "qcom/opensource/wlan/platform/inc/cnss2.h",
        "qcom/opensource/wlan/platform/cnss2/main.c",
        "qcom/opensource/wlan/platform/cnss2/pci.c",
        "qcom/opensource/wlan/qcacld-3.0/core/pld/inc/pld_common.h",
        "qcom/opensource/wlan/qcacld-3.0/core/pld/src/pld_pcie.c",
        "qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_driver_ops.c",
        "qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_main.c",
        "qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_object_manager.c",
        "qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_object_manager.h",
        "qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_p2p.c",
        "qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_power.c",
        "qcom/opensource/wlan/qcacld-3.0/components/mlme/dispatcher/inc/cfg_mlme_fe_wlm.h",
        "qcom/opensource/wlan/qca-wifi-host-cmn/os_if/linux/scan/src/wlan_cfg80211_scan.c",
        "qcom/opensource/wlan/qca-wifi-host-cmn/umac/scan/dispatcher/src/wlan_scan_ucfg_api.c",
        "qcom/opensource/wlan/qca-wifi-host-cmn/hal/wifi3.0/hal_srng.c",
        "qcom/opensource/wlan/qca-wifi-host-cmn/hif/src/pcie/if_pci.c",
    ):
        assert f"diff --git a/{rel} b/{rel}" in drv_text, f"missing file in drv patch: {rel}"

    kern_text = kern_patch.read_text()
    for rel in (
        "net/wireless/core.c",
        "drivers/bus/mhi/host/main.c",
        "drivers/bus/mhi/host/pm.c",
        "drivers/bus/mhi/host/misc.c",
        "drivers/pci/controller/pci-msm.c",
    ):
        assert f"diff --git a/{rel} b/{rel}" in kern_text, f"missing file in kern patch: {rel}"

    # Verify key symbols exist in patch additions
    need(
        drv_text,
        "+void hdd_cleanup_scan_queue_safe(",
        "+static void hdd_netdev_going_down_scan_cleanup(",
        "+static void hdd_soc_recovery_abort(",
        "+\tCNSS_RECOVERY_ABORT,",
        "+\tPLD_FW_RECOVERY_ABORT,",
        "+\tcds_set_recovery_in_progress(false);",
        "+\t\t\twlan_scan_psoc_set_enable(psoc, REASON_SUSPEND);",
        "+\t\tucfg_scan_psoc_set_enable(hdd_ctx->psoc, REASON_SUSPEND);",
        "+\t\t\t\twlan_cfg80211_scan_done(netdev, req, true);",
        "+\t\tosif_vdev_sync_register(wdev->netdev, vdev_sync);",
        "+\t\t\tsrng->reg_write_in_progress = false;",
        "+\t\thif_pm_runtime_put(hif_handle, RTPM_ID_HIF_FORCE_WAKE);",
        "+\t\tpld_force_wake_release(scn->qdf_dev->dev);",
        "+\t\t\t\t\tcnss_schedule_recovery(",
        label="marble-optfix28-wifi-drv.patch",
    )
    need(
        kern_text,
        "+		if (rdev->scan_msg)",
        "+			wiphy_work_queue(&rdev->wiphy, &rdev->scan_done_wk);",
        "+			mhi_cntrl->status_cb(mhi_cntrl, MHI_CB_SYS_ERROR);",
        "+static void mhi_reg_write_drain_locked(",
        "+		mutex_lock(&pcie_drv->rpmsg_lock);",
        "+	if (gpio_is_valid(dev->gpio[MSM_PCIE_GPIO_EP].num))",
        label="marble-optfix28-wifi-core.patch",
    )
    print("PASS: repo wiring, patch headers, and MODNAME=qca6490 alignment")


def verify_applied_modules(modules_root: Path) -> None:
    def read(rel: str) -> str:
        path = modules_root / rel
        assert path.is_file(), f"missing {path}"
        return path.read_text()

    # 1. NETDEV_GOING_DOWN & scan_block_cb & WLM cleanup
    hdd_main = read("qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_main.c")
    notifier_inner = extract_function(hdd_main, "static int __hdd_netdev_notifier_call(")
    need(
        notifier_inner,
        "if (cds_is_driver_recovering() || cds_is_driver_in_bad_state())",
        "if (state == NETDEV_GOING_DOWN)",
        "hdd_cleanup_scan_queue_safe(hdd_ctx, net_dev);",
        "if (vdev) {",
        label="__hdd_netdev_notifier_call",
    )
    forbid(notifier_inner, "if (!vdev)\n\t\t\tbreak;", label="__hdd_netdev_notifier_call")

    notifier_outer = extract_function(hdd_main, "static int hdd_netdev_notifier_call(")
    need(
        notifier_outer,
        "if (state == NETDEV_GOING_DOWN)",
        "hdd_netdev_going_down_scan_cleanup(net_dev);",
        label="hdd_netdev_notifier_call",
    )

    scan_block_cb = extract_function(hdd_main, "static void wlan_hdd_cfg80211_scan_block_cb(")
    assert scan_block_cb.count("wlan_hdd_cfg80211_scan_block(adapter);") == 2, (
        "wlan_hdd_cfg80211_scan_block_cb must also drain blocked scans when osif_vdev_sync_op_start fails"
    )

    wlm_def = extract_function(hdd_main, "static void hdd_set_adapter_wlm_def_level(")
    need(wlm_def, "if (hdd_get_multi_client_ll_support(adapter))", label="hdd_set_adapter_wlm_def_level")
    forbid(wlm_def, "&& !reset", label="hdd_set_adapter_wlm_def_level")

    # 1B. scan_done_callback vdev ref failure & cleanup_scan_queue NULL guard
    cfg_scan = read("qcom/opensource/wlan/qca-wifi-host-cmn/os_if/linux/scan/src/wlan_cfg80211_scan.c")
    scan_done_cb = extract_function(cfg_scan, "static void wlan_cfg80211_scan_done_callback(")
    need(
        scan_done_cb,
        "if (source == NL_SCAN) {",
        "wlan_cfg80211_scan_done(netdev, req, true);",
        label="wlan_cfg80211_scan_done_callback",
    )
    cleanup_q = extract_function(cfg_scan, "void wlan_cfg80211_cleanup_scan_queue(")
    need(cleanup_q, "if (!osif_priv || !osif_priv->osif_scan)", label="wlan_cfg80211_cleanup_scan_queue")

    # 1C. wlan_hdd_del_virtual_intf preserves vdev_sync on error
    hdd_p2p = read("qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_p2p.c")
    del_vif = extract_function(hdd_p2p, "int wlan_hdd_del_virtual_intf(")
    need(
        del_vif,
        "adapter->delete_in_progress = false;",
        "osif_vdev_sync_register(wdev->netdev, vdev_sync);",
        "osif_vdev_sync_trans_stop(vdev_sync);",
        label="wlan_hdd_del_virtual_intf",
    )
    assert del_vif.index("osif_vdev_sync_register") < del_vif.index("osif_vdev_sync_destroy")

    # 1A locking. hdd_pdev_scan_lock serializes pdev publish/teardown vs cleanup
    objmgr = read("qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_object_manager.c")
    need(
        objmgr,
        "static DEFINE_MUTEX(hdd_pdev_scan_lock);",
        "void hdd_cleanup_scan_queue_safe(",
        label="wlan_hdd_object_manager.c",
    )

    # 2. SSR recovery bugs (cnss2/pci.c, cnss2/main.c, wlan_hdd_driver_ops.c, pld)
    cnss_pci = read("qcom/opensource/wlan/platform/cnss2/pci.c")
    call_probe = extract_function(cnss_pci, "int cnss_pci_call_driver_probe(")
    idx_err = call_probe.index("Failed to reinit host driver")
    idx_clear = call_probe.index("clear_bit(CNSS_DRIVER_RECOVERY_SHUTDOWN")
    assert idx_clear > idx_err, "CNSS_DRIVER_RECOVERY_SHUTDOWN must be cleared AFTER reinit() error check"

    rddm_to = extract_function(cnss_pci, "static void cnss_dev_rddm_timeout_hdlr(")
    need(
        rddm_to,
        "bool was_link_down = pci_priv->pci_link_down_ind;",
        "int host_sol = cnss_get_host_sol_value(pci_priv->plat_priv);",
        "else if (host_sol < 0)",
        "cnss_start_rddm_timer(pci_priv);",
        "CNSS_REASON_TIMEOUT",
        label="cnss_dev_rddm_timeout_hdlr",
    )

    cnss_main = read("qcom/opensource/wlan/platform/cnss2/main.c")
    abort_fn = extract_function(cnss_main, "static void cnss_abort_failed_recovery(")
    assert abort_fn.index("CNSS_RECOVERY_ABORT") < abort_fn.index("clear_bit(CNSS_DRIVER_RECOVERY,"), (
        "CNSS_RECOVERY_ABORT must notify host driver before clearing CNSS_DRIVER_RECOVERY"
    )
    need(
        abort_fn,
        "clear_bit(CNSS_DRIVER_RECOVERY_SHUTDOWN, &plat_priv->driver_state);",
        "clear_bit(CNSS_DEV_ERR_NOTIFY, &plat_priv->driver_state);",
        label="cnss_abort_failed_recovery",
    )
    fw_ready = extract_function(cnss_main, "static int cnss_fw_ready_hdlr(")
    assert fw_ready.count("cnss_abort_failed_recovery(plat_priv, ret, false);") == 2, (
        "cnss_fw_ready_hdlr must call cnss_abort_failed_recovery(plat_priv, ret, false) on both error exits"
    )
    drv_rec = extract_function(cnss_main, "static int cnss_driver_recovery_hdlr(")
    need(
        drv_rec,
        "cnss_abort_failed_recovery(plat_priv, -ETIMEDOUT, true);",
        "!test_bit(CNSS_DRIVER_PROBED, &plat_priv->driver_state)",
        "test_bit(CNSS_DRIVER_LOADING, &plat_priv->driver_state)",
        "test_bit(CNSS_DRIVER_IDLE_RESTART,",
        "test_bit(CNSS_IN_COLD_BOOT_CAL,",
        label="cnss_driver_recovery_hdlr",
    )
    pci_reset = extract_function(cnss_main, "static int cnss_pci_reset_set(")
    need(pci_reset, "!plat_priv->power_up_error", label="cnss_pci_reset_set")

    drv_ops = read("qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_driver_ops.c")
    reinit_inner = extract_function(drv_ops, "static int __hdd_soc_recovery_reinit(")
    unlock_idx = reinit_inner.index("unlock:")
    unlock_tail = reinit_inner[unlock_idx:]
    need(
        unlock_tail,
        "cds_set_driver_in_bad_state(true);",
        "cds_set_recovery_in_progress(false);",
        "hdd_start_complete(errno);",
        label="__hdd_soc_recovery_reinit unlock",
    )
    abort_hdd = extract_function(drv_ops, "static void hdd_soc_recovery_abort(")
    need(
        abort_hdd,
        "qdf_atomic_test_and_clear_bit(0, &hdd_recovery_trans_held)",
        "osif_psoc_sync_trans_resume(dev, &psoc_sync)",
        "osif_psoc_sync_trans_stop(psoc_sync)",
        "cds_set_driver_in_bad_state(true);",
        "cds_set_recovery_in_progress(false);",
        "hdd_start_complete(-ETIMEDOUT);",
        label="hdd_soc_recovery_abort",
    )
    uevent_fn = extract_function(drv_ops, "wlan_hdd_pld_uevent(")
    need(uevent_fn, "case PLD_FW_RECOVERY_ABORT:", "hdd_soc_recovery_abort(dev);", label="wlan_hdd_pld_uevent")

    # 3. Suspend/resume scan latches & PNO stop
    scan_ucfg = read("qcom/opensource/wlan/qca-wifi-host-cmn/umac/scan/dispatcher/src/wlan_scan_ucfg_api.c")
    susp_hdlr = extract_function(scan_ucfg, "ucfg_scan_suspend_handler(")
    need(susp_hdlr, "wlan_scan_psoc_set_enable(psoc, REASON_SUSPEND);", label="ucfg_scan_suspend_handler")
    pno_stop = extract_function(scan_ucfg, "QDF_STATUS ucfg_scan_pno_stop(")
    forbid(pno_stop, "else\n\t\tscan_vdev_obj->pno_in_progress = false;", label="ucfg_scan_pno_stop")
    need(pno_stop, "scan_vdev_obj->pno_in_progress = false;", label="ucfg_scan_pno_stop")

    hdd_pwr = read("qcom/opensource/wlan/qcacld-3.0/core/hdd/src/wlan_hdd_power.c")
    resume_wlan = extract_function(hdd_pwr, "static int __wlan_hdd_cfg80211_resume_wlan(")
    need(
        resume_wlan,
        "ucfg_scan_psoc_set_enable(hdd_ctx->psoc, REASON_SUSPEND);",
        "cds_trigger_recovery(QDF_RESUME_TIMEOUT);",
        label="__wlan_hdd_cfg80211_resume_wlan",
    )
    suspend_wlan = extract_function(hdd_pwr, "static int __wlan_hdd_cfg80211_suspend_wlan(")
    conn_idx = suspend_wlan.index("hdd_is_connection_in_progress(NULL, NULL)")
    assert "return -EBUSY;" in suspend_wlan[conn_idx : conn_idx + 160], (
        "__wlan_hdd_cfg80211_suspend_wlan should return -EBUSY during roaming/connect"
    )

    # 4. hal_srng drain, hif_force_wake RTPM/MHI unwind, WLM default reset
    hal_srng = read("qcom/opensource/wlan/qca-wifi-host-cmn/hal/wifi3.0/hal_srng.c")
    reg_work = extract_function(hal_srng, "static void hal_reg_write_work(")
    l1_idx = reg_work.index("hif_prevent_link_low_power_states")
    l1_block = reg_work[l1_idx : reg_work.index("return;", l1_idx) + 7]
    need(
        l1_block,
        "SRNG_LOCK(&srng->lock);",
        "srng->reg_write_in_progress = false;",
        "q_elem->valid = 0;",
        "qdf_atomic_dec(&hal->stats.wstats.q_depth);",
        "qdf_atomic_sub(num_processed, &hal->active_work_cnt);",
        label="hal_reg_write_work prevent_l1 fail",
    )

    if_pci = read("qcom/opensource/wlan/qca-wifi-host-cmn/hif/src/pcie/if_pci.c")
    fw_req = extract_function(if_pci, "int hif_force_wake_request(")
    assert fw_req.count("hif_pm_runtime_put(hif_handle, RTPM_ID_HIF_FORCE_WAKE);") == 2, (
        "hif_force_wake_request must put RTPM on both pld_force_wake_request_sync and poll timeout failures"
    )
    need(
        fw_req,
        "hif_write32_mb(scn, scn->mem + PCIE_REG_WAKE_UMAC_OFFSET, 0);",
        "pld_force_wake_release(scn->qdf_dev->dev);",
        label="hif_force_wake_request",
    )
    fw_rel = extract_function(if_pci, "int hif_force_wake_release(")
    assert fw_rel.count("hif_pm_runtime_put(hif_handle, RTPM_ID_HIF_FORCE_WAKE);") == 2, (
        "hif_force_wake_release must put RTPM even if pld_force_wake_release fails"
    )

    wlm_cfg = read("qcom/opensource/wlan/qcacld-3.0/components/mlme/dispatcher/inc/cfg_mlme_fe_wlm.h")
    assert re.search(
        r'#define CFG_LATENCY_RESET CFG_INI_BOOL\("wlm_latency_reset_on_disconnect",\s*\\\s*1,',
        wlm_cfg,
    ), "CFG_LATENCY_RESET should default to 1"

    print(f"PASS: applied driver invariants verified under {modules_root}")


def verify_applied_kernel(src_root: Path) -> None:
    def read(rel: str) -> str:
        path = src_root / rel
        assert path.is_file(), f"missing {path}"
        return path.read_text()

    wcore = read("net/wireless/core.c")
    p2p_stop = extract_function(wcore, "void cfg80211_stop_p2p_device(")
    ndev_cb = extract_function(wcore, "static int cfg80211_netdev_notifier_call(")
    need(p2p_stop, "if (rdev->scan_msg)", "wiphy_work_queue(&rdev->wiphy, &rdev->scan_done_wk);", label="cfg80211_stop_p2p_device")
    need(ndev_cb, "if (rdev->scan_msg)", "wiphy_work_queue(&rdev->wiphy,", "&rdev->scan_done_wk);", label="cfg80211_netdev_notifier_call")

    mhi_pm = read("drivers/bus/mhi/host/pm.c")
    syserr = extract_function(mhi_pm, "void mhi_pm_sys_err_handler(")
    need(syserr, "if (mhi_cntrl->rddm_image)", "MHI_CB_SYS_ERROR", label="mhi_pm_sys_err_handler")

    mhi_misc = read("drivers/bus/mhi/host/misc.c")
    need(mhi_misc, "mhi_reg_write_drain_locked(", "WRITE_ONCE(mhi_cntrl->wake_set, false);", label="mhi/host/misc.c")

    pci_msm = read("drivers/pci/controller/pci-msm.c")
    ssr_nb = extract_function(pci_msm, "static int msm_pcie_ssr_notifier(")
    need(ssr_nb, "mutex_lock(&pcie_drv->rpmsg_lock);", "mutex_unlock(&pcie_drv->rpmsg_lock);", label="msm_pcie_ssr_notifier")
    drv_susp = extract_function(pci_msm, "static int msm_pcie_drv_suspend(")
    need(drv_susp, "goto err_icc;", "err_icc:", label="msm_pcie_drv_suspend")
    drv_res = extract_function(pci_msm, "static int msm_pcie_drv_resume(")
    need(drv_res, "goto err_icc;", "err_icc:", label="msm_pcie_drv_resume")
    forbid(pci_msm, "if (dev->gpio[MSM_PCIE_GPIO_EP].num)", label="pci-msm.c")

    print(f"PASS: applied kernel invariants verified under {src_root}")


def run_host_state_machine_models() -> None:
    """Exhaustively model the OptFix28 SSR, HAL SRNG, and force_wake state machines."""

    # Model 1: CNSS2 <-> HDD SSR recovery, CNSS_FW_BOOT_RECOVERY, & osif_psoc_sync pairing
    class RecoveryModel:
        def __init__(
            self,
            *,
            probed: bool = True,
            fw_ready: bool = True,
            loading: bool = False,
            idle_restart: bool = False,
            cold_boot_cal: bool = False,
        ) -> None:
            self.cnss_driver_probed = probed
            self.cnss_fw_ready = fw_ready
            self.cnss_driver_loading = loading
            self.cnss_driver_idle_restart = idle_restart
            self.cnss_in_cold_boot_cal = cold_boot_cal
            self.cnss_recovery = False
            self.cnss_recovery_shutdown = False
            self.cnss_fw_boot_recovery = False
            self.cnss_dev_err = False
            self.cnss_power_up_error = 0
            self.hdd_trans_held = False
            self.hdd_psoc_trans_active = False
            self.hdd_recovering = False
            self.hdd_bad_state = False
            self.shutdown_calls = 0
            self.reinit_calls = 0

        def schedule_recovery(self) -> None:
            if not self.cnss_dev_err:
                self.cnss_dev_err = True
                self.hdd_recovering = True

        def cnss_driver_recovery_hdlr(self) -> None:
            assert not self.cnss_recovery
            if (not self.cnss_fw_ready) and (
                (not self.cnss_driver_probed)
                or self.cnss_driver_loading
                or self.cnss_driver_idle_restart
                or self.cnss_in_cold_boot_cal
            ):
                self.cnss_fw_boot_recovery = True
            self.cnss_recovery = True

        def hdd_shutdown(self) -> None:
            assert not self.hdd_psoc_trans_active, "double shutdown re-locked psoc_sync!"
            if self.hdd_bad_state and not self.hdd_recovering:
                self.hdd_recovering = True
            assert self.hdd_recovering, "QDF_BUG(cds_is_driver_recovering()) panic!"
            self.hdd_psoc_trans_active = True
            self.hdd_trans_held = True
            self.shutdown_calls += 1

        def hdd_reinit(self, succeed: bool) -> int:
            assert self.hdd_psoc_trans_active, "QDF_BUG(!errno) panic in trans_resume!"
            self.hdd_trans_held = False
            self.reinit_calls += 1
            if succeed:
                self.hdd_bad_state = False
                self.hdd_recovering = False
                ret = 0
            else:
                self.hdd_bad_state = True
                self.hdd_recovering = False
                ret = -5
            self.hdd_psoc_trans_active = False
            return ret

        def hdd_abort(self) -> None:
            if self.hdd_trans_held:
                self.hdd_trans_held = False
                assert self.hdd_psoc_trans_active, "QDF_BUG in abort trans_resume!"
                self.hdd_psoc_trans_active = False
            self.hdd_bad_state = True
            self.hdd_recovering = False

        def cnss_call_remove(self) -> None:
            if self.cnss_in_cold_boot_cal or self.cnss_fw_boot_recovery:
                return
            if (
                self.cnss_recovery
                and self.cnss_driver_probed
                and not self.cnss_recovery_shutdown
            ):
                self.hdd_shutdown()
                self.cnss_recovery_shutdown = True

        def cnss_dev_shutdown(self) -> None:
            self.cnss_call_remove()
            self.cnss_fw_ready = False

        def cnss_abort_recovery(self, err: int, notify_driver: bool) -> None:
            self.cnss_power_up_error = err
            if notify_driver:
                self.hdd_abort()
            self.cnss_recovery_shutdown = False
            self.cnss_dev_err = False
            self.cnss_fw_boot_recovery = False
            self.cnss_recovery = False

        def cnss_fw_ready_hdlr(
            self, reinit_ok: bool, err_during_reinit: bool = False
        ) -> None:
            self.cnss_fw_ready = True
            self.cnss_dev_err = False
            if self.cnss_fw_boot_recovery:
                self.cnss_fw_boot_recovery = False
                if not self.cnss_recovery_shutdown:
                    self.cnss_recovery = False
            ret = 0
            if (
                self.cnss_recovery
                and self.cnss_driver_probed
                and self.cnss_recovery_shutdown
            ):
                ret = self.hdd_reinit(reinit_ok)
                if not ret:
                    self.cnss_recovery_shutdown = False
            if err_during_reinit:
                self.cnss_dev_err = True
            if ret and self.cnss_dev_err:
                if self.cnss_recovery:
                    self.cnss_abort_recovery(ret, False)
            elif ret:
                self.cnss_dev_shutdown()  # must NOT double-call hdd_shutdown!
                if self.cnss_recovery:
                    self.cnss_abort_recovery(ret, False)
            else:
                self.cnss_recovery = False
                self.cnss_power_up_error = 0

        def dev_wlan_on_recover(self) -> bool:
            if self.hdd_bad_state and not self.hdd_recovering:
                assert not self.cnss_recovery
                self.schedule_recovery()
                assert self.hdd_recovering, "/dev/wlan ON must see recovery_in_progress=true to wait!"
                self.cnss_driver_recovery_hdlr()
                return True
            return False

    # Scenario 1: reinit() fails -> shutdown: clears FW_READY -> /dev/wlan "ON" must NOT set FW_BOOT_RECOVERY and MUST call shutdown+reinit
    m = RecoveryModel()
    m.schedule_recovery()
    m.cnss_driver_recovery_hdlr()
    assert not m.cnss_fw_boot_recovery
    m.cnss_dev_shutdown()
    assert m.shutdown_calls == 1 and m.hdd_psoc_trans_active and not m.cnss_fw_ready
    m.cnss_fw_ready_hdlr(reinit_ok=False)
    assert m.shutdown_calls == 1, "double shutdown occurred on failed reinit!"
    assert not m.cnss_fw_ready and not m.cnss_dev_err and not m.cnss_recovery and not m.cnss_recovery_shutdown
    assert not m.hdd_psoc_trans_active and m.hdd_bad_state and not m.hdd_recovering
    assert m.dev_wlan_on_recover(), "/dev/wlan ON recovery unreachable after failed reinit!"
    assert not m.cnss_fw_boot_recovery, "CNSS_FW_BOOT_RECOVERY wrongly set on probed driver recovery retry!"
    m.cnss_dev_shutdown()
    assert m.shutdown_calls == 2 and m.hdd_psoc_trans_active and m.cnss_recovery_shutdown
    m.cnss_fw_ready_hdlr(reinit_ok=True)
    assert m.reinit_calls == 2 and not m.hdd_psoc_trans_active and not m.hdd_bad_state and not m.hdd_recovering

    # Scenario 2: FW boot timeout during recovery -> CNSS_RECOVERY_ABORT unwinds -> /dev/wlan "ON" recovers cleanly
    m2 = RecoveryModel()
    m2.schedule_recovery()
    m2.cnss_driver_recovery_hdlr()
    m2.cnss_dev_shutdown()
    assert m2.hdd_psoc_trans_active and m2.hdd_trans_held and not m2.cnss_fw_ready
    m2.cnss_fw_boot_recovery = True
    m2.cnss_dev_shutdown()  # skips duplicate driver_ops->shutdown
    assert m2.shutdown_calls == 1
    m2.cnss_abort_recovery(-110, True)
    assert not m2.hdd_psoc_trans_active and not m2.hdd_trans_held
    assert m2.hdd_bad_state and not m2.hdd_recovering
    assert not m2.cnss_recovery and not m2.cnss_recovery_shutdown and not m2.cnss_dev_err and not m2.cnss_fw_boot_recovery
    assert m2.dev_wlan_on_recover(), "/dev/wlan ON recovery unreachable after timeout abort!"
    assert not m2.cnss_fw_boot_recovery, "CNSS_FW_BOOT_RECOVERY wrongly set after timeout abort!"
    m2.cnss_dev_shutdown()
    assert m2.shutdown_calls == 2 and m2.cnss_recovery_shutdown
    m2.cnss_fw_ready_hdlr(reinit_ok=True)
    assert m2.reinit_calls == 1 and not m2.hdd_psoc_trans_active and not m2.hdd_bad_state

    # Scenario 3: reinit() fails WITH CNSS_DEV_ERR_NOTIFY set -> clears DEV_ERR_NOTIFY -> /dev/wlan "ON" recovers cleanly
    m3 = RecoveryModel()
    m3.schedule_recovery()
    m3.cnss_driver_recovery_hdlr()
    m3.cnss_dev_shutdown()
    m3.cnss_fw_ready_hdlr(reinit_ok=False, err_during_reinit=True)
    assert not m3.cnss_dev_err and not m3.cnss_recovery and not m3.cnss_recovery_shutdown
    assert m3.hdd_bad_state and not m3.hdd_recovering
    assert m3.dev_wlan_on_recover(), "/dev/wlan ON must recover after DEV_ERR_NOTIFY reinit fail!"
    m3.cnss_dev_shutdown()
    m3.cnss_fw_ready_hdlr(reinit_ok=True)
    assert m3.reinit_calls == 2 and not m3.hdd_bad_state and not m3.hdd_psoc_trans_active

    # Scenario 4: Abort before shutdown ran (hdd_trans_held == False) must not panic
    m4 = RecoveryModel()
    m4.schedule_recovery()
    m4.cnss_driver_recovery_hdlr()
    m4.cnss_abort_recovery(-110, True)
    assert not m4.hdd_psoc_trans_active and m4.hdd_bad_state and not m4.hdd_recovering

    # Scenario 5: Genuine pre-probe / idle-restart / cold-boot-cal FW boot recovery STILL sets CNSS_FW_BOOT_RECOVERY
    for kwargs in (
        {"probed": False, "fw_ready": False, "loading": True},
        {"probed": True, "fw_ready": False, "idle_restart": True},
        {"probed": False, "fw_ready": False, "cold_boot_cal": True},
    ):
        mb = RecoveryModel(**kwargs)
        mb.cnss_driver_recovery_hdlr()
        assert mb.cnss_fw_boot_recovery, f"expected CNSS_FW_BOOT_RECOVERY for {kwargs}"
        mb.cnss_dev_shutdown()
        assert mb.shutdown_calls == 0
        mb.cnss_fw_ready_hdlr(reinit_ok=True)
        assert not mb.cnss_recovery and not mb.cnss_fw_boot_recovery and mb.reinit_calls == 0

    # Model 2: hal_reg_write_work queue drain on prevent_l1 failure
    qlen = 32
    queue = [{"valid": False, "srng": None} for _ in range(qlen)]
    srngs = {i: {"in_progress": False} for i in range(4)}
    read_idx = 0
    write_idx = -1
    q_depth = 0
    active_work = 0
    for sid in (0, 1, 2, 0, 3):
        if srngs[sid]["in_progress"]:
            continue
        write_idx = (write_idx + 1) & (qlen - 1)
        queue[write_idx] = {"valid": True, "srng": sid}
        srngs[sid]["in_progress"] = True
        q_depth += 1
        active_work += 1
    assert q_depth == 4 and active_work == 4
    # Simulate prevent_l1 failure drain
    num_processed = 0
    while queue[read_idx]["valid"]:
        sid = queue[read_idx]["srng"]
        srngs[sid]["in_progress"] = False
        queue[read_idx]["valid"] = False
        q_depth -= 1
        num_processed += 1
        read_idx = (read_idx + 1) & (qlen - 1)
    active_work -= num_processed
    assert q_depth == 0 and active_work == 0 and all(not s["in_progress"] for s in srngs.values())

    # Model 3: hif_force_wake_request/release refcount balance across all error paths
    for rtpm_ok in (False, True):
        for pld_ok in (False, True):
            for umac_ok in (False, True):
                for rel_ok in (False, True):
                    rtpm_ref = 0
                    mhi_ref = 0
                    umac_reg = 0
                    # request
                    req_err = 0
                    if not rtpm_ok:
                        req_err = -22
                    else:
                        rtpm_ref += 1
                        if not pld_ok:
                            rtpm_ref -= 1
                            req_err = -22
                        else:
                            mhi_ref += 1
                            umac_reg = 1
                            if not umac_ok:
                                umac_reg = 0
                                mhi_ref -= 1
                                rtpm_ref -= 1
                                req_err = -110
                    if req_err == 0:
                        # release
                        umac_reg = 0
                        if rel_ok:
                            mhi_ref -= 1
                            rtpm_ref -= 1
                        else:
                            # pld_force_wake_release failed (e.g. DEV_ERR_NOTIFY):
                            # RTPM ref must STILL be released
                            rtpm_ref -= 1
                    assert rtpm_ref == 0, f"RTPM leak: rtpm_ref={rtpm_ref}"
                    assert umac_reg == 0, f"UMAC wake reg left asserted: {umac_reg}"
                    if req_err != 0 or rel_ok:
                        assert mhi_ref == 0, f"MHI force_wake leak: mhi_ref={mhi_ref}"

    print("PASS: host state-machine models (SSR/osif_psoc_sync, hal_srng drain, force_wake refcounts)")


def verify_apply_check(src_root: Path | None, modules_root: Path | None) -> None:
    if src_root is not None:
        subprocess.run(
            ["git", "-C", str(src_root), "apply", "--check", "--whitespace=error-all",
             str(REPO / "patches/kernel/marble-optfix28-wifi-core.patch")],
            check=True,
        )
        print(f"PASS: git apply --check --whitespace=error-all (kernel) on {src_root}")
    if modules_root is not None:
        subprocess.run(
            ["git", "-C", str(modules_root), "apply", "--check", "--whitespace=error-all",
             str(REPO / "patches/drivers/marble-optfix28-wifi-drv.patch")],
            check=True,
        )
        print(f"PASS: git apply --check --whitespace=error-all (driver) on {modules_root}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work_root", nargs="?", type=Path,
                        help="optional directory containing patched src/ and modules/")
    parser.add_argument("--src", type=Path, help="patched kernel src directory")
    parser.add_argument("--modules", type=Path, help="patched vendor modules directory")
    parser.add_argument("--apply-check", action="store_true",
                        help="run git apply --check --whitespace=error-all against unpatched OptFix27 trees")
    args = parser.parse_args()

    src_root = args.src or (args.work_root / "src" if args.work_root else None)
    modules_root = args.modules or (args.work_root / "modules" if args.work_root else None)

    verify_repo_wiring()
    run_host_state_machine_models()

    if args.apply_check:
        verify_apply_check(src_root, modules_root)
    else:
        if modules_root is not None:
            verify_applied_modules(modules_root.resolve())
        if src_root is not None:
            verify_applied_kernel(src_root.resolve())

    print("ALL OPTFIX28 WIFI RECOVERY CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
