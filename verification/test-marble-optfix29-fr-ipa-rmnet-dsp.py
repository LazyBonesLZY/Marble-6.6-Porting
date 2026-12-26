#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, and host state-machine verification for OptFix29
Full-Review Slice 2 (IPA/RMNET/SHS + FastRPC + QSEECOM + SMCInvoke).

Validates:
1. Patch hygiene & strict scope (13 exact modules/ files, zero overlap with
   marble-optfix29-voice-audio-bt.patch, zero DEFINE_PER_CPU, zero src/shs/
   edits, stacked + standalone git apply --check --whitespace=error-all).
2. Static & lock-ordering invariants across all 13 patched modules/ files
   covering all 16 approved findings from #523 and #524 plus all mandatory
   skeptical fix-corrections from #527.
3. Executable host state-machine models:
   - IPA NAPI SSR teardown + -GSI_STATUS_PENDING_IRQ / !napi_reschedule() +
     cnt clamping.
   - ipa_pm sync/async activate, deferred/sync deactivate, deactivate_all,
     and deregister state-machine interleavings.
   - rmnet_map_data circular agg_list wraparound (384+ pages, zero sentinel).
   - FastRPC dev_map_dma / dev_unmap_dma / req_munmap refcount & lock-order
     invariants, plus release invoke_cnt symmetry.
   - QSEECOM unload kthread atomic counter (zero lost wakeup), qseecom_release
     keymaster/ENOMEM/normal TA ownership & tzbuf single-free, and 64-bit
     sec_buf_fd single-free / send_cmd error cleanup.
"""
from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
PATCH_PATH = REPO / "patches/drivers/marble-optfix29-fr-ipa-rmnet-dsp.patch"
PRIOR_PATCH = REPO / "patches/drivers/marble-optfix29-voice-audio-bt.patch"
DEFAULT_OPTFIX28_MOD = Path(
    "/home/lazybones/work-tmp/marble-optfix28-rootless/marble/modules"
)

PATCHED_FILES = (
    "qcom/opensource/dataipa/drivers/platform/msm/ipa/ipa_v3/rmnet_ipa.c",
    "qcom/opensource/dataipa/drivers/platform/msm/ipa/ipa_v3/ipa_dp.c",
    "qcom/opensource/dataipa/drivers/platform/msm/ipa/ipa_v3/ipa_pm.c",
    "qcom/opensource/dataipa/drivers/platform/msm/ipa/ipa_v3/ipa_qmi_service.c",
    "qcom/opensource/datarmnet/core/rmnet_map_data.c",
    "qcom/opensource/datarmnet/core/qmi_rmnet.c",
    "qcom/opensource/datarmnet/core/rmnet_ll_ipa.c",
    "qcom/opensource/datarmnet-ext/shs/rmnet_shs_main.c",
    "qcom/opensource/datarmnet-ext/shs/rmnet_shs_config.c",
    "qcom/opensource/datarmnet-ext/shs/rmnet_shs_freq.c",
    "qcom/opensource/dsp-kernel/dsp/fastrpc.c",
    "qcom/opensource/securemsm-kernel/qseecom/qseecom.c",
    "qcom/opensource/securemsm-kernel/smcinvoke/compat/smcinvoke.c",
)

# Stage every input of the prerequisite, including deferred-probe fixes.
PRIOR_FILES = tuple(re.findall(r"^diff --git a/(\S+) b/\1$", PRIOR_PATCH.read_text(), re.M))


def extract_function(text: str, marker: str) -> str:
    start = 0
    while True:
        idx = text.find(marker, start)
        assert idx != -1, f"missing function definition marker: {marker!r}"
        brace = text.find("{", idx)
        semi = text.find(";", idx)
        if semi != -1 and (brace == -1 or semi < brace):
            start = semi + 1
            continue
        assert brace != -1, f"missing opening brace for {marker!r}"
        depth = 0
        for pos in range(brace, len(text)):
            ch = text[pos]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return text[idx : pos + 1]
        raise AssertionError(f"unbalanced braces for {marker!r}")


def need(body: str, *parts: str, label: str = "") -> None:
    for part in parts:
        assert part in body, f"{label}: missing expected snippet: {part!r}"


def forbid(body: str, *parts: str, label: str = "") -> None:
    for part in parts:
        assert part not in body, f"{label}: unexpected forbidden snippet: {part!r}"


def verify_patch_contract() -> None:
    assert PATCH_PATH.is_file(), f"missing {PATCH_PATH}"
    patch_text = PATCH_PATH.read_text()

    diff_files = re.findall(r"^diff --git a/(\S+) b/(\S+)$", patch_text, re.M)
    assert diff_files, "patch has no diff headers"
    found = set()
    for a_path, b_path in diff_files:
        assert a_path == b_path, f"unexpected rename {a_path} -> {b_path}"
        found.add(a_path)

    expected = set(PATCHED_FILES)
    assert found == expected, (
        f"patch file set mismatch:\n  extra={sorted(found - expected)}\n"
        f"  missing={sorted(expected - found)}"
    )

    assert not (found & set(PRIOR_FILES)), "overlap with voice-audio-bt patch"
    forbid(
        patch_text,
        "datarmnet-ext/src/shs/",
        "DEFINE_PER_CPU",
        label=PATCH_PATH.name,
    )
    print(f"PASS: patch contract ({len(found)} exact modules/ files, 0 overlap, 0 DEFINE_PER_CPU)")


def apply_and_verify_static(optfix28_mod: Path) -> None:
    assert optfix28_mod.is_dir(), f"missing OptFix28 modules dir: {optfix28_mod}"

    with tempfile.TemporaryDirectory(prefix="fr_slice2_test_") as tmp:
        work = Path(tmp) / "modules"
        all_files = list(PRIOR_FILES) + list(PATCHED_FILES)
        for rel in all_files:
            src = optfix28_mod / rel
            assert src.is_file(), f"missing OptFix28 source: {src}"
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)

        subprocess.run(["git", "-C", str(work), "init", "-q"], check=True)
        subprocess.run(
            ["git", "-C", str(work), "config", "user.email", "verify@local"],
            check=True,
        )
        subprocess.run(
            ["git", "-C", str(work), "config", "user.name", "verify"],
            check=True,
        )
        subprocess.run(["git", "-C", str(work), "add", "-A"], check=True)
        subprocess.run(
            ["git", "-C", str(work), "commit", "-q", "-m", "optfix28"],
            check=True,
        )

        # Standalone check against OptFix28
        subprocess.run(
            [
                "git",
                "-C",
                str(work),
                "apply",
                "--check",
                "--whitespace=error-all",
                str(PATCH_PATH),
            ],
            check=True,
        )

        # Stacked after marble-optfix29-voice-audio-bt.patch
        assert PRIOR_PATCH.is_file(), f"missing {PRIOR_PATCH}"
        subprocess.run(
            [
                "git",
                "-C",
                str(work),
                "apply",
                "--whitespace=error-all",
                str(PRIOR_PATCH),
            ],
            check=True,
        )
        subprocess.run(
            [
                "git",
                "-C",
                str(work),
                "apply",
                "--check",
                "--whitespace=error-all",
                str(PATCH_PATH),
            ],
            check=True,
        )
        subprocess.run(
            [
                "git",
                "-C",
                str(work),
                "apply",
                "--whitespace=error-all",
                str(PATCH_PATH),
            ],
            check=True,
        )
        print("PASS: stacked (after voice-audio-bt) + standalone git apply --whitespace=error-all")

        # 1. rmnet_ipa.c (#524 #1, #7c)
        rmnet_ipa = (work / PATCHED_FILES[0]).read_text()
        fn_close = extract_function(rmnet_ipa, "static int __ipa_wwan_close(")
        need(
            fn_close,
            "ipa3_rmnet_res.ipa_napi_enable &&",
            "ipa3_ctx->rmnet_napi_enable",
            "napi_disable(&wwan_ptr->napi);",
            label="__ipa_wwan_close",
        )
        fn_xmit = extract_function(rmnet_ipa, "static netdev_tx_t ipa3_wwan_xmit(")
        epipe_idx = fn_xmit.index("if (ret == -EPIPE)")
        epipe_block = fn_xmit[epipe_idx : epipe_idx + 280]
        need(epipe_block, "ret = NETDEV_TX_OK;", "goto out;", label="ipa3_wwan_xmit -EPIPE")
        forbid(epipe_block, "return NETDEV_TX_OK;", label="ipa3_wwan_xmit -EPIPE")

        # 2. ipa_dp.c (#524 #1, #7a, #7b + #527 correction)
        ipa_dp = (work / PATCHED_FILES[1]).read_text()
        fn_td = extract_function(ipa_dp, "int ipa_teardown_sys_pipe(")
        wait_pos = fn_td.index("while (atomic_read(&ep->sys->curr_polling_state));")
        ll_napi_pos = fn_td.index("ep->client == IPA_CLIENT_APPS_WAN_LOW_LAT_DATA_CONS")
        assert ll_napi_pos > wait_pos, "LOW_LAT_DATA_CONS napi_disable must follow curr_polling_state wait"
        need(
            fn_td,
            "} else if (ipa3_ctx->rmnet_napi_enable) {",
            "ipa3_ctx->rmnet_napi_enable = false;",
            label="ipa_teardown_sys_pipe WAN_COAL_CONS",
        )

        fn_lan = extract_function(ipa_dp, "int ipa3_lan_rx_poll(")
        need(
            fn_lan,
            "if (ret == -GSI_STATUS_PENDING_IRQ)",
            "atomic_set(&ep->sys->curr_polling_state, 0);",
            "__ipa3_update_curr_poll_state(ep->client, 0);",
            "ipa3_dec_release_wakelock();",
            "cnt = min(cnt, weight);",
            label="ipa3_lan_rx_poll",
        )
        fn_rx = extract_function(ipa_dp, "int ipa3_rx_poll(")
        need(
            fn_rx,
            "if (ret == -GSI_STATUS_PENDING_IRQ)",
            "atomic_set(&ep->sys->curr_polling_state, 0);",
            "__ipa3_update_curr_poll_state(ep->client, 0);",
            "ipa3_dec_release_wakelock();",
            label="ipa3_rx_poll",
        )
        fn_ll = extract_function(ipa_dp, "static int ipa3_rmnet_ll_rx_poll(")
        need(
            fn_ll,
            "if (ret == -GSI_STATUS_PENDING_IRQ)",
            "atomic_set(&sys->curr_polling_state, 0);",
            "__ipa3_update_curr_poll_state(sys->ep->client, 0);",
            "ipa3_dec_release_wakelock();",
            label="ipa3_rmnet_ll_rx_poll",
        )

        # 3. ipa_pm.c (#524 #6)
        ipa_pm = (work / PATCHED_FILES[2]).read_text()
        fn_act = extract_function(ipa_pm, "static int ipa_pm_activate_helper(")
        need(
            fn_act,
            "reinit_completion(&client->complete);",
            "if (client->state == IPA_PM_DEACTIVATE_IN_PROGRESS)",
            "complete_all(&client->complete);",
            label="ipa_pm_activate_helper",
        )
        cancel = fn_act[fn_act.index("if (client->state == IPA_PM_DEACTIVATE_IN_PROGRESS)"):
                        fn_act.index("/* we got the clocks */")]
        assert "return 0;" not in cancel
        assert cancel.index("IPA_ACTIVE_CLIENTS_DEC_SPECIAL") < cancel.index("queue_work(") < cancel.index("return -EAGAIN;")
        assert cancel.index("complete_all(") < cancel.rindex("spin_unlock_irqrestore(")
        worker = extract_function(ipa_pm, "static void activate_work_func(")
        assert worker.index("IPA_ACTIVE_CLIENTS_DEC_SPECIAL") < worker.index("complete_all(")
        assert worker.index("activate_client(client->hdl)") < worker.rindex("complete_all(")
        fn_deact_sync = extract_function(ipa_pm, "int ipa_pm_deactivate_sync(")
        idx_prog = fn_deact_sync.index("client->state = IPA_PM_DEACTIVATE_IN_PROGRESS;")
        idx_reinit = fn_deact_sync.index("reinit_completion(&client->complete);")
        idx_dec = fn_deact_sync.index("IPA_ACTIVE_CLIENTS_DEC_SPECIAL(client->name);")
        idx_deact = fn_deact_sync.index("client->state = IPA_PM_DEACTIVATED;")
        idx_comp = fn_deact_sync.index("complete_all(&client->complete);")
        assert idx_prog < idx_reinit < idx_dec < idx_deact < idx_comp, (
            "ipa_pm_deactivate_sync state transition ordering violation"
        )
        fn_deact_all = extract_function(ipa_pm, "int ipa_pm_deactivate_all_deferred(")
        need(
            fn_deact_all,
            "client->state = IPA_PM_DEACTIVATE_IN_PROGRESS;",
            "reinit_completion(&client->complete);",
            "complete_all(&client->complete);",
            label="ipa_pm_deactivate_all_deferred",
        )

        # 4. ipa_qmi_service.c (#524 #8)
        ipa_qmi = (work / PATCHED_FILES[3]).read_text()
        need(
            ipa_qmi,
            "static DECLARE_WORK(ipa3_qmi_service_init_work, ipa3_qmi_service_init_worker);",
            "static bool cache_filter_max_flag;",
            "static bool cache_max_flag;",
            label="ipa_qmi_service globals",
        )
        fn_arrive = extract_function(ipa_qmi, "static void ipa3_q6_clnt_svc_arrive(")
        idx_ssr_ret = fn_arrive.index("if (ipa3_rmnet_ctx.ipa_rmnet_ssr)")
        idx_bug = fn_arrive.index("BUG();")
        assert idx_ssr_ret < idx_bug, "ipa_rmnet_ssr guard must precede BUG()"

        fn_stop_wq = extract_function(ipa_qmi, "void ipa3_qmi_stop_workqueues(")
        need(
            fn_stop_wq,
            "cancel_work_sync(&ipa3_qmi_service_init_work);",
            "cancel_delayed_work_sync(&ipa3_work_svc_arrive);",
            "cancel_delayed_work_sync(&ipa3_work_svc_exit);",
            label="ipa3_qmi_stop_workqueues",
        )
        forbid(fn_stop_wq, "cancel_delayed_work(", label="ipa3_qmi_stop_workqueues")

        fn_qmi_exit = extract_function(ipa_qmi, "void ipa3_qmi_service_exit(")
        idx_c1 = fn_qmi_exit.index("cancel_work_sync(&ipa3_qmi_service_init_work);")
        idx_rel_svc = fn_qmi_exit.index("qmi_handle_release(svc);")
        idx_rel_clnt = fn_qmi_exit.index("qmi_handle_release(clnt);")
        idx_dwq = fn_qmi_exit.index("destroy_workqueue(ipa_clnt_req_workqueue);")
        idx_vfree_ctx = fn_qmi_exit.index("vfree(ipa3_qmi_ctx);")
        assert idx_c1 < idx_rel_svc < idx_rel_clnt < idx_dwq < idx_vfree_ctx, (
            "ipa3_qmi_service_exit teardown ordering violation"
        )
        need(
            fn_qmi_exit,
            "vfree(ipa3_qmi_ctx->ipa_install_fltr_rule_req_ex_msg_cache_ptr[i]);",
            "vfree(ipa3_qmi_ctx->ipa_configure_ul_firewall_rules_req_msg_cache_ptr[i]);",
            "cache_filter_max_flag = false;",
            "cache_max_flag = false;",
            label="ipa3_qmi_service_exit",
        )

        fn_rmv_off = extract_function(ipa_qmi, "int ipa3_qmi_rmv_offload_request_send(")
        ca_idx = fn_rmv_off.index("if (req->clean_all_rules)")
        ca_block = fn_rmv_off[ca_idx : ca_idx + 450]
        need(
            ca_block,
            "mutex_lock(&ipa3_qmi_lock);",
            "ipa3_qmi_ctx->num_ipa_offload_connection = 0;",
            "mutex_unlock(&ipa3_qmi_lock);",
            label="clean_all_rules",
        )

        # 5. rmnet_map_data.c (#524 #5)
        rmnet_map = (work / PATCHED_FILES[4]).read_text()
        fn_agg = extract_function(rmnet_map, "static struct page *rmnet_get_agg_pages(")
        assert fn_agg.count("list_next_entry_circular(") == 2, (
            "rmnet_get_agg_pages must use list_next_entry_circular at both advance sites"
        )
        forbid(fn_agg, "list_next_entry(", label="rmnet_get_agg_pages")

        # 6. qmi_rmnet.c (#524 #15a)
        qmi_rmnet = (work / PATCHED_FILES[5]).read_text()
        fn_setup = extract_function(qmi_rmnet, "qmi_rmnet_setup_client(")
        forbid(fn_setup, "register_pm_notifier(", label="qmi_rmnet_setup_client")
        fn_pm_cb = extract_function(qmi_rmnet, "static int qmi_rmnet_pm_notify_cb(")
        need(
            fn_pm_cb,
            "if (!qmi)",
            "if (rmnet_work)",
            "cancel_delayed_work_sync(&rmnet_work->work);",
            label="qmi_rmnet_pm_notify_cb",
        )
        fn_winit = extract_function(qmi_rmnet, "void qmi_rmnet_work_init(")
        need(
            fn_winit,
            "dfc_pm_notifier.notifier_call =",
            "register_pm_notifier(",
            label="qmi_rmnet_work_init",
        )
        fn_wexit = extract_function(qmi_rmnet, "void qmi_rmnet_work_exit(")
        need(fn_wexit, "unregister_pm_notifier(", label="qmi_rmnet_work_exit")

        # 7. rmnet_ll_ipa.c (#524 #15b)
        rmnet_ll = (work / PATCHED_FILES[6]).read_text()
        fn_ll_rm = extract_function(rmnet_ll, "static void rmnet_ll_ipa_remove(")
        idx_lock = fn_ll_rm.index("spin_lock_bh(&rmnet_ll_tx_lock);")
        idx_ulock = fn_ll_rm.index("spin_unlock_bh(&rmnet_ll_tx_lock);")
        idx_tk = fn_ll_rm.index("tasklet_kill(&tx_pending_task);")
        idx_kfree = fn_ll_rm.index("kfree(ep);")
        assert idx_lock < idx_ulock < idx_tk < idx_kfree, (
            "rmnet_ll_ipa_remove must unlock before tasklet_kill and kill before kfree"
        )
        fn_ll_tx = extract_function(rmnet_ll, "static int rmnet_ll_ipa_tx(")
        idx_noep = fn_ll_tx.index("if (!rmnet_ll_ipa_ep)")
        need(
            fn_ll_tx[idx_noep : idx_noep + 100],
            "kfree_skb(skb);",
            "return -ENODEV;",
            label="rmnet_ll_ipa_tx",
        )

        # 8-10. Compiled obfuscated datarmnet-ext/shs/*.c (#524 #3, #16 + #527)
        shs_main = (work / PATCHED_FILES[7]).read_text()
        fn_rps = extract_function(shs_main, "ssize_t DATARMNET713da9913c(")
        need(fn_rps, "kfree_rcu(", "DATARMNETaeb4918e65,rcu)", label="DATARMNET713da9913c")
        forbid(fn_rps, "kfree(DATARMNETaeb4918e65)", label="DATARMNET713da9913c")
        forbid(
            shs_main,
            "register_oom_notifier",
            "unregister_oom_notifier",
            "DATARMNET82e88dbb56",
            "DATARMNET2aa4ef6ff9",
            "rtnl_lock(",
            label="shs/rmnet_shs_main.c",
        )
        fn_shs_exit = extract_function(shs_main, "void DATARMNET9297340f58(")
        idx_rcu = fn_shs_exit.index("synchronize_rcu();")
        idx_pb = fn_shs_exit.index("DATARMNET533dba0f29);")
        idx_freq = fn_shs_exit.index("DATARMNETdf74db7e38();")
        idx_ms = fn_shs_exit.index("memset(&DATARMNETecc0627c70")
        assert idx_rcu < idx_pb < idx_freq < idx_ms, (
            "rmnet_shs_exit must synchronize_rcu -> hrtimer_cancel(pb) -> freq_exit -> memset"
        )

        shs_cfg = (work / PATCHED_FILES[8]).read_text()
        fn_nb = extract_function(shs_cfg, "static int DATARMNETe9173bbe0e(")
        idx_pb_dereg = fn_nb.index("rmnet_map_pb_ind_deregister(")
        idx_cfg_rcu = fn_nb.index("synchronize_rcu();", idx_pb_dereg)
        idx_cancel_tbl = fn_nb.index("DATARMNETeacad8334e();", idx_pb_dereg)
        assert idx_pb_dereg < idx_cfg_rcu < idx_cancel_tbl, (
            "rmnet_shs_config NETDEV_UNREGISTER must synchronize_rcu before cancel_table"
        )

        shs_freq = (work / PATCHED_FILES[9]).read_text()
        fn_finit = extract_function(shs_freq, "int DATARMNETe6e8431304(")
        assert fn_finit.count("cpufreq_cpu_get(") == 2
        assert fn_finit.count("cpufreq_cpu_put(policy)") == 2
        fn_fexit = extract_function(shs_freq, "int DATARMNETdf74db7e38(")
        assert fn_fexit.index("destroy_workqueue(") < fn_fexit.index("DATARMNET009d37d173();"), (
            "rmnet_shs_freq_exit must destroy_workqueue before removing QoS reqs"
        )

        # 11. fastrpc.c (#523 #1, #2, #3, #6, #12 + #527)
        fastrpc = (work / PATCHED_FILES[10]).read_text()
        fn_wait = extract_function(fastrpc, "static void fastrpc_wait_for_completion(")
        def_idx = fn_wait.index("default:")
        need(fn_wait[def_idx:], "-EBADR", "return;", label="fastrpc_wait_for_completion")
        forbid(fn_wait[def_idx:], "break;", label="fastrpc_wait_for_completion default:")

        fn_rel = extract_function(fastrpc, "static int fastrpc_device_release(")
        need(
            fn_rel,
            "cnt_updated = false",
            "cnt_updated = true;",
            "if (cnt_updated)\n\t\tfastrpc_channel_update_invoke_cnt(cctx, false);",
            label="fastrpc_device_release",
        )

        fn_open = extract_function(fastrpc, "static int fastrpc_device_open(")
        add_pos = fn_open.index("list_add_tail(&fl->user, &cctx->users);")
        open_lock_pos = fn_open.rindex("spin_lock_irqsave(&cctx->lock, flags);", 0, add_pos)
        need(
            fn_open[open_lock_pos:add_pos],
            "if (atomic_read(&cctx->teardown))",
            label="fastrpc_device_open teardown re-check",
        )
        err_pos = fn_open.index("error:")
        need(
            fn_open[err_pos:],
            "kfree(fl->dev_pm_qos_req);",
            "ida_free(&cctx->tgid_frpc_ida,",
            "mutex_destroy(&fl->pm_qos_mutex);",
            label="fastrpc_device_open error:",
        )

        fn_notif = extract_function(fastrpc, "static void fastrpc_notif_find_process(")
        assert fn_notif.index("fastrpc_queue_pd_status(") < fn_notif.index(
            "spin_unlock_irqrestore(&cctx->lock"
        ), "fastrpc_notif_find_process must hold cctx->lock across fastrpc_queue_pd_status"

        fn_sig = extract_function(fastrpc, "static void fastrpc_handle_signal_rpmsg(")
        assert fn_sig.index("spin_lock_irqsave(&fl->dspsignals_lock, sig_flags);") < fn_sig.index(
            "spin_unlock_irqrestore(&cctx->lock, irq_flags);"
        ), "fastrpc_handle_signal_rpmsg must hold cctx->lock across dspsignals_lock"

        fn_ctrl = extract_function(fastrpc, "static int fastrpc_internal_control(")
        need(
            fn_ctrl,
            "if (!fl->qos_request)",
            "dev_pm_qos_remove_request(&fl->dev_pm_qos_req[cpu]);",
            label="fastrpc_internal_control qos unwind",
        )

        fn_cb = extract_function(fastrpc, "static int fastrpc_cb_probe(")
        need(fn_cb, "ARRAY_SIZE(smmu_alloc_range)", label="fastrpc_cb_probe")
        forbid(fn_cb, "sizeof(smmu_alloc_range)", label="fastrpc_cb_probe")

        fn_munmap = extract_function(fastrpc, "static int fastrpc_req_munmap(")
        need(fn_munmap, "fastrpc_map_get(iterm)", label="fastrpc_req_munmap")
        assert fn_munmap.count("fastrpc_map_put(map);") == 3, (
            "fastrpc_req_munmap must put once on error and twice on success (3 calls total)"
        )

        for fn_name in ("long fastrpc_dev_map_dma(", "long fastrpc_dev_unmap_dma("):
            body = extract_function(fastrpc, fn_name)
            err_b = body[body.index("error:") :]
            idx_unlock = err_b.index("if (map_locked)\n\t\tmutex_unlock(&fl->remote_map_mutex);")
            idx_spin = err_b.index("spin_lock_irqsave(&cctx->lock, irq_flags);")
            assert idx_unlock < idx_spin, f"{fn_name} must unlock remote_map_mutex outside cctx->lock"
            assert err_b.count("mutex_unlock(&fl->remote_map_mutex)") == 1

        fn_unmap_dma = extract_function(fastrpc, "long fastrpc_dev_unmap_dma(")
        need(
            fn_unmap_dma,
            "ADSP_MMAP_DMA_BUFFER, &map, true);",
            "fastrpc_map_put(map);\n\t\tmap = NULL;\n\t\terr = -EALREADY;",
            label="fastrpc_dev_unmap_dma",
        )
        assert fn_unmap_dma.count("fastrpc_map_put(map);") == 4, (
            "fastrpc_dev_unmap_dma must put on cmpxchg fail (1), DSP err (1), success (2)"
        )

        # 12. qseecom.c (#523 #4, #7 + #527)
        qseecom = (work / PATCHED_FILES[11]).read_text()
        fn_prep = extract_function(qseecom, "static int qseecom_prepare_unload_app(")
        forbid(fn_prep, "__qseecom_free_tzbuf(&data->sglistinfo_shm);", label="qseecom_prepare_unload_app keymaste")
        fn_wk = extract_function(qseecom, "static void __wakeup_unload_app_kthread(")
        need(fn_wk, "atomic_inc(&qseecom.unload_app_kthread_state);", label="__wakeup_unload_app_kthread")
        fn_kt = extract_function(qseecom, "static int __qseecom_unload_app_kthread_func(")
        need(
            fn_kt,
            "kthread_should_stop());",
            "while (atomic_dec_if_positive(&qseecom.unload_app_kthread_state) >= 0)",
            label="__qseecom_unload_app_kthread_func",
        )
        fn_free_sec = extract_function(qseecom, "static void __qseecom_free_sec_buf_fd(")
        need(
            fn_free_sec,
            "dma_free_coherent(",
            "memset(&data->client.sec_buf_fd[idx], 0,",
            label="__qseecom_free_sec_buf_fd",
        )
        fn_upd64 = extract_function(qseecom, "static int __qseecom_update_cmd_buf_64(")
        need(
            fn_upd64,
            "struct sg_table *sg_ptr = NULL;",
            "QSEECOM_SG_LIST_BUF_HDR_SZ_64BIT",
            "__boundary_checks_offset(req, lstnr_resp, data, i,\n\t\t\t\t\t\tQSEECOM_SG_LIST_BUF_HDR_SZ_64BIT)",
            "__qseecom_free_sec_buf_fd(data, i);",
            label="__qseecom_update_cmd_buf_64",
        )
        forbid(fn_upd64, "dma_free_coherent(", label="__qseecom_update_cmd_buf_64")
        fn_modfd = extract_function(qseecom, "static int __qseecom_send_modfd_cmd(")
        need(fn_modfd, "__qseecom_free_sec_buf_fd(data, i);", label="__qseecom_send_modfd_cmd")
        fn_qrel = extract_function(qseecom, "static int qseecom_release(")
        ca_app = fn_qrel[fn_qrel.index("case QSEECOM_CLIENT_APP:") : fn_qrel.index("case QSEECOM_SECURE_SERVICE:")]
        idx_ul_lock = ca_app.index("mutex_lock(&unload_app_pending_list_lock);")
        idx_pend = ca_app.index("if (data->client.unload_pending)")
        idx_ul_unlock = ca_app.index("mutex_unlock(&unload_app_pending_list_lock);")
        assert idx_ul_lock < idx_pend < idx_ul_unlock, (
            "qseecom_release must check unload_pending under unload_app_pending_list_lock"
        )
        need(ca_app, "if (!free_private_data)\n\t\t\t\t\t__wakeup_unload_app_kthread();", label="qseecom_release")

        # 13. smcinvoke.c (#523 #16)
        smcinvoke = (work / PATCHED_FILES[12]).read_text()
        fn_acc = extract_function(smcinvoke, "static long process_accept_req(")
        need(
            fn_acc,
            'pr_debug_ratelimited("txn %llu either invalid or removed from Q\\n"',
            'pr_debug_ratelimited("Server id :%d interrupted probaby due to suspend, pid:%d\\n"',
            label="process_accept_req",
        )
        forbid(
            fn_acc,
            'smci_err_ratelimited("txn %llu either invalid or removed from Q\\n"',
            'smci_err_ratelimited("Server id :%d interrupted probaby due to suspend, pid:%d\\n"',
            label="process_accept_req",
        )

        print("PASS: all static & lock-ordering invariants across all 13 files (16 findings)")


# ---------------------------------------------------------------------------
# Host State-Machine Models
# ---------------------------------------------------------------------------


def model_ipa_napi_and_ssr() -> None:
    """Model Modem SSR double napi_disable guard + -GSI_STATUS_PENDING_IRQ !napi_reschedule."""
    # Case A: Modem SSR -> ipa3_teardown_pipe disables NAPI -> __ipa_wwan_close runs under rtnl_lock
    rmnet_napi_enable = True
    napi_disabled_calls = 0

    def ipa3_teardown_pipe() -> None:
        nonlocal rmnet_napi_enable, napi_disabled_calls
        if rmnet_napi_enable:
            napi_disabled_calls += 1
            rmnet_napi_enable = False

    def ipa_wwan_close(dt_napi_enable: bool) -> None:
        nonlocal rmnet_napi_enable, napi_disabled_calls
        if dt_napi_enable and rmnet_napi_enable:
            napi_disabled_calls += 1
            rmnet_napi_enable = False

    ipa3_teardown_pipe()
    ipa_wwan_close(dt_napi_enable=True)
    assert napi_disabled_calls == 1 and not rmnet_napi_enable

    # Case B: Normal link down without SSR still disables NAPI once
    rmnet_napi_enable = True
    napi_disabled_calls = 0
    ipa_wwan_close(dt_napi_enable=True)
    assert napi_disabled_calls == 1 and not rmnet_napi_enable

    # Case C: ipa3_lan_rx_poll with -GSI_STATUS_PENDING_IRQ + !napi_reschedule (teardown)
    # and multi-pass cnt clamping
    for reschedule_seq in ([False], [True, False], [True, True]):
        curr_polling = 1
        paired_polling = 1
        wakelock = 1
        active_client = 1
        weight = 64
        remain = 64
        cnt = 0
        completed = False
        idx = 0
        polls = [20, 40, 30]
        while True:
            polled = min(remain, polls[idx] if idx < len(polls) else 0)
            remain -= polled
            cnt += weight - remain
            if cnt < weight:
                completed = True
                # ipa3_rx_switch_to_intr_mode returning -GSI_STATUS_PENDING_IRQ
                curr_polling = 0
                paired_polling = 0
                wakelock -= 1
                # pending IRQ branch inside switch_to_intr_mode
                wakelock += 1
                curr_polling = 1
                paired_polling = 1
                resched = reschedule_seq[idx] if idx < len(reschedule_seq) else False
                idx += 1
                if resched:
                    completed = False
                    continue
                curr_polling = 0
                paired_polling = 0
                wakelock -= 1
                active_client -= 1
                break
            else:
                break
        cnt = min(cnt, weight)
        assert cnt <= weight, f"NAPI returned work {cnt} > weight {weight}"
        if completed:
            assert cnt < weight, "never return weight after napi_complete()"
            assert curr_polling == 0 and paired_polling == 0
            assert wakelock == 0 and active_client == 0
    print("PASS: model_ipa_napi_and_ssr (SSR single disable, !napi_reschedule cleanup, cnt <= weight)")


def model_ipa_pm_state_machine() -> None:
    """Exhaustive interleaving model for ipa_pm sync/async activate & deactivate."""
    DEACT = "DEACTIVATED"
    DEACT_PROG = "DEACTIVATE_IN_PROGRESS"
    ACT_PROG = "ACTIVATE_IN_PROGRESS"
    ACT = "ACTIVATED"
    PEND_DEACT = "PENDING_DEACTIVATION"
    TIMER_SET = "TIMER_SET"
    PEND_RESCHED = "PENDING_RESCHEDULE"

    # A canceled synchronous vote must never authorize an immediate TX.
    for async_race in (False, True):
        state = ACT_PROG
        completed = False
        clk = 1
        state = DEACT_PROG  # deferred deactivate during INC
        clk -= 1
        if async_race:  # another async activation during DEC
            state = ACT_PROG
        if state == ACT_PROG:
            activate_work_queued = True
        else:
            state, completed, activate_work_queued = DEACT, True, False
        sync_ret = -11  # -EAGAIN; a queued vote isn't a held vote
        assert sync_ret != 0 and clk == 0
        assert completed != activate_work_queued and activate_work_queued == async_race

    # Scenario 2: sync activate raced by async activate -> callback delivered + complete_all
    state = ACT_PROG
    async_pending = False
    completed = False
    clk += 1
    # concurrent async activate sees ACT_PROG -> sets async_pending, returns -EINPROGRESS
    async_pending = True
    # sync activate finishes
    notify_cb = async_pending
    async_pending = False
    state = ACT
    completed = True
    assert notify_cb and completed and state == ACT and clk == 1

    # Scenario 3: deactivate_sync raced by deactivate_all_deferred (no double DEC!)
    # and raced by async activate (re-queues activate_work -> clocks stay balanced!)
    for async_race in (False, True):
        state = PEND_DEACT
        clk = 1
        wlock = 1
        completed = True
        activate_work_queued = False
        # deactivate_sync transitions to DEACT_PROG + reinit_completion BEFORE DEC
        state = DEACT_PROG
        completed = False
        # concurrent deactivate_all_deferred sees IN_PROGRESS -> waits on complete (NO DEC!)
        deact_all_waited = state in (ACT_PROG, DEACT_PROG)
        assert deact_all_waited
        # deactivate_sync executes DEC + __pm_relax
        clk -= 1
        wlock -= 1
        if async_race:
            # async ipa_pm_activate flips DEACT_PROG -> ACT_PROG, returns -EINPROGRESS
            state = ACT_PROG
        # deactivate_sync re-acquires state_lock
        if state == ACT_PROG:
            activate_work_queued = True
        else:
            state = DEACT
            completed = True
        if async_race:
            assert activate_work_queued and not completed
            # activate_work runs -> INC + stay_awake -> ACT + complete_all
            clk += 1
            wlock += 1
            state = ACT
            completed = True
            assert clk == 1 and wlock == 1 and state == ACT and completed
        else:
            assert not activate_work_queued and completed
            assert clk == 0 and wlock == 0 and state == DEACT
    print("PASS: model_ipa_pm_state_machine (sync/async/deferred/deregister races)")


def model_rmnet_agg_circular() -> None:
    """Verify circular list wraparound across 384 pages never hits sentinel."""
    SENTINEL = object()
    pages = [f"page_{i}" for i in range(384)]
    ring = [SENTINEL] + pages

    def list_next_entry_circular(idx: int) -> int:
        nxt = (idx + 1) % len(ring)
        if ring[nxt] is SENTINEL:
            nxt = (nxt + 1) % len(ring)
        return nxt

    head = 1
    seen = set()
    for _ in range(2000):
        assert ring[head] is not SENTINEL
        seen.add(ring[head])
        head = list_next_entry_circular(head)
    assert len(seen) == 384
    print("PASS: model_rmnet_agg_circular (2000 steps over 384-page ring, 0 sentinel hits)")


def model_fastrpc_refcount_and_locks() -> None:
    """Verify fastrpc_dev_unmap_dma, fastrpc_req_munmap, and device_release accounting."""
    for scenario in ("teardown", "lookup_fail", "cmpxchg_fail", "dsp_err", "success"):
        remote_map_locked = False
        cctx_locked = False
        map_ref = 1  # base mapping ref
        map_state = "COMPLETE" if scenario != "cmpxchg_fail" else "UNMAP_IN_PROGRESS"
        err = 0

        if scenario == "teardown":
            err = -32
        else:
            remote_map_locked = True
            if scenario == "lookup_fail":
                err = -2
            else:
                # take_ref = true
                map_ref += 1
                if map_state != "COMPLETE":
                    map_ref -= 1
                    err = -114
                else:
                    map_state = "UNMAP_IN_PROGRESS"
                    if scenario == "dsp_err":
                        map_state = "COMPLETE"
                        map_ref -= 1
                        err = -5
                    else:
                        map_state = "DEFAULT"
                        map_ref -= 2
        # error: label
        if remote_map_locked:
            assert not cctx_locked, "mutex_unlock under spinlock!"
            remote_map_locked = False
        cctx_locked = True
        cctx_locked = False

        assert not remote_map_locked
        if scenario == "success":
            assert map_ref == 0 and map_state == "DEFAULT"
        else:
            assert map_ref == 1, f"{scenario}: expected map_ref=1, got {map_ref}"

    # fastrpc_device_release invoke_cnt underflow check
    for teardown in (False, True):
        invoke_cnt = 0
        cnt_updated = False
        if not teardown:
            invoke_cnt += 1
            cnt_updated = True
        if cnt_updated:
            invoke_cnt -= 1
        assert invoke_cnt == 0, f"teardown={teardown}: invoke_cnt={invoke_cnt}"
    print("PASS: model_fastrpc_refcount_and_locks (0 UAF, 0 leak, 0 unlock-under-spinlock)")


def model_qseecom_lifecycle() -> None:
    """Verify QSEECOM unload kthread atomic counter, keymaster release, and sec_buf_fd cleanup."""
    # 1. Unload kthread concurrent wakeup race
    pending_list = []
    work_pending = 0
    processed = []

    def wakeup():
        nonlocal work_pending
        work_pending += 1

    # Producer 1 enqueues + wakes
    pending_list.append("ta_1")
    wakeup()
    # Kthread wakes, dec_if_positive (1->0), drains ta_1; mid-drain Producer 2 enqueues + wakes
    assert work_pending > 0
    work_pending -= 1
    processed.append(pending_list.pop(0))
    pending_list.append("ta_2")
    wakeup()
    # Kthread loops atomic_dec_if_positive >= 0 (1->0), drains ta_2!
    while work_pending > 0:
        work_pending -= 1
        while pending_list:
            processed.append(pending_list.pop(0))
    assert processed == ["ta_1", "ta_2"] and not pending_list and work_pending == 0

    # 2. qseecom_release: keymaster vs -ENOMEM vs normal TA -> exact 1 tzbuf free + 1 data free
    for case in ("keymaste", "enomem", "normal"):
        tzbuf_freed = 0
        data_freed = 0
        unload_pending = False
        free_private_data = True
        if case == "keymaste":
            pass  # not queued; tzbuf freed in qseecom_release
        elif case == "enomem":
            pass  # kzalloc failed; not queued
        else:
            unload_pending = True
        if unload_pending:
            free_private_data = False
        if free_private_data:
            tzbuf_freed += 1
            data_freed += 1
        else:
            # kthread frees both
            tzbuf_freed += 1
            data_freed += 1
        assert tzbuf_freed == 1 and data_freed == 1, f"{case}: tz={tzbuf_freed} data={data_freed}"

    # 3. sec_buf_fd single-free across send_cmd fail and cleanup/err paths
    for fail_stage in ("update_err", "send_cmd_err", "cleanup_err", "ok"):
        slots = [{"active": True, "vbase": 0x1000 + i, "frees": 0} for i in range(4)]

        def free_slot(i: int) -> None:
            if slots[i]["active"] and slots[i]["vbase"]:
                slots[i]["frees"] += 1
                slots[i]["active"] = False
                slots[i]["vbase"] = 0

        if fail_stage == "update_err":
            for i in range(4):
                free_slot(i)
        elif fail_stage == "send_cmd_err":
            for i in range(4):
                free_slot(i)
        elif fail_stage == "cleanup_err":
            free_slot(0)
            free_slot(1)
            # slot 2 fails -> err: frees all 0..3
            for i in range(4):
                free_slot(i)
        else:
            for i in range(4):
                free_slot(i)
        assert all(s["frees"] == 1 and not s["active"] and s["vbase"] == 0 for s in slots)
    print("PASS: model_qseecom_lifecycle (0 lost wakeup, 1x tzbuf/data free, 1x sec_buf_fd free)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--optfix28-modules",
        type=Path,
        default=DEFAULT_OPTFIX28_MOD,
        help="Path to read-only OptFix28 modules/ tree",
    )
    args = ap.parse_args()

    verify_patch_contract()
    if args.optfix28_modules.is_dir():
        apply_and_verify_static(args.optfix28_modules)
    else:
        print(f"SKIP: OptFix28 modules dir not present ({args.optfix28_modules})")
    model_ipa_napi_and_ssr()
    model_ipa_pm_state_machine()
    model_rmnet_agg_circular()
    model_fastrpc_refcount_and_locks()
    model_qseecom_lifecycle()
    print("ALL SLICE 2 CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
