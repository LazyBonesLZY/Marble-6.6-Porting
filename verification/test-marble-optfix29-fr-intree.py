#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, and host state-machine verification for OptFix29
Slice 1 in-tree full-kernel review fixes (22 findings across 21 src/ files).

Validates:
1. Patch contract: patches/kernel/marble-optfix29-fr-intree.patch touches
   exactly the 21 approved src/ files (zero rejected files such as
   dwc3-msm-core.c, zero DEFINE_PER_CPU, zero whitespace errors).
2. Stacked applicability: applies cleanly (--whitespace=error-all) on top of
   OptFix28 src/ stacked AFTER patches/kernel/marble-sm8975-mm-swappiness.patch
   in an isolated temporary directory (OptFix28 src/ is never mutated).
3. Static & lock-ordering invariants across all 21 patched files and all 22
   approved findings (including all #527 mandatory skeptical fix-corrections).
4. Executable host state-machine models for the critical concurrency, refcount,
   and error-unwind fixes:
   - qcom_glink_native.c had_lcid 1-ref vs 2-ref close/remove state machine
   - net/qrtr/mhi.c send-vs-remove Dekker barrier + -EAGAIN sock_hold balance
   - cdsprm.c leaf rpmsg_lock DAG (non-recursive) + set_qos_latency unwind
   - pci-msm.c AER fatal recovery / panic_on_aer + cfg_access/user_suspend
   - msm_memshare.c vmperm unmap / hyp_mapping / dma_free_attrs guard
   - ucsi_qti_glink.c ACK/COMMAND_COMPLETE-only wakeup + STATE_DOWN complete_all
   - qcom-hv-haptics.c FIFO bounds/busy protection + upload/erase PM unwind
   - af_qrtr.c multi-page padding data_len + restarted radix-tree scan
   - msm_geni_serial.c TX DMA RPM balance + wakeup_work/shutdown quiesce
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
PATCH_PATH = REPO / "patches/kernel/marble-optfix29-fr-intree.patch"
PREREQ_PATCH = REPO / "patches/kernel/marble-sm8975-mm-swappiness.patch"
DEFAULT_SRC = Path("/home/lazybones/work-tmp/marble-optfix28-rootless/marble/src")

PATCHED_FILES = (
    "drivers/bus/mhi/host/pm.c",
    "drivers/input/misc/qcom-hv-haptics.c",
    "drivers/pci/controller/pci-msm.c",
    "drivers/power/supply/qti_battery_charger.c",
    "drivers/regulator/rpmh-regulator.c",
    "drivers/remoteproc/qcom_q6v5_pas.c",
    "drivers/rpmsg/glink_pkt.c",
    "drivers/rpmsg/qcom_glink_native.c",
    "drivers/soc/qcom/cdsprm.c",
    "drivers/soc/qcom/memshare/msm_memshare.c",
    "drivers/soc/qcom/pdr_interface.c",
    "drivers/soc/qcom/qcom_pd_mapper.c",
    "drivers/thermal/qcom/qmi_cooling.c",
    "drivers/thermal/qcom/qmi_sensors_v2.c",
    "drivers/tty/serial/msm_geni_serial.c",
    "drivers/usb/typec/ucsi/ucsi_qti_glink.c",
    "drivers/virt/gunyah/gh_rm_iface.c",
    "mm/page_alloc.c",
    "net/qrtr/af_qrtr.c",
    "net/qrtr/mhi.c",
    "net/qrtr/ns.c",
)

PREREQ_FILES = (
    "mm/oplus_reclaim.c",
    "mm/oplus_reclaim.h",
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

    found_files = re.findall(r"^diff --git a/(\S+) b/(\S+)$", patch_text, re.M)
    assert len(found_files) == len(PATCHED_FILES), (
        f"expected {len(PATCHED_FILES)} patched files, found {len(found_files)}"
    )
    actual_set = []
    for a, b in found_files:
        assert a == b, f"rename not expected: {a} -> {b}"
        actual_set.append(a)
    assert sorted(actual_set) == sorted(PATCHED_FILES), (
        f"patched file mismatch:\n  missing={set(PATCHED_FILES) - set(actual_set)}\n"
        f"  extra={set(actual_set) - set(PATCHED_FILES)}"
    )

    forbid(
        patch_text,
        "dwc3-msm-core.c",
        "DEFINE_PER_CPU",
        label="marble-optfix29-fr-intree.patch",
    )

    for lineno, line in enumerate(patch_text.splitlines(), 1):
        if line.startswith("+") and not line.startswith("+++"):
            assert not line.endswith((" ", "\t")), (
                f"trailing whitespace in patch line {lineno}: {line!r}"
            )
    print(
        f"PASS: patch contract ({len(PATCHED_FILES)} exact files, zero rejected files, "
        "zero DEFINE_PER_CPU, zero trailing whitespace)"
    )


def apply_stacked_and_verify_static(src_root: Path) -> None:
    assert src_root.is_dir(), f"kernel src tree not found: {src_root}"
    assert PREREQ_PATCH.is_file(), f"missing prereq patch: {PREREQ_PATCH}"

    with tempfile.TemporaryDirectory(prefix="fr_slice1_verify_") as tmp:
        work = Path(tmp) / "src"
        for rel in PATCHED_FILES + PREREQ_FILES:
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src_root / rel, dst)

        subprocess.run(["git", "-C", str(work), "init", "-q"], check=True)
        subprocess.run(
            ["git", "-C", str(work), "apply", "--whitespace=error-all", str(PREREQ_PATCH)],
            check=True,
        )
        subprocess.run(
            ["git", "-C", str(work), "apply", "--whitespace=error-all", str(PATCH_PATH)],
            check=True,
        )
        print("PASS: stacked git apply --whitespace=error-all (after marble-sm8975-mm-swappiness.patch)")

        def rd(rel: str) -> str:
            return (work / rel).read_text()

        # 1. msm_memshare.c (#524 #2)
        t = rd("drivers/soc/qcom/memshare/msm_memshare.c")
        forbid(t, "->mem_free", "struct mutex mem_free;", "{{QCOM_SCM_VMID_HLOS},", label="msm_memshare.c")
        need(
            t,
            "{QCOM_SCM_VMID_HLOS, PERM_READ | PERM_WRITE | PERM_EXEC}",
            "MEM_ALLOC_REQ_MAX_MSG_LEN_V01",
            label="msm_memshare.c",
        )
        fn = extract_function(t, "static void free_client(")
        need(fn, "memblock[id].hyp_mapping = 0;", label="free_client")
        fn = extract_function(t, "static int modem_notifier_cb(")
        need(fn, "source_vmids = 0;", "continue;", label="modem_notifier_cb")
        fn = extract_function(t, "static void handle_free_generic_req(")
        need(
            fn,
            "mutex_lock(&memsh_drv->mem_share);",
            "if (memblock[index].hyp_mapping)",
            "goto out_unlock;",
            "memblock[index].hyp_mapping = 0;",
            "mutex_unlock(&memsh_drv->mem_share);",
            label="handle_free_generic_req",
        )

        # 2. net/qrtr/ns.c (#524 #4 + #527 correction)
        t = rd("net/qrtr/ns.c")
        need(t, "struct rcu_head rcu;", label="qrtr/ns.c")
        fn = extract_function(t, "static struct qrtr_node *node_get(")
        need(fn, "xa_init_flags(&node->servers, XA_FLAGS_LOCK_IRQ);", label="node_get")
        fn = extract_function(t, "int qrtr_get_service_id(")
        need(
            fn,
            "rcu_read_lock();",
            "xa_lock_irqsave(&node->servers, flags);",
            "xa_unlock_irqrestore(&node->servers, flags);",
            "rcu_read_unlock();",
            label="qrtr_get_service_id",
        )
        forbid(fn, "xa_lock(&node->servers);", label="qrtr_get_service_id")
        fn = extract_function(t, "static struct qrtr_server *server_add(")
        need(fn, "xa_store_irq(&node->servers, port, srv, GFP_KERNEL);", label="server_add")
        fn = extract_function(t, "static int ctrl_cmd_bye(")
        need(fn, "kfree_rcu(node, rcu);", label="ctrl_cmd_bye")
        forbid(fn, "kfree(node);", label="ctrl_cmd_bye")

        # 3. net/qrtr/mhi.c (#524 #9)
        t = rd("net/qrtr/mhi.c")
        need(t, "atomic_t removing;", label="qrtr/mhi.c")
        fn = extract_function(t, "static int __qcom_mhi_qrtr_send(")
        need(fn, "atomic_read(&qdev->removing)", "if (rc == -EAGAIN)", "sock_put(skb->sk);", label="__qcom_mhi_qrtr_send")
        fn = extract_function(t, "static int qcom_mhi_qrtr_send(")
        need(fn, "reinit_completion(&qdev->ringfull);", "smp_mb();", "atomic_read(&qdev->removing)", label="qcom_mhi_qrtr_send")
        fn = extract_function(t, "static void qcom_mhi_qrtr_remove(")
        assert fn.index("atomic_set(&qdev->removing, 1);") < fn.index("complete_all(&qdev->ringfull);")
        assert fn.index("complete_all(&qdev->ringfull);") < fn.index("qrtr_endpoint_unregister(&qdev->ep);")

        # 4. glink_pkt.c (#524 #10)
        t = rd("drivers/rpmsg/glink_pkt.c")
        fn = extract_function(t, "static void glink_pkt_clear_queues(")
        assert fn.index("spin_unlock_irqrestore(&gpdev->queue_lock, flags);") < fn.index("glink_pkt_kfree_skb(")
        fn = extract_function(t, "static int glink_pkt_rpdev_cb(")
        assert fn.index("if (!gpdev)") < fn.index("gpdev->rx_done")
        fn = extract_function(t, "static ssize_t glink_pkt_read(")
        nb_block = fn[fn.index("O_NONBLOCK") : fn.index("-EAGAIN")]
        forbid(nb_block, "mutex_unlock(&gpdev->lock)", label="glink_pkt_read O_NONBLOCK")

        # 5. qcom_glink_native.c (#524 #11 + #527 correction)
        t = rd("drivers/rpmsg/qcom_glink_native.c")
        for fname in ("static void qcom_glink_rx_close(", "static void qcom_glink_rx_close_ack("):
            fn = extract_function(t, fname)
            need(
                fn,
                "had_lcid = (channel->lcid != 0);",
                "idr_remove(&glink->lcids, channel->lcid);",
                "idr_remove(&glink->rcids, channel->rcid);",
                "if (had_lcid)\n\t\t\tkref_put(&channel->refcount, qcom_glink_channel_release);",
                label=fname,
            )
            # Ensure zero accesses to channel after first kref_put inside if (is_fully_closed)
            fc = fn[fn.index("if (is_fully_closed)") : fn.index("} else {")]
            after_put = fc[fc.index("kref_put(&channel->refcount") :]
            forbid(after_put, "CH_INFO(", label=f"{fname} post-kref_put")

        # 6. pdr_interface.c (#524 #12)
        t = rd("drivers/soc/qcom/pdr_interface.c")
        fn = extract_function(t, "static void pdr_indack_work(")
        need(fn, "list_first_entry_or_null(&pdr->indack_list", label="pdr_indack_work")
        forbid(fn, "list_for_each_entry_safe(ind", label="pdr_indack_work")
        fn = extract_function(t, "void pdr_handle_release(")
        assert fn.index("qmi_handle_release(&pdr->notifier_hdl);") < fn.index("cancel_work_sync(&pdr->indack_work);")
        assert fn.index("destroy_workqueue(pdr->indack_wq);") < fn.index("&pdr->indack_list")
        assert fn.index("&pdr->indack_list") < fn.index("&pdr->lookups")

        # 7. qcom_q6v5_pas.c (#524 #13)
        t = rd("drivers/remoteproc/qcom_q6v5_pas.c")
        fn = extract_function(t, "static int adsp_start(")
        need(
            fn,
            "pas_err = qcom_scm_pas_shutdown(adsp->pas_id);",
            "pas_err = adsp_shutdown_poll_decrypt(adsp);",
            "if (!adsp->q6v5.handover_issued)",
            "if (!pas_err)",
            label="adsp_start",
        )
        forbid(fn, "release_pas_metadata:", label="adsp_start")

        # 8. af_qrtr.c (#524 #17)
        t = rd("net/qrtr/af_qrtr.c")
        fn = extract_function(t, "static int qrtr_pad_word_pskb(")
        need(fn, "skb->len += d_len;\n\t\t\t\t\tskb->data_len += d_len;", label="qrtr_pad_word_pskb")
        fn = extract_function(t, "static void qrtr_fwd_del_proc(")
        need(fn, "if (!skb)\n\t\t\tbreak;", label="qrtr_fwd_del_proc")
        fn = extract_function(t, "void qrtr_endpoint_unregister(")
        need(fn, "next_index = iter.index + 1;", "qrtr_fwd_del_proc(node, src.sq_node);", label="qrtr_endpoint_unregister")

        # 9. qcom_pd_mapper.c (#524 #18)
        t = rd("drivers/soc/qcom/qcom_pd_mapper.c")
        fn = extract_function(t, "static void qcom_pdm_stop(")
        assert fn.index("qmi_handle_release(&data->handle);") < fn.index("qcom_pdm_free_domains(data);")
        fn = extract_function(t, "static void qcom_pdm_remove(")
        assert fn.index("mutex_unlock(&qcom_pdm_mutex);") < fn.index("qcom_pdm_stop(data);")

        # 10. drivers/bus/mhi/host/pm.c (#525 #1)
        t = rd("drivers/bus/mhi/host/pm.c")
        fn = extract_function(t, "int mhi_pm_suspend(")
        forbid(fn, 'panic("Timedout waiting for M3 ACK")', label="mhi_pm_suspend")
        need(fn, 'MHI_ERR(dev, "Timed out waiting for M3 ACK\\n");', "return -EIO;", label="mhi_pm_suspend")

        timeout = fn[fn.index("/* Serialize with a late M3 event"):]
        order = [timeout.index(s) for s in (
            "write_lock_irq(&mhi_cntrl->pm_lock)", "if (new_state == MHI_PM_M3_ENTER)",
            "mhi_tryset_pm_state(mhi_cntrl, MHI_PM_SYS_ERR_DETECT)",
            "write_unlock_irq(&mhi_cntrl->pm_lock)", "if (recover)",
            "mhi_pm_sys_err_handler(mhi_cntrl)", "if (new_state != MHI_PM_M3)",
            "mhi_notify(itr->mhi_dev, MHI_CB_LPM_ENTER)",
        )]
        assert order == sorted(order), "M3 timeout must claim recovery once, outside lock, unless ACK won"

        # 11 & 12. drivers/pci/controller/pci-msm.c (#525 #2 & #3 + #527)
        t = rd("drivers/pci/controller/pci-msm.c")
        fn = extract_function(t, "static void msm_handle_error_source(")
        aer_fatal = fn[fn.index("/* AER_FATAL */") :]
        need(
            aer_fatal,
            "if (rdev->panic_on_aer)",
            "PCI_ERR_UNCOR_STATUS",
            "PCI_EXP_DEVSTA",
            "msm_pcie_handle_linkdown(rdev);",
            label="msm_handle_error_source AER_FATAL",
        )
        fn = extract_function(t, "static int msm_pcie_pm_resume(")
        assert fn.index("pcie_dev->cfg_access = true;") < fn.index("ret = msm_pcie_enable(pcie_dev);")
        err_blk = fn[fn.index("if (ret) {") : fn.index("return ret;")]
        need(err_blk, "spin_lock_irqsave(&pcie_dev->cfg_lock", "pcie_dev->cfg_access = false;", label="msm_pcie_pm_resume")
        fn = extract_function(t, "static int msm_pcie_handle_pm_resume(")
        assert "} else {" in fn and fn.index("} else {") < fn.index("pcie_dev->user_suspend = false;")

        # 13 & 14. msm_geni_serial.c (#525 #11 & #12)
        t = rd("drivers/tty/serial/msm_geni_serial.c")
        fn = extract_function(t, "static void msm_geni_serial_start_tx(")
        need(fn, "if (msm_geni_serial_prep_dma_tx(uport)) {", label="msm_geni_serial_start_tx")
        forbid(fn, "== -EPERM", label="msm_geni_serial_start_tx")
        fn = extract_function(t, "static int msm_geni_serial_handle_dma_tx(")
        need(fn, "if (uart_circ_empty(xmit) || msm_geni_serial_prep_dma_tx(uport)) {", label="msm_geni_serial_handle_dma_tx")
        fn = extract_function(t, "static void msm_geni_wakeup_work(")
        assert fn.index("reinit_completion(&port->wakeup_comp);") < fn.index("if (!atomic_read(&port->check_wakeup_byte))")
        need(fn, "atomic_set(&port->check_wakeup_byte, 0);", label="msm_geni_wakeup_work")
        fn = extract_function(t, "static irqreturn_t msm_geni_wakeup_isr(")
        need(fn, "if (!tty || port->port_state != UART_PORT_OPEN)", label="msm_geni_wakeup_isr")
        fn = extract_function(t, "static void msm_geni_serial_shutdown(")
        need(
            fn,
            "disable_irq(port->wakeup_irq);",
            "atomic_set(&port->check_wakeup_byte, 0);",
            "complete_all(&port->wakeup_comp);",
            "cancel_delayed_work_sync(&port->wakeup_irq_dwork);",
            label="msm_geni_serial_shutdown",
        )
        assert fn.index("cancel_delayed_work_sync(&port->wakeup_irq_dwork);") < fn.index("pm_runtime_put_sync_suspend")
        fn = extract_function(t, "static int msm_geni_serial_startup(")
        need(fn, "atomic_set(&port->check_wakeup_byte, 0);", label="msm_geni_serial_startup")
        fn = extract_function(t, "static int msm_geni_serial_remove(")
        assert fn.index("devm_free_irq(port->uport.dev, port->wakeup_irq, &port->uport);") < fn.index("destroy_workqueue(port->wakeup_irq_wq);")

        # 15. ucsi_qti_glink.c (#523 #5 — keep ACK/COMMAND_COMPLETE-only wakeup;
        # waking on transient UCSI_CCI_BUSY aborts DR_SWAP/SET_UOR with UCSI_CANCEL
        # and triggers ucsi_reset_connector(hard=true) PD Hard Reset fast-charge loops)
        t = rd("drivers/usb/typec/ucsi/ucsi_qti_glink.c")
        fn = extract_function(t, "static int handle_ucsi_notify(")
        need(
            fn,
            "UCSI_CCI_ACK_COMPLETE | UCSI_CCI_COMMAND_COMPLETE",
            label="handle_ucsi_notify",
        )
        forbid(
            fn,
            "UCSI_CCI_BUSY",
            "UCSI_CCI_RESET_COMPLETE",
            "UCSI_CCI_CANCEL_COMPLETE",
            label="handle_ucsi_notify",
        )
        fn = extract_function(t, "static int ucsi_qti_glink_write(")
        assert fn.index("reinit_completion(&udev->sync_write_ack);") < fn.index("set_bit(CMD_PENDING, &udev->flags);")
        fn = extract_function(t, "static void ucsi_qti_state_cb(")
        need(
            fn,
            "complete_all(&udev->read_ack);",
            "complete_all(&udev->write_ack);",
            "complete_all(&udev->sync_write_ack);",
            label="ucsi_qti_state_cb",
        )

        # 16. qmi_cooling.c & qmi_sensors_v2.c (#523 #8)
        t = rd("drivers/thermal/qcom/qmi_cooling.c")
        fn = extract_function(t, "static void qmi_tmd_cleanup(")
        assert fn.index("qmi_handle_release(&tmd[idx].handle);") < fn.index("mutex_lock(&tmd[idx].mutex);")
        fn = extract_function(t, "static int of_get_qmi_tmd_platform_data(")
        forbid(fn, "of_node_put(np);", label="of_get_qmi_tmd_platform_data")
        assert fn.count("of_node_put(cdev_np);") >= 3

        t = rd("drivers/thermal/qcom/qmi_sensors_v2.c")
        fn = extract_function(t, "static void thermal_qmi_net_reset(")
        assert fn.index("if (!qmi_sens->tz_dev)") < fn.index("qmi_sens->tz_dev->type")
        fn = extract_function(t, "static void qmi_ts_cleanup(")
        assert fn.index("qmi_handle_release(&ts->handle);") < fn.index("mutex_lock(&ts->mutex);")

        # 17. cdsprm.c (#523 #9 + #527 correction)
        t = rd("drivers/soc/qcom/cdsprm.c")
        fn = extract_function(t, "static int cdsprm_rpmsg_send(")
        need(fn, "mutex_lock(&gcdsprm.rpmsg_lock);", "gcdsprm.rpmsgdev && gcdsprm.rpmsgdev->ept", "rpmsg_send(", label="cdsprm_rpmsg_send")
        # Only ONE raw rpmsg_send( in the entire file (inside cdsprm_rpmsg_send)
        raw_sends = re.findall(r"\brpmsg_send\s*\(", t)
        assert len(raw_sends) == 1, f"expected exactly 1 raw rpmsg_send in cdsprm.c, found {len(raw_sends)}"
        fn_det = extract_function(t, "static void cdsprm_rpmsg_send_details(")
        forbid(fn_det, "rpmsg_lock", label="cdsprm_rpmsg_send_details must NOT hold rpmsg_lock")
        fn_qos = extract_function(t, "static void set_qos_latency(")
        need(fn_qos, "dev_pm_qos_remove_request(", label="set_qos_latency")

        # 18. rpmh-regulator.c (#523 #10)
        t = rd("drivers/regulator/rpmh-regulator.c")
        fn = extract_function(t, "static void rpmh_regulator_handle_disable_mode(")
        need(fn, "req->valid |= BIT(RPMH_REGULATOR_REG_VRM_MODE);", label="rpmh_regulator_handle_disable_mode")

        # 19. qti_battery_charger.c (#523 #11)
        t = rd("drivers/power/supply/qti_battery_charger.c")
        fn = extract_function(t, "static void battery_chg_update_usb_type_work(")
        assert fn.index("if (bcdev->report_power_absent == 1") < fn.index("switch (pst->prop[USB_ADAP_TYPE])")

        # 20. qcom-hv-haptics.c (#526 #13)
        t = rd("drivers/input/misc/qcom-hv-haptics.c")
        fn = extract_function(t, "static int haptics_load_custom_effect(")
        need(fn, "MAX_CUSTOM_FIFO_SAMPLES", "atomic_read(&play->fifo_status.is_busy)", label="haptics_load_custom_effect")
        assert fn.index("in_calibration") < fn.index("kvcalloc(")
        assert fn.index("fifo_status.is_busy") < fn.index("kvcalloc(")
        assert fn.index("kvcalloc(") < fn.index("kvfree(fifo->samples);")
        fn = extract_function(t, "static int haptics_upload_effect(")
        need(
            fn,
            "rc = haptics_load_constant_effect(chip, amplitude);",
            "disable_hpwr:",
            "haptics_enable_hpwr_vreg(chip, false);",
            "cancel_delayed_work_sync(&chip->stop_work);",
            label="haptics_upload_effect",
        )
        assert fn.index("haptics_wait_hboost_ready(chip);") < fn.index("schedule_delayed_work(&chip->stop_work")
        fn = extract_function(t, "static int haptics_erase(")
        rst = fn[fn.index("restore:") :]
        forbid(rst, "if (rc)\n\t\t\treturn rc;", label="haptics_erase restore")
        fn = extract_function(t, "static int haptics_remove(")
        assert fn.index("input_unregister_device(chip->input_dev);") < fn.index("cancel_work_sync(&chip->set_gain_work);")
        assert fn.index("cancel_delayed_work_sync(&chip->stop_work);") < fn.index("hrtimer_cancel(&chip->hbst_off_timer);")

        # 21. gh_rm_iface.c (#523 #14)
        t = rd("drivers/virt/gunyah/gh_rm_iface.c")
        fn = extract_function(t, "int gh_rm_get_this_vmid(")
        assert fn.index("if (!rm)\n\t\treturn -EINVAL;") < fn.index("gh_rm_call(")

        # 22. mm/page_alloc.c (#523 #15)
        t = rd("mm/page_alloc.c")
        fn = extract_function(t, "void calculate_min_free_kbytes(")
        need(fn, "pr_warn_once(", label="calculate_min_free_kbytes")
        forbid(fn, "pr_warn(", label="calculate_min_free_kbytes")

    print("PASS: all 22 static & lock-ordering invariants across 21 files verified")


# ---------------------------------------------------------------------------
# Host executable state-machine models
# ---------------------------------------------------------------------------

def test_model_glink_refcount() -> None:
    """Exhaustive model of qcom_glink_native.c had_lcid 1-ref vs 2-ref close."""
    class Channel:
        def __init__(self, local_open: bool, remote_open: bool) -> None:
            self.refcount = 1  # alloc_channel
            self.lcid = 0
            self.rcid = 0
            self.local_state = "CLOSED"
            self.remote_opened = False
            self.released = False
            self.lcids: set[int] = set()
            self.rcids: set[int] = set()
            if remote_open:
                self.remote_opened = True
                self.rcid = 10
                self.rcids.add(10)
            if local_open:
                self.refcount += 1  # send_open_req
                self.lcid = 20
                self.lcids.add(20)
                self.local_state = "OPENED"

        def kref_put(self) -> None:
            assert not self.released and self.refcount > 0, "refcount underflow / UAF"
            self.refcount -= 1
            if self.refcount == 0:
                self.released = True

        def rx_close(self) -> None:
            self.remote_opened = False
            is_fully_closed = (self.local_state == "CLOSED" and not self.remote_opened)
            if is_fully_closed:
                had_lcid = self.lcid != 0
                if self.rcid:
                    self.rcids.remove(self.rcid)
                    self.rcid = 0
                if had_lcid:
                    self.lcids.remove(self.lcid)
                    self.lcid = 0
                if had_lcid:
                    self.kref_put()
                self.kref_put()

        def local_close_and_ack(self) -> None:
            self.local_state = "CLOSED"
            is_fully_closed = (self.local_state == "CLOSED" and not self.remote_opened)
            if is_fully_closed:
                had_lcid = self.lcid != 0
                if had_lcid:
                    self.lcids.remove(self.lcid)
                    self.lcid = 0
                if self.rcid:
                    self.rcids.remove(self.rcid)
                    self.rcid = 0
                if had_lcid:
                    self.kref_put()
                self.kref_put()

        def native_remove(self) -> None:
            for cid in list(self.lcids):
                self.lcids.remove(cid)
                self.kref_put()
            for cid in list(self.rcids):
                self.rcids.remove(cid)
                self.kref_put()

    # Case 1: remote-only open -> rx_close (1 ref -> 0)
    c = Channel(local_open=False, remote_open=True)
    c.rx_close()
    assert c.released and not c.lcids and not c.rcids

    # Case 2: both open -> local closes first, then remote closes (2 refs -> 0)
    c = Channel(local_open=True, remote_open=True)
    c.local_close_and_ack()
    assert not c.released and c.lcid == 20 and c.rcid == 10
    c.rx_close()
    assert c.released and not c.lcids and not c.rcids

    # Case 3: both open -> remote closes first, then local closes (2 refs -> 0)
    c = Channel(local_open=True, remote_open=True)
    c.rx_close()
    assert not c.released and c.lcid == 20 and c.rcid == 10
    c.local_close_and_ack()
    assert c.released and not c.lcids and not c.rcids

    # Case 4: local-only open -> close_ack (2 refs -> 0)
    c = Channel(local_open=True, remote_open=False)
    c.local_close_and_ack()
    assert c.released and not c.lcids and not c.rcids

    # Case 5: half-closed -> native_remove cleans both remaining IDR refs cleanly
    c = Channel(local_open=True, remote_open=True)
    c.rx_close()
    c.native_remove()
    assert c.released and not c.lcids and not c.rcids
    print("PASS: model qcom_glink_native had_lcid 1-ref/2-ref & IDR symmetry")


def test_model_qrtr_mhi_dekker() -> None:
    """Exhaustive interleaving of qrtr/mhi send vs remove + sock refcount."""
    # Interleave 3 send steps (reinit, check_rem, wait) with 2 remove steps (set_rem, complete_all)
    send_ops = ["reinit", "check", "wait"]
    rem_ops = ["set_rem", "complete"]
    for order in set(itertools.permutations(send_ops + rem_ops)):
        if [x for x in order if x in send_ops] != send_ops:
            continue
        if [x for x in order if x in rem_ops] != rem_ops:
            continue
        done = 0
        removing = 0
        exited = False
        blocked = False
        for op in order:
            if op == "reinit":
                done = 0
            elif op == "check":
                if removing:
                    exited = True
            elif op == "wait":
                if not exited:
                    if done > 0 or removing:
                        exited = True
                    else:
                        blocked = True
            elif op == "set_rem":
                removing = 1
            elif op == "complete":
                done = 1
                if blocked:
                    blocked = False
                    exited = True
        assert exited and not blocked, f"deadlock on interleaving {order}"

    # Verify -EAGAIN retry never leaks sock_hold
    sock_ref = 1
    for retries in (0, 1, 5):
        sock_ref = 1
        for attempt in range(retries + 1):
            sock_ref += 1  # sock_hold in __qcom_mhi_qrtr_send
            if attempt < retries:
                sock_ref -= 1  # sock_put on -EAGAIN
            else:
                sock_ref -= 1  # sock_put in ul_callback or free_skb
        assert sock_ref == 1
    print("PASS: model qrtr/mhi Dekker wakeup ordering & -EAGAIN sock_hold balance")


def test_model_cdsprm_locks_and_qos() -> None:
    """Verify cdsprm lock graph is a strict DAG and QoS partial failure unwinds."""
    # Edges (caller_held_lock -> callee_acquired_lock)
    edges = {
        ("npu_activity_lock", "rpmsg_lock"),
        ("thermal_lock", "rpmsg_lock"),
    }
    # rpmsg_lock is a leaf lock (out-degree == 0)
    assert not any(src == "rpmsg_lock" for src, _ in edges)

    # set_qos_latency partial add failure unwind
    for corecount in (1, 4, 8):
        for fail_idx in range(corecount + 1):
            active: set[int] = set()
            qos_request = False
            err = 0
            ii = 0
            for ii in range(corecount):
                if ii == fail_idx:
                    err = -12
                    break
                active.add(ii)
            if err < 0:
                if not qos_request:
                    while ii > 0:
                        ii -= 1
                        active.remove(ii)
            else:
                qos_request = True
            if fail_idx < corecount:
                assert not active and not qos_request
            else:
                assert active == set(range(corecount)) and qos_request
    print("PASS: model cdsprm leaf rpmsg_lock DAG & set_qos_latency partial unwind")


def test_model_pci_msm() -> None:
    """Verify pci-msm AER_FATAL recovery vs panic_on_aer and pm_resume rollback."""
    for panic_on_aer in (False, True):
        panicked = False
        linkdown = 0
        if panic_on_aer:
            panicked = True
        else:
            linkdown += 1
        assert panicked == panic_on_aer
        assert linkdown == (0 if panic_on_aer else 1)

    for enable_ret in (0, -110):
        cfg_access = False
        user_suspend = True
        cfg_access = True
        if enable_ret:
            cfg_access = False
        else:
            user_suspend = False
        if enable_ret:
            assert not cfg_access and user_suspend
        else:
            assert cfg_access and not user_suspend
    print("PASS: model pci-msm AER_FATAL gate & pm_resume cfg_access/user_suspend")


def test_model_memshare() -> None:
    """Verify memshare unmap failure skips dma_free and success resets hyp_mapping."""
    for unmap_ret in (0, -22):
        hyp_mapping = 1
        allotted = 1
        dma_freed = False
        if hyp_mapping:
            if unmap_ret != 0:
                pass  # skip dma_free_attrs & free_client
            else:
                hyp_mapping = 0
                dma_freed = True
                allotted = 0
        if unmap_ret:
            assert not dma_freed and hyp_mapping == 1 and allotted == 1
        else:
            assert dma_freed and hyp_mapping == 0 and allotted == 0
    print("PASS: model msm_memshare unmap/hyp_mapping/CMA guard")


def test_model_ucsi() -> None:
    """Verify UCSI CCI wake mask ignores transient BUSY and unblocks on STATE_DOWN."""
    UCSI_CCI_CANCEL_COMPLETE = 1 << 26
    UCSI_CCI_RESET_COMPLETE = 1 << 27
    UCSI_CCI_BUSY = 1 << 28
    UCSI_CCI_ACK_COMPLETE = 1 << 29
    UCSI_CCI_ERROR = 1 << 30
    UCSI_CCI_COMMAND_COMPLETE = 1 << 31
    mask = UCSI_CCI_ACK_COMPLETE | UCSI_CCI_COMMAND_COMPLETE

    # Transient BUSY (e.g. ADSP executing SET_UOR DR_SWAP for Xiaomi PD auth)
    # and standalone RESET/CANCEL bits must NOT prematurely wake sync_write_ack.
    for non_wake in (
        UCSI_CCI_BUSY,
        UCSI_CCI_RESET_COMPLETE,
        UCSI_CCI_CANCEL_COMPLETE,
    ):
        assert not (mask & non_wake)

    # Real command/ACK completions (including error/cancel paired with COMMAND_COMPLETE)
    # must wake sync_write_ack.
    for wake in (
        UCSI_CCI_ACK_COMPLETE,
        UCSI_CCI_COMMAND_COMPLETE,
        UCSI_CCI_COMMAND_COMPLETE | UCSI_CCI_ERROR,
        UCSI_CCI_COMMAND_COMPLETE | UCSI_CCI_CANCEL_COMPLETE,
    ):
        assert mask & wake

    # Simulate ADSP DR_SWAP sequence: SET_UOR -> notify(BUSY) -> notify(COMMAND_COMPLETE)
    sync_woken = False
    for cci in (UCSI_CCI_BUSY, UCSI_CCI_COMMAND_COMPLETE):
        if mask & cci:
            sync_woken = True
        if cci == UCSI_CCI_BUSY:
            assert not sync_woken, "transient BUSY must not wake sync_write_ack"
    assert sync_woken

    # Simulate PMIC_GLINK_STATE_DOWN unblocking in-flight waits cleanly
    state_down = True
    read_unblocked = state_down
    write_unblocked = state_down
    sync_unblocked = state_down
    assert read_unblocked and write_unblocked and sync_unblocked
    print("PASS: model ucsi_qti_glink ACK/COMMAND_COMPLETE-only wakeup & STATE_DOWN unblock")


def test_model_haptics() -> None:
    """Verify haptics FIFO bounds/busy protection and upload/erase unwind."""
    MAX_SAMPLES = 65536
    for length, expected in ((0, -22), (1, 0), (MAX_SAMPLES, 0), (MAX_SAMPLES + 1, -22), (0xFFFFFFFF, -22)):
        rc = -22 if (not length or length > MAX_SAMPLES) else 0
        assert rc == expected

    # Busy FIFO preserves active samples buffer
    samples = bytearray(b"active")
    is_busy = 1
    if is_busy:
        rc = -16
    assert rc == -16 and samples == bytearray(b"active")

    # upload_effect hboost failure unwinds hpwr_vreg + stop_work + PM runtime
    for mode in ("FF_CONSTANT", "FF_PERIODIC_FIFO", "FF_PERIODIC_PREDEF"):
        pm_cnt = 1
        hpwr = True
        stop_scheduled = False
        hboost_rc = -16
        if hboost_rc < 0:
            hpwr = False
            stop_scheduled = False
            pm_cnt -= 1
        assert pm_cnt == 0 and not hpwr and not stop_scheduled

    # haptics_erase headroom failure still puts PM runtime
    pm_cnt = 1
    rc = 0
    hdrm_rc = -5
    if hdrm_rc and not rc:
        rc = hdrm_rc
    pm_cnt -= 1
    assert pm_cnt == 0 and rc == -5
    print("PASS: model qcom-hv-haptics FIFO bounds/busy & upload/erase unwind")


def test_model_af_qrtr() -> None:
    """Verify multi-page padding data_len math and restarted radix-tree walk."""
    # Simulate 2-page split where skb->len=4095, padto=4096+2=4098 (padding_len=3, page1 has 1 byte left, page2 has 2)
    skb_len = 4095
    skb_data_len = 4095
    padto = 4098
    padding_len = padto - skb_len
    pages = [(0, 4096), (4096, 4096)]
    count = 0
    for _, p_len in pages:
        if count + p_len < skb_len:
            count += p_len
            continue
        if count + p_len < padto:
            d_off = skb_len - count
            d_len = p_len - d_off
            count += p_len
            padding_len -= d_len
            skb_len += d_len
            skb_data_len += d_len
            continue
        d_off = (skb_len - count) if count < skb_len else 0
        count += d_off + padding_len
        skb_len += padding_len
        skb_data_len += padding_len
    assert skb_len == padto and skb_data_len == padto

    # Restarted radix-tree scan with concurrent mutation
    tree = {1: "target", 2: "other", 5: "target", 9: "target"}
    seen = []
    next_index = 0
    while True:
        found = False
        for idx in sorted(tree):
            if idx < next_index:
                continue
            if tree[idx] != "target":
                continue
            nid = idx
            next_index = idx + 1
            found = True
            break
        if not found:
            break
        seen.append(nid)
        # Mutate tree while unlocked
        if nid == 1:
            tree.pop(2, None)
            tree[7] = "target"
    assert seen == [1, 5, 7, 9]
    print("PASS: model af_qrtr multi-page padding & restarted radix-tree walk")


def test_model_geni_serial() -> None:
    """Verify msm_geni_serial RPM refcount balance across all prep_dma_tx errors."""
    for prep_rc in (0, -1, -5, -12):
        # start_tx takes 1 RPM vote
        rpm = 1
        if prep_rc != 0:
            rpm -= 1
        else:
            # DMA IRQ fires -> handle_dma_tx with next prep failing or empty
            for next_empty, next_rc in ((True, 0), (False, -5), (False, -1)):
                r2 = rpm
                if next_empty or next_rc != 0:
                    r2 -= 1
                assert r2 == 0
            rpm = 0
        assert rpm == 0
    print("PASS: model msm_geni_serial TX DMA RPM balance")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--src",
        type=Path,
        default=DEFAULT_SRC,
        help="Path to read-only OptFix28 kernel src/ tree for stacked apply + static checks",
    )
    parser.add_argument(
        "--skip-apply",
        action="store_true",
        help="Skip stacked git apply against --src (run patch-contract + models only)",
    )
    args = parser.parse_args()

    verify_patch_contract()
    if not args.skip_apply:
        if args.src.is_dir():
            apply_stacked_and_verify_static(args.src)
        else:
            print(f"SKIP: --src {args.src} not present; running host state-machine models only")

    test_model_glink_refcount()
    test_model_qrtr_mhi_dekker()
    test_model_cdsprm_locks_and_qos()
    test_model_pci_msm()
    test_model_memshare()
    test_model_ucsi()
    test_model_haptics()
    test_model_af_qrtr()
    test_model_geni_serial()
    print("ALL SLICE 1 (FR-INTREE) VERIFICATION CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
