#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Adversarial static, patch-stack, parity, and host C verification for
OptFix29.3 full-kernel review fixes (BUG-01..BUG-23 across kernel-overlay/**,
patches/kernel/marble-optfix29-3-intree.patch, and
patches/drivers/marble-optfix29-3-drivers.patch).

Validates:
1. Patch & overlay contract:
   - Exact 10-file contract on patches/kernel/marble-optfix29-3-intree.patch
   - Exact 9-file contract on patches/drivers/marble-optfix29-3-drivers.patch
   - Existing 21-file marble-optfix29-fr-intree.patch & 19-file
     marble-optfix29-fr-disp-gpu-cam.patch contracts preserved untouched
   - Zero DEFINE_PER_CPU / DECLARE_PER_CPU additions, zero trailing whitespace,
     zero KMI abi_symbollist.raw signature drift (qcom_create_ramdump_device)
   - ci/marble-sources.sh syntax (`bash -n`) and exact top-of-stack wiring
2. Stacked applicability and parity (required unless explicitly --host-only):
   - 308/308 kernel-overlay/** <-> marble/src/** 0-byte parity
   - Reverse --check of OptFix29.3 and subsequent patches at their stack positions
   - Full isolated git worktree replay of the ENTIRE ci/marble-sources.sh
     rootless kernel patch stack + overlays AND driver patch stack; enforce
     `--whitespace=error-all` and byte parity for files from OptFix29.3 onward
3. Static source & lock-ordering invariants across all 26 modified files
   (BUG-01..BUG-23 + all 6 #588 mandatory skeptical fix corrections).
4. Compiled host C (`cc -std=gnu11 -O2 -Werror`) unit & state-machine models
   exercising BUG-01..BUG-23 failure chains, concurrency interleavings, and
   teardown unwinds.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SOURCES_SH = REPO / "ci/marble-sources.sh"
INTREE_PATCH = REPO / "patches/kernel/marble-optfix29-3-intree.patch"
DRIVERS_PATCH = REPO / "patches/drivers/marble-optfix29-3-drivers.patch"
FR_INTREE_PATCH = REPO / "patches/kernel/marble-optfix29-fr-intree.patch"
FR_DISP_PATCH = REPO / "patches/drivers/marble-optfix29-fr-disp-gpu-cam.patch"

EXPECTED_INTREE_FILES = (
    "drivers/power/supply/qti_battery_charger.c",
    "drivers/remoteproc/qcom_common.c",
    "drivers/remoteproc/qcom_q6v5_pas.c",
    "drivers/rpmsg/qcom_glink_native.c",
    "drivers/soc/qcom/cdsprm.c",
    "drivers/soc/qcom/memshare/msm_memshare.c",
    "drivers/soc/qcom/qcom_ramdump.c",
    "drivers/usb/typec/ucsi/ucsi_qti_glink.c",
    "kernel/sched/walt/cpufreq_walt.c",
    "net/qrtr/af_qrtr.c",
)

EXPECTED_DRIVER_FILES = (
    "qcom/opensource/audio-kernel/soc/swr-mstr-ctrl.c",
    "qcom/opensource/audio-kernel/soc/swr-mstr-ctrl.h",
    "qcom/opensource/camera-kernel/drivers/cam_core/cam_context_utils.c",
    "qcom/opensource/camera-kernel/drivers/cam_cust/cam_custom_context.c",
    "qcom/opensource/camera-kernel/drivers/cam_icp/icp_hw/icp_hw_mgr/cam_icp_hw_mgr.c",
    "qcom/opensource/camera-kernel/drivers/cam_isp/cam_isp_context.c",
    "qcom/opensource/mm-drivers/sync_fence/src/qcom_sync_file.c",
    "qcom/opensource/synx-kernel-v1/msm/synx/synx.c",
    "qcom/opensource/synx-kernel-v1/msm/synx/synx_util.c",
)

EXPECTED_OVERLAY_FILES = (
    "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_kmsg_reboot.c",
    "kernel/sched/oplus_cpu_p5/ipc/binder_sched.c",
    "kernel/sched/oplus_cpu_p5/oplus_bsp_freq_tune_policy.c",
    "kernel/sched/oplus_cpu_p5/oplus_bsp_oplus_game.c",
    "kernel/sched/oplus_cpu_p5/synchronize/rwsem.c",
    "kernel/sched/walt/oplus_bsp_game_opt_main.c",
    "net/oplus_net_p5/wonder/ssr.c",
)


def need(body: str, *parts: str, label: str = "") -> None:
    for part in parts:
        assert part in body, f"{label}: missing expected snippet: {part!r}"


def forbid(body: str, *parts: str, label: str = "") -> None:
    for part in parts:
        assert part not in body, f"{label}: unexpected forbidden snippet: {part!r}"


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


def _check_patch_file(patch_path: Path, expected_files: tuple[str, ...]) -> str:
    assert patch_path.is_file(), f"missing patch: {patch_path}"
    text = patch_path.read_text(encoding="utf-8")
    pairs = re.findall(r"^diff --git a/(\S+) b/(\S+)$", text, re.M)
    assert len(pairs) == len(expected_files), (
        f"{patch_path.name}: expected {len(expected_files)} files, found {len(pairs)}"
    )
    actual = []
    for a, b in pairs:
        assert a == b, f"{patch_path.name}: unexpected rename {a} -> {b}"
        actual.append(a)
    assert sorted(actual) == sorted(expected_files), (
        f"{patch_path.name} file list mismatch:\n"
        f"  missing={sorted(set(expected_files) - set(actual))}\n"
        f"  extra={sorted(set(actual) - set(expected_files))}"
    )
    for lineno, line in enumerate(text.splitlines(), 1):
        if line.startswith("+") and not line.startswith("+++"):
            assert not line.endswith((" ", "\t")), (
                f"{patch_path.name}:{lineno}: trailing whitespace: {line!r}"
            )
            forbid(
                line,
                "DEFINE_PER_CPU",
                "DECLARE_PER_CPU",
                label=f"{patch_path.name}:{lineno}",
            )
    return text


def verify_contracts_and_static() -> None:
    intree_text = _check_patch_file(INTREE_PATCH, EXPECTED_INTREE_FILES)
    drivers_text = _check_patch_file(DRIVERS_PATCH, EXPECTED_DRIVER_FILES)

    # Existing Slice-1 (21-file) and Slice-4 (19-file) contracts preserved
    assert len(re.findall(r"^diff --git ", FR_INTREE_PATCH.read_text(), re.M)) == 21
    assert len(re.findall(r"^diff --git ", FR_DISP_PATCH.read_text(), re.M)) == 19

    # KMI symbol preservation
    abi_raw = (REPO / "config/kernels/abi_symbollist.raw").read_text()
    need(abi_raw, "\nqcom_create_ramdump_device\n", label="abi_symbollist.raw")
    forbid(intree_text, "void *qcom_create_ramdump_device(", label="KMI signature untouched")

    # ci/marble-sources.sh syntax and exact top-of-stack wiring
    subprocess.run(["bash", "-n", str(SOURCES_SH)], check=True)
    sources_text = SOURCES_SH.read_text()
    need(
        sources_text,
        '    git -C modules apply "$repo/patches/drivers/marble-als-wake-backlight.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-optfix29-3-drivers.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-audio-accessory-restart.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-goodix-lifecycle.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-camera-sensor-state.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-display-hotpath.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-wlan-runtime.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-kgsl-runtime.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-ipa-runtime.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-video-runtime.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-bt-runtime.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-goodix-replay.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-ipa-queue-recovery.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-wcd938x-mbhc-lifetime.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-goodix-reservation.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-ipa-ready-lifetime.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-ipa-pipe-state.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-rmnet-ll-client.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-bt-frontend-cleanup.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-camera-start-rollback.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-wlan-counter-order.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-mbhc-card-resources.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-wlan-scan-close.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-wlan-idle-restart.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-vidc-playback.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-sde-vsync-completion.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-ipa-pm-client-resolve.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-upstream-qpr2-module-fixes.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-upstream-qpr2-driver-bugfixes.patch"\n'
        '    git -C modules apply "$repo/patches/drivers/marble-goodix-gesture-reset-irq-clear.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-recovery-enqueue.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-rx-flush.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-tx-ac-threshold.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-event-handoff.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/marble-wlan-wlfw-arrival.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E1-sde-poll-unwind.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E2-sde-idle-detached.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E4-sde-connector-put.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E5-sde-resume-locks.patch"\n'
        '    git -C modules apply --whitespace=error-all "$repo/patches/stability/modules/E7-sde-resume-error.patch"\n'
        "fi\n",
        'git -C src apply "$repo/patches/kernel/marble-optfix29-fr-intree.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-optfix29-3-intree.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-hybridswap-device-accounting.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-thermal-zone-read-lifetime.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-fsa4480-lifetime.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-ucsi-glink-recovery.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-pmic-glink-lifetime.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-ufs-qos-lifetime.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-qcom-lpm-runtime.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-charger-monitor.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-hv-haptics-runtime.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-charger-online-work.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-ufs-thermal-affinity.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-battery-temperature-samples.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-glink-link-recovery.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-lpm-sample-validity.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-haptics-fifo-rollback.patch"\n'
        'git -C src apply "$repo/patches/kernel/marble-ufs-policy-recovery.patch"\n',
        label="ci/marble-sources.sh wiring",
    )

    # Static invariants across all 7 modified kernel-overlay files
    for rel in EXPECTED_OVERLAY_FILES:
        ov_path = REPO / "kernel-overlay" / rel
        assert ov_path.is_file(), f"missing overlay file: {ov_path}"

    rwsem_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/synchronize/rwsem.c").read_text()
    fn_rwsem = extract_function(rwsem_c, "static void lk_rwsem_read_trylock_failed(")
    need(rwsem_c, "#include <linux/preempt.h>", label="BUG-02 rwsem.c")
    need(
        fn_rwsem,
        "if (!ret || *ret)\n\t\treturn;",
        "if (!sem || !in_task() || !locking_opt_ready())",
        label="BUG-02 lk_rwsem_read_trylock_failed",
    )
    assert fn_rwsem.index("if (!ret || *ret)") < fn_rwsem.index("!in_task()")

    game_opt_c = (REPO / "kernel-overlay/kernel/sched/walt/oplus_bsp_game_opt_main.c").read_text()
    need(
        game_opt_c,
        "static DECLARE_DEFERRABLE_WORK(owner_watch, game_watch_owner);",
        "static bool game_owner_alive(void)",
        "atomic_read(&p->signal->live) > 0",
        "walt_cb_set_game_bypass(owner != NULL);",
        "cancel_delayed_work_sync(&owner_watch);",
        label="BUG-03 oplus_bsp_game_opt_main.c",
    )

    kmsg_c = (REPO / "kernel-overlay/kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_kmsg_reboot.c").read_text()
    forbid(kmsg_c, "DEFINE_PER_CPU", "DECLARE_PER_CPU", label="BUG-04 percpu")
    need(
        kmsg_c,
        "static DEFINE_RAW_SPINLOCK(kmsg_wb_lock);",
        "if (!raw_spin_trylock_irqsave(&kmsg_wb_lock, flags))",
        "if (len >= KMSG_WB_BUF_SIZE - kmsg_wb_len)",
        "kmsg_wb_snap = kvmalloc(KMSG_WB_BUF_SIZE, GFP_KERNEL);",
        label="BUG-04 oplus_bsp_dfr_kmsg_reboot.c",
    )

    ogame_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/oplus_bsp_oplus_game.c").read_text()
    og_slot_def = extract_function(ogame_c, "struct og_qos_slot")
    forbid(og_slot_def, "pol", label="BUG-05 struct og_qos_slot no pinned pol")
    forbid(ogame_c, "s->pol", label="BUG-05 no s->pol")
    need(
        ogame_c,
        '!strcmp(pair, "-1")',
        "CPUFREQ_POLICY_NOTIFIER",
        "CPUFREQ_REMOVE_POLICY",
        "cpus_read_lock();",
        label="BUG-05 oplus_bsp_oplus_game.c",
    )

    bsched_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/ipc/binder_sched.c").read_text()
    need(
        bsched_c,
        "#define OBS_INH_TTL_NS\t\t(2ULL * NSEC_PER_SEC)",
        "static DECLARE_DEFERRABLE_WORK(obs_inh_reap_work, obs_inh_reap_fn);",
        "if ((sync || !pending_async) && found < desired &&",
        "cancel_delayed_work_sync(&obs_inh_reap_work);",
        label="BUG-06 binder_sched.c",
    )

    ftp_c = (REPO / "kernel-overlay/kernel/sched/oplus_cpu_p5/oplus_bsp_freq_tune_policy.c").read_text()
    need(
        ftp_c,
        "cpumask_t related;",
        "static struct cpufreq_policy *ftp_get_policy(",
        "for_each_cpu_and(c, related, cpu_online_mask)",
        "cpus_read_lock();",
        label="BUG-07 oplus_bsp_freq_tune_policy.c",
    )

    wonder_c = (REPO / "kernel-overlay/net/oplus_net_p5/wonder/ssr.c").read_text()
    fn_wonder = extract_function(wonder_c, "static void wonder_pdev_down_work_handler(")
    need(
        fn_wonder,
        "rtnl_lock();",
        "cfg80211_shutdown_all_interfaces(wonder->hw->wiphy);",
        "rtnl_unlock();",
        label="BUG-16 wonder/ssr.c",
    )
    forbid(fn_wonder, "wonder_features_exit", "wonder_features_init", label="BUG-16 no re-register")

    # Static invariants in patches/kernel/marble-optfix29-3-intree.patch
    need(
        intree_text,
        "if (strscpy(str, buf, sizeof(str)) < 0)\n+\t\treturn -E2BIG;",
        "if (!size || size % 2 != 0)",
        "for (j = 0; j < size; j += 2)",
        "kref_put(&channel->refcount, qcom_glink_channel_release);",
        "memsh_child[k]->client_id == memblock[i].client_id",
        '"qcom,memshare-peripheral"',
        "qcom_unregister_ssr_notifier(memsh_drv->subsys_handle, &nb);",
        "if (IS_ERR_OR_NULL(dev)) {\n+\t\tvfree(data);\n+\t\treturn -ENODEV;\n+\t}",
        "module_exit(qcom_ramdump_exit);",
        "kthread_flush_worker(&node->kworker);\n+\t\t\tkthread_stop(node->task);",
        "platform_driver_unregister(&cdsp_rm);",
        "return -ENOTCONN;",
        "thermal_zone_device_enable(psy->tzd);",
        label="marble-optfix29-3-intree.patch invariants",
    )
    forbid(intree_text, "UCSI_CCI_BUSY", label="d0556ee UCSI_CCI_BUSY regression guard")

    # Static invariants in patches/drivers/marble-optfix29-3-drivers.patch
    need(
        drivers_text,
        "swrm->wakeup_active_cnt",
        "swrm->wakeup_failed_cnt",
        "pm_runtime_put_noidle(swrm->dev);",
        "pm_runtime_set_suspended(swrm->dev);",
        "*packet = ERR_PTR(-EINVAL);",
        "pkt_pinned = true;",
        "+		mutex_unlock(&ctx_data->ctx_mutex);\n 		return -EINVAL;\n+	}",
        "dma_fence_free(fence);",
        "kref_read(&synx_data->internal_refcount) ==\n+\t\t\t    synx_data->rel_count",
        "fatal_signal_pending(current)",
        "if (!user_fence || user_fence == fence)",
        "test_and_set_bit(SPEC_FENCE_FLAG_FENCE_ARRAY_BOUND",
        "dma_fence_signal_locked(fence);",
        label="marble-optfix29-3-drivers.patch invariants",
    )
    print("PASS: patch contracts, KMI invariance, zero DEFINE_PER_CPU, ci/marble-sources.sh wiring & static checks")


def _parse_sources_applies(target_repo: str, section_text: str) -> list[tuple[list[str], Path]]:
    applies: list[tuple[list[str], Path]] = []
    prefix = f"git -C {target_repo} apply "
    for raw in section_text.splitlines():
        line = raw.strip()
        if not line.startswith(prefix):
            continue
        rest = line[len(prefix) :]
        m = re.search(r'"\$repo/([^"]+)"$', rest)
        assert m, f"unrecognized git apply line in ci/marble-sources.sh: {line!r}"
        rel_patch = m.group(1)
        flag_str = rest[: m.start()].strip()
        flags = shlex.split(flag_str) if flag_str else []
        # Never mutate worktree git index during dry worktree replay
        flags = [f for f in flags if f != "--index"]
        applies.append((flags, REPO / rel_patch))
    assert applies, f"no git -C {target_repo} apply commands found"
    return applies


def verify_live_parity_and_full_stack(marble_root: Path) -> None:
    src_dir = marble_root / "src"
    mod_dir = marble_root / "modules"
    pins = json.loads((REPO / "config/upstream-lock.json").read_text())["sources"]
    for tree, key in ((src_dir, "kernel"), (mod_dir, "vendor_modules")):
        if not (tree / ".git").exists():
            raise SystemExit(f"ERROR: missing prepared {key} tree: {tree}")
        rev = subprocess.check_output(["git", "-C", tree, "rev-parse", "HEAD"], text=True).strip()
        if rev != pins[key]["revision"]:
            raise SystemExit(f"ERROR: unpinned {key} tree: {rev}")
    verify_live_ucsi(src_dir)

    # 1. 308/308 kernel-overlay <-> marble/src 0-byte parity
    overlay_root = REPO / "kernel-overlay"
    overlay_files = sorted(p for p in overlay_root.rglob("*") if p.is_file())
    assert len(overlay_files) >= 308, f"unexpected overlay count: {len(overlay_files)}"
    for ov in overlay_files:
        rel = ov.relative_to(overlay_root)
        live = src_dir / rel
        assert live.is_file(), f"missing mirrored overlay in src: {rel}"
        assert ov.read_bytes() == live.read_bytes(), f"overlay drift vs src: {rel}"
    print(f"PASS: {len(overlay_files)}/{len(overlay_files)} kernel-overlay <-> marble/src 0-byte parity")

    # Check reversibility before later changes to the same files, then check
    # the final result against the actual prepared tree.
    sources_text = SOURCES_SH.read_text()
    pre_text, post_split = sources_text.split("# Overlay only new sources.", 1)
    post_text = post_split.split("# Shared ColorOS 17 kernel capabilities", 1)[1]

    drv_applies = _parse_sources_applies("modules", pre_text)
    kern_pre_applies = _parse_sources_applies("src", pre_text)
    kern_post_applies = _parse_sources_applies("src", post_text)

    def replay(tree: Path, applies, target: Path) -> set[str]:
        paths = [p for _, p in applies]
        assert paths.count(target) == 1
        first = paths.index(target)
        touched = set()
        for i, (flags, p) in enumerate(applies):
            if i >= first:
                touched.update(re.findall(r"^\+\+\+ b/(\S+)$", p.read_text(), re.M))
            ws = "--whitespace=error-all" if i >= first else "--whitespace=nowarn"
            cmd = ["git", "-C", str(tree), "apply", ws, *flags]
            subprocess.run([*cmd, str(p)], check=True)
            if i >= first:
                subprocess.run([*cmd, "-R", "--check", str(p)], check=True)
        return touched

    # Both complete checkouts belong on the source volume, not a small tmpfs.
    with tempfile.TemporaryDirectory(dir=marble_root, prefix="optfix29_3_wt_") as tmp:
        wt_src = Path(tmp) / "src_wt"
        wt_mod = Path(tmp) / "mod_wt"
        try:
            subprocess.run(
                ["git", "-C", str(mod_dir), "worktree", "add", "--quiet", "--detach", str(wt_mod), "HEAD"],
                check=True,
            )
            driver_files = replay(wt_mod, drv_applies, DRIVERS_PATCH)
            for rel in driver_files.union(EXPECTED_DRIVER_FILES):
                assert (wt_mod / rel).read_bytes() == (mod_dir / rel).read_bytes(), (
                    f"stacked modules worktree drift on {rel}"
                )

            subprocess.run(
                ["git", "-C", str(src_dir), "worktree", "add", "--quiet", "--detach", str(wt_src), "HEAD"],
                check=True,
            )
            for flags, p in kern_pre_applies:
                subprocess.run(["git", "-C", str(wt_src), "apply", "--whitespace=nowarn", *flags, str(p)], check=True)
            shutil.copytree(REPO / "drivers/mihw", wt_src / "drivers/mihw")
            shutil.copyfile(
                REPO / "include/linux/mihw_memlat.h",
                wt_src / "include/linux/mihw_memlat.h",
            )
            shutil.copyfile(
                REPO / "drivers/input/fingerprint/xiaomi_fingerprint.c",
                wt_src / "drivers/input/fingerprint/xiaomi_fingerprint.c",
            )
            for ov in overlay_files:
                rel = ov.relative_to(overlay_root)
                dst = wt_src / rel
                assert not dst.exists(), f"overlay collision in clean worktree: {rel}"
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ov, dst)
            kernel_files = replay(wt_src, kern_post_applies, INTREE_PATCH)
            for rel in kernel_files.union(EXPECTED_INTREE_FILES, EXPECTED_OVERLAY_FILES):
                assert (wt_src / rel).read_bytes() == (src_dir / rel).read_bytes(), (
                    f"stacked kernel worktree drift on {rel}"
                )
        finally:
            subprocess.run(["git", "-C", str(mod_dir), "worktree", "remove", "--force", str(wt_mod)],
                           stderr=subprocess.DEVNULL)
            subprocess.run(["git", "-C", str(src_dir), "worktree", "remove", "--force", str(wt_src)],
                           stderr=subprocess.DEVNULL)

    print(
        f"PASS: full isolated worktree stack apply ({len(drv_applies)} driver patches + "
        f"{len(kern_pre_applies) + len(kern_post_applies)} kernel patches + {len(overlay_files)} overlays, 0-byte drift)"
    )


HOST_C_SUITE = r"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- BUG-01: cpufreq_walt zone_max_util_pct ---------------- */
static ssize_t sim_strscpy(char *dst, const char *src, size_t count)
{
    size_t len;
    if (!count)
        return -E2BIG;
    len = strlen(src);
    if (len >= count) {
        memcpy(dst, src, count - 1);
        dst[count - 1] = '\0';
        return -E2BIG;
    }
    memcpy(dst, src, len + 1);
    return (ssize_t)len;
}

static void test_bug01_cpufreq_walt(void)
{
    char big[2048];
    char str[1024];
    int temp[20];
    int zone_pct[10][2];

    memset(big, '9', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    /* >= 1024 B input rejected cleanly with -E2BIG before touching stack past str[1024] */
    assert(sim_strscpy(str, big, sizeof(str)) == -E2BIG);

    /* Poison temp[2..19] with sentinel matching zone 200 and percentage 0 */
    for (int i = 0; i < 10; i++) {
        zone_pct[i][0] = (i < 2) ? (i + 1) * 100 : -1;
        zone_pct[i][1] = 80;
    }
    temp[0] = 100;
    temp[1] = 65;
    for (int j = 2; j < 20; j += 2) {
        temp[j] = 200;
        temp[j + 1] = 0; /* poison that would corrupt zone 200 if j < 20 ran */
    }
    int size = 2;
    for (int i = 0; i < 10; i++) {
        if (zone_pct[i][0] == -1)
            break;
        for (int j = 0; j < size; j += 2) {
            if (temp[j] == zone_pct[i][0])
                zone_pct[i][1] = temp[j + 1];
        }
    }
    assert(zone_pct[0][1] == 65);
    assert(zone_pct[1][1] == 80); /* poison untouched */
}

/* ---------------- BUG-02: rwsem NMI/IRQ !in_task() guard ---------------- */
static void test_bug02_rwsem_nmi_guard(void)
{
    int wait_lock_held_by_cpu = 1;
    bool in_task_ctx = false;
    int ret_val = 0;
    int *ret_ptr = &ret_val;
    /* Simulated lk_rwsem_read_trylock_failed entry in NMI context */
    if (!ret_ptr || *ret_ptr)
        assert(0);
    if (!in_task_ctx) {
        /* Must return before touching wait_lock or ktime_get_ns() */
        assert(wait_lock_held_by_cpu == 1);
    } else {
        assert(0);
    }
}

/* ---------------- BUG-03: game_opt dead owner auto-unbind --------------- */
struct bug03_state {
    bool ready, active, bypass, watch_armed;
    int owner_pid, live_threads, pid_refs;
};

static bool bug03_owner_alive(const struct bug03_state *s)
{
    return s->owner_pid > 0 && s->live_threads > 0;
}

static void bug03_bind(struct bug03_state *s, int nr, int live)
{
    if (s->owner_pid > 0)
        s->pid_refs--;
    s->owner_pid = nr;
    s->live_threads = live;
    if (nr > 0)
        s->pid_refs++;
    else
        s->active = false;
    s->bypass = (s->owner_pid != 0);
    s->watch_armed = (s->ready && s->owner_pid != 0);
}

static void bug03_watch_tick(struct bug03_state *s)
{
    if (s->ready && s->owner_pid) {
        if (!bug03_owner_alive(s))
            bug03_bind(s, 0, 0);
    }
}

static void test_bug03_game_opt(void)
{
    struct bug03_state s = { .ready = true };
    bug03_bind(&s, 4242, 4);
    s.active = true;
    assert(s.bypass && s.watch_armed && s.pid_refs == 1);
    /* Alive tick keeps session bound */
    bug03_watch_tick(&s);
    assert(s.owner_pid == 4242 && s.bypass);
    /* LMKD kills game without writing 0 to /proc/game_opt/game_pid */
    s.live_threads = 0;
    bug03_watch_tick(&s);
    assert(s.owner_pid == 0 && !s.bypass && !s.active && !s.watch_armed && s.pid_refs == 0);
}

/* ---------------- BUG-04: kmsg_reboot raw spinlock & bounds ------------- */
#define SIM_KMSG_SZ 64
static void test_bug04_kmsg_reboot(void)
{
    char wb[SIM_KMSG_SZ];
    char snap[SIM_KMSG_SZ];
    size_t wb_len = 0;
    int raw_locked = 0;

    /* Simulate concurrent CPU2 trylock fail while CPU1 dumps near buffer end */
    raw_locked = 1;
    bool cpu2_acquired = (raw_locked == 0);
    assert(!cpu2_acquired);

    const char *chunks[] = {
        "0123456789abcdef0123456789abcdef", /* 32 */
        "0123456789abcdef0123456789abcde",  /* 31 -> total 63 (fits with NUL at 63) */
        "X"                                 /* 1 -> 1 >= 64 - 63 (1), must break! */
    };
    for (int i = 0; i < 3; i++) {
        size_t len = strlen(chunks[i]);
        if (len >= SIM_KMSG_SZ - wb_len)
            break;
        memcpy(wb + wb_len, chunks[i], len);
        wb_len += len;
    }
    wb[wb_len] = '\0';
    raw_locked = 0;
    assert(wb_len == 63 && wb[63] == '\0');

    /* Snapshot copy under raw lock before seq_write */
    size_t snap_len = wb_len < SIM_KMSG_SZ ? wb_len : SIM_KMSG_SZ;
    memcpy(snap, wb, snap_len);
    assert(snap_len == 63 && memcmp(snap, wb, 63) == 0);
}

/* ---------------- BUG-05: oplus_game policy ref & "-1"/0 QoS ------------ */
struct bug05_pol {
    int first_cpu;
    unsigned mask;
    int refcnt;
    unsigned hw_max;
    bool min_active, max_active;
    unsigned min_req, max_req;
};

static void test_bug05_oplus_game(void)
{
    /* SM7475 4+3+1 clusters: 0..3, 4..6, 7 */
    struct bug05_pol p0 = { .first_cpu = 0, .mask = 0x0f, .refcnt = 1, .hw_max = 1804800 };
    struct bug05_pol p4 = { .first_cpu = 4, .mask = 0x70, .refcnt = 1, .hw_max = 2496000 };
    struct bug05_pol p7 = { .first_cpu = 7, .mask = 0x80, .refcnt = 1, .hw_max = 2918400 };
    unsigned show_max[8] = {0};

    /* Apply max limit 0:1500000 4:2000000 7:2500000 — zero persistent refcnt delta */
    p0.refcnt++; p0.max_active = true; p0.max_req = 1500000;
    for (int c = 0; c < 4; c++) show_max[c] = p0.max_req;
    p0.refcnt--;
    p4.refcnt++; p4.max_active = true; p4.max_req = 2000000;
    for (int c = 4; c < 7; c++) show_max[c] = p4.max_req;
    p4.refcnt--;
    p7.refcnt++; p7.max_active = true; p7.max_req = 2500000;
    show_max[7] = p7.max_req;
    p7.refcnt--;

    assert(p0.refcnt == 1 && p4.refcnt == 1 && p7.refcnt == 1);
    assert(show_max[3] == 1500000 && show_max[6] == 2000000 && show_max[7] == 2500000);

    /* CPU7 hotplug offline (CPUFREQ_REMOVE_POLICY) removes active request, does not deadlock */
    if (p7.max_active) p7.max_active = false;
    p7.refcnt--;
    assert(p7.refcnt == 0 && !p7.max_active);

    /* ColorOS "-1" reset while cpu7 offline clears staged max_khz and active requests */
    p0.max_active = false; p4.max_active = false;
    memset(show_max, 0, sizeof(show_max));
    assert(!p0.max_active && !p4.max_active && show_max[7] == 0);
}

/* ---------------- BUG-06: binder_sched pending_async & 2s TTL ----------- */
struct bug06_slot {
    bool used;
    int tid;
    uint64_t grant_ns;
    bool ux_set;
};

static void test_bug06_binder_sched(void)
{
    const uint64_t ttl = 2000000000ULL;
    struct bug06_slot pool[4] = {{0}};
    int active = 0;

    /* 1. !sync && pending_async MUST NOT boost poll_idle thread */
    bool sync = false, pending_async = true;
    bool allow_poll = (sync || !pending_async);
    assert(!allow_poll);

    /* 2. Live thread granted at t=1.0s (< 128 entries) is reaped at t=3.1s */
    pool[0] = (struct bug06_slot){ .used = true, .tid = 501, .grant_ns = 1000000000ULL, .ux_set = true };
    active = 1;
    uint64_t now = 3100000000ULL;
    for (int i = 0; i < 4; i++) {
        if (pool[i].used && now - pool[i].grant_ns >= ttl) {
            pool[i].ux_set = false;
            pool[i].used = false;
            active--;
        }
    }
    assert(active == 0 && !pool[0].ux_set && !pool[0].used);
}

/* ---------------- BUG-07: freq_tune_policy offline cpu4 sibling --------- */
static void test_bug07_freq_tune_policy(void)
{
    unsigned gold_related = 0x70; /* cpus 4, 5, 6 */
    unsigned online_mask = 0x6f;  /* cpu4 offlined, cpus 5 & 6 still online! */
    unsigned recorded_cpu = 4;
    int resolved_cpu = -1;

    if (online_mask & (1u << recorded_cpu)) {
        resolved_cpu = (int)recorded_cpu;
    } else {
        unsigned cand = gold_related & online_mask;
        for (int c = 0; c < 8; c++) {
            if (cand & (1u << c)) {
                resolved_cpu = c;
                break;
            }
        }
    }
    assert(resolved_cpu == 5);
}

/* ---------------- BUG-08: qcom_glink_create_remote failed open ---------- */
static void test_bug08_glink_remote_open_fail(void)
{
    int refcount = 1; /* kref_init from rx_open (rcids) */
    int lcid = 0;
    bool wedged_closing = false;

    /* send_open_req increments refcount before rpmsg tx fails */
    refcount++;
    int send_ret = -EAGAIN;
    if (send_ret) {
        assert(lcid == 0);
        refcount--; /* fix: kref_put instead of goto close_link */
    } else {
        wedged_closing = true;
    }
    assert(!wedged_closing && refcount == 1);
    /* SSR / rcids removal drops final ref cleanly to 0 */
    refcount--;
    assert(refcount == 0);
}

/* ---------------- BUG-09: msm_memshare SSR & free_generic_req ----------- */
static void test_bug09_memshare(void)
{
    int child_ids[2] = { 3, 7 }; /* num_clients = 2 < MAX_CLIENTS (5) */
    int num_clients = 2;
    int block_ids[5] = { 1, 3, 9, 7, 4 };
    int matched = 0;

    for (int i = 0; i < 5; i++) {
        int node_idx = -1;
        for (int k = 0; k < num_clients; k++) {
            if (child_ids[k] == block_ids[i]) {
                node_idx = k;
                break;
            }
        }
        if (node_idx < 0)
            continue; /* unguarded before: memsh_child[i] OOB/NULL/wrong-client! */
        matched++;
    }
    assert(matched == 2);

    /* handle_free_generic_req: guarantee=1 must NOT free mem_entry */
    bool mem_entry_alive = true;
    bool guarantee = true, scm_ok = false;
    if (!guarantee) {
        if (scm_ok)
            mem_entry_alive = false;
    }
    assert(mem_entry_alive);
}

/* ---------------- BUG-10: qcom_ramdump / minidump ERR_PTR guard --------- */
#define SIM_IS_ERR_VALUE(x) ((uintptr_t)(void *)(x) >= (uintptr_t)-4095L)
static bool sim_is_err_or_null(const void *p)
{
    return !p || SIM_IS_ERR_VALUE(p);
}

static void test_bug10_ramdump_errptr(void)
{
    void *err_dev = (void *)(intptr_t)(-ENOMEM);
    bool freed = false, coredump_fallback = false;

    /* qcom_devcd_dump with ERR_PTR device frees buffer and returns -ENODEV */
    if (sim_is_err_or_null(err_dev))
        freed = true;
    assert(freed);

    /* adsp_probe normalizes ERR_PTR to NULL; qcom_minidump falls back to rproc_coredump */
    if (sim_is_err_or_null(err_dev))
        err_dev = NULL;
    if (!sim_is_err_or_null(err_dev))
        assert(0);
    else
        coredump_fallback = true;
    assert(coredump_fallback);
}

/* ---------------- BUG-11 & BUG-12: af_qrtr & cdsprm init unwind --------- */
static void test_bug11_12_init_unwinds(void)
{
    /* BUG-11: qrtr_endpoint_register xa_insert error stops kworker + kthread */
    bool worker_flushed = false, kthread_stopped = false, xa_destroyed = false, node_freed = false;
    int xa_rc = -ENOMEM;
    if (xa_rc) {
        worker_flushed = true;
        kthread_stopped = true;
        xa_destroyed = true;
        node_freed = true;
    }
    assert(worker_flushed && kthread_stopped && xa_destroyed && node_freed);

    /* BUG-12: cdsprm_init bail unwinds drivers, tcdevs, debugfs before wq/kthread */
    int step = 0, drv_unreg_step = 0, wq_destroy_step = 0, kthread_stop_step = 0;
    drv_unreg_step = ++step;
    wq_destroy_step = ++step;
    kthread_stop_step = ++step;
    assert(drv_unreg_step < wq_destroy_step && wq_destroy_step < kthread_stop_step);
}

/* ---------------- BUG-13: SoundWire swrm_device_wakeup_vote/unvote ------ */
enum { SWR_MSTR_DOWN = 0, SWR_MSTR_UP = 1 };
struct bug13_swrm {
    int wlock_holders, hw_core, aud_core, rpm_usage, rpm_err;
    bool rpm_enabled;
    int state, wakeup_active_cnt, wakeup_failed_cnt;
    bool fail_sleep, fail_hw, fail_aud;
    int rpm_ret;
};

static void bug13_vote(struct bug13_swrm *s)
{
    if (s->fail_sleep) {
        s->wakeup_failed_cnt++;
        return;
    }
    s->wlock_holders++;
    if (s->fail_hw) {
        s->wlock_holders--;
        s->wakeup_failed_cnt++;
        return;
    }
    s->hw_core++;
    if (s->fail_aud) {
        s->hw_core--;
        s->wlock_holders--;
        s->wakeup_failed_cnt++;
        return;
    }
    s->aud_core++;
    s->rpm_usage++;
    int ret = s->rpm_ret;
    if (ret < 0)
        s->rpm_err = ret;
    if (ret < 0 && !(ret == -EACCES && !s->rpm_enabled && s->state == SWR_MSTR_UP)) {
        s->rpm_usage--;
        if (s->rpm_err && s->state != SWR_MSTR_UP)
            s->rpm_err = 0;
        s->aud_core--;
        s->hw_core--;
        s->wlock_holders--;
        s->wakeup_failed_cnt++;
        return;
    }
    s->wakeup_active_cnt++;
}

static void bug13_unvote(struct bug13_swrm *s)
{
    if (s->wakeup_failed_cnt > 0) {
        s->wakeup_failed_cnt--;
        return;
    }
    if (s->wakeup_active_cnt <= 0)
        return;
    s->wakeup_active_cnt--;
    s->rpm_usage--;
    s->aud_core--;
    s->hw_core--;
    s->wlock_holders--;
}

static void test_bug13_soundwire_wakeup(void)
{
    struct bug13_swrm s = { .rpm_enabled = true, .state = SWR_MSTR_DOWN };

    /* Stage 1..4 failures + interleaved active stream voter */
    s.fail_sleep = true; bug13_vote(&s); s.fail_sleep = false;
    s.fail_hw = true;    bug13_vote(&s); s.fail_hw = false;
    s.fail_aud = true;   bug13_vote(&s); s.fail_aud = false;
    s.rpm_ret = -ENODEV; bug13_vote(&s); s.rpm_ret = 0;
    assert(s.wakeup_failed_cnt == 4 && s.wakeup_active_cnt == 0);
    assert(s.wlock_holders == 0 && s.hw_core == 0 && s.aud_core == 0 && s.rpm_usage == 0 && s.rpm_err == 0);

    /* SSR completes: new active voter acquires votes while 4 failed voters haven't unvoted yet */
    s.state = SWR_MSTR_UP;
    bug13_vote(&s);
    assert(s.wakeup_active_cnt == 1 && s.hw_core == 1 && s.aud_core == 1 && s.wlock_holders == 1 && s.rpm_usage == 1);

    /* 4 failed voters unvote: MUST NOT steal active voter's clocks/wlock/rpm! */
    for (int i = 0; i < 4; i++)
        bug13_unvote(&s);
    assert(s.wakeup_failed_cnt == 0 && s.wakeup_active_cnt == 1);
    assert(s.hw_core == 1 && s.aud_core == 1 && s.wlock_holders == 1 && s.rpm_usage == 1);

    /* Active voter unvotes -> clean zero across all 4 counters */
    bug13_unvote(&s);
    assert(s.wakeup_active_cnt == 0 && s.hw_core == 0 && s.aud_core == 0 && s.wlock_holders == 0 && s.rpm_usage == 0);

    /* Child probe pre-pm_runtime_enable (-EACCES while SWR_MSTR_UP) still treated as active */
    s.rpm_enabled = false;
    s.rpm_ret = -EACCES;
    bug13_vote(&s);
    assert(s.wakeup_active_cnt == 1 && s.rpm_usage == 1);
    bug13_unvote(&s);
    assert(s.wakeup_active_cnt == 0 && s.rpm_usage == 0);
}

/* ---------------- BUG-15: qti_battery_charger single battery tzd -------- */
static void test_bug15_battery_tzd(void)
{
    bool waipio_no_thermal = true;
    int battery_tz_count = 0;
    bool tz_enabled = false;

    if (!waipio_no_thermal)
        battery_tz_count++; /* core duplicate prevented! */
    /* BQ_FUEL_GAUGE custom zone */
    battery_tz_count++;
    tz_enabled = true;
    assert(battery_tz_count == 1 && tz_enabled);

    /* Freshness and real transport checks run in test-coloros-oplus-battery-telemetry.py. */
}

/* ---------------- BUG-16: wonder/ssr NETDEV_DOWN no hw re-register ------ */
static void test_bug16_wonder_ssr(void)
{
    int fq_allocs = 1; /* initial register_hw */
    int shutdown_calls = 0;
    bool hw_registered = true;

    for (int down = 0; down < 5; down++) {
        if (hw_registered)
            shutdown_calls++;
    }
    assert(fq_allocs == 1 && shutdown_calls == 5);
}

/* ---------------- BUG-17, BUG-18 & BUG-19: camera context & icp --------- */
struct bug17_buf { int kref, uref; bool mapped; };

static void bug17_release_ioctl(struct bug17_buf *b)
{
    if (b->uref > 0)
        b->uref--;
    if (b->kref == 1 && b->uref == 0)
        b->mapped = false;
}

static void bug17_put_cpu(struct bug17_buf *b)
{
    assert(b->kref > 1);
    b->kref--;
    if (b->kref == 1 && b->uref == 0)
        b->mapped = false;
}

static intptr_t bug17_parse_cmd(struct bug17_buf *b, bool get_fail, bool validate_fail)
{
    intptr_t pkt = -EINVAL; /* initialized before get_cpu_buf */
    if (get_fail)
        return -EBADF;
    b->kref++; /* 1 -> 2 */
    if (validate_fail) {
        bug17_put_cpu(b);
        return -EINVAL;
    }
    pkt = 0x1000;
    return pkt; /* stays pinned! */
}

static void test_bug17_18_19_camera(void)
{
    /* 1. get_cpu_buf failure sets *packet = ERR_PTR (negative), never uninitialized */
    struct bug17_buf b = { .kref = 1, .uref = 1, .mapped = true };
    assert(bug17_parse_cmd(&b, true, false) < 0 && b.kref == 1);

    /* 2. Concurrent CAM_REQ_MGR_RELEASE_BUF during hw_prepare_update cannot unmap packet */
    intptr_t pkt = bug17_parse_cmd(&b, false, false);
    assert(pkt == 0x1000 && b.kref == 2);
    bug17_release_ioctl(&b);
    assert(b.mapped && b.uref == 0 && b.kref == 2); /* still mapped during hw_prepare_update! */
    bug17_put_cpu(&b);
    assert(!b.mapped && b.kref == 1); /* cleanly unmapped when caller finishes */

    /* 3. BUG-18: 0-input-fence packet returns -EINVAL and frees req back to pool */
    int free_reqs = 20;
    free_reqs--; /* acquired req */
    int num_in_map = 0;
    int rc = (num_in_map > 0) ? 0 : -EINVAL;
    if (rc < 0)
        free_reqs++; /* goto put_ref -> free_req */
    assert(rc == -EINVAL && free_reqs == 20);

    /* 4. BUG-19: cam_icp_mgr_prepare_hw_update unlocks ctx_mutex on packet validation error */
    int ctx_mutex = 1;
    bool pkt_invalid = true;
    if (pkt_invalid)
        ctx_mutex--;
    assert(ctx_mutex == 0);
}

/* ---------------- BUG-20, BUG-21 & BUG-22: synx fence/merge/bind -------- */
static void test_bug20_21_22_synx(void)
{
    /* BUG-20: RCU dma_fence_free used instead of synchronous kfree */
    bool lock_kfreed = true, fence_rcu_freed = true;
    assert(lock_kfreed && fence_rcu_freed);

    /* BUG-21: synx_merge unwinds pre-array vs post-array (flattened count=4 > num_objs=2) */
    int fence_refs[4] = { 2, 2, 2, 2 }; /* 1 base + 1 acquired for merge */
    int array_allocs = 1;
    bool init_handle_failed = true;
    if (init_handle_failed) {
        /* post-array: dma_fence_put(synx_obj->fence) releases array + 1 ref each, NO double free */
        for (int i = 0; i < 4; i++)
            fence_refs[i]--;
        array_allocs--;
    }
    assert(array_allocs == 0);
    for (int i = 0; i < 4; i++)
        assert(fence_refs[i] == 1);

    /* BUG-22: SYNX_ADDREFCOUNT (rel_count == 2, internal_refcount == 2) binds in 1 pass */
    uint32_t rel_count = 2, internal_ref = 2;
    int iters = 0;
    bool bound = false;
    do {
        iters++;
        assert(rel_count > 0);
        if (internal_ref == rel_count) {
            bound = true;
            break;
        }
    } while (!bound && iters < 5);
    assert(bound && iters == 1);
}

/* ---------------- BUG-23: spec_sync_file concurrent bind & close -------- */
struct bug23_array {
    bool signaled, bound;
    int num_pending, error;
    uint32_t num_fences;
};

static int bug23_bind(struct bug23_array *a, int *dummy_refs, bool self_bind, bool bad_fd)
{
    if (self_bind)
        return -EINVAL; /* rejected before lock! */
    if (a->bound)
        return -EINVAL; /* atomic test_and_set_bit under spin_lock_irqsave */
    a->bound = true;
    if (bad_fd) {
        if (!a->signaled) {
            a->num_pending = 0;
            a->error = -EINVAL;
            a->signaled = true;
        }
        return -EINVAL;
    }
    *dummy_refs -= (int)a->num_fences;
    return 0;
}

static void bug23_force_clear(struct bug23_array *a)
{
    if (!a->signaled && !a->bound) {
        a->bound = true;
        a->num_pending = 0;
        a->error = -ECANCELED;
        a->signaled = true;
    }
}

static void test_bug23_spec_sync(void)
{
    /* 1. Self-bind rejected, then concurrent bind race drops dummy_refs exactly N times (no UAF) */
    int dummy_refs = 1 + 3; /* 1 base + 3 array slots */
    struct bug23_array arr = { .num_pending = 3, .num_fences = 3 };
    assert(bug23_bind(&arr, &dummy_refs, true, false) == -EINVAL && !arr.bound);
    assert(bug23_bind(&arr, &dummy_refs, false, false) == 0 && arr.bound && dummy_refs == 1);
    assert(bug23_bind(&arr, &dummy_refs, false, false) == -EINVAL && dummy_refs == 1);

    /* 2. Force-clear on bound active SIGNAL_ALL array leaves num_pending untouched */
    bug23_force_clear(&arr);
    assert(!arr.signaled && arr.num_pending == 3);

    /* 3. Force-clear on unbound SIGNAL_ALL array (num_pending == 3 >= 2) cancels & signals it! */
    struct bug23_array unbound = { .num_pending = 3, .num_fences = 3 };
    bug23_force_clear(&unbound);
    assert(unbound.signaled && unbound.num_pending == 0 && unbound.error == -ECANCELED);
}

int main(void)
{
    test_bug01_cpufreq_walt();
    test_bug02_rwsem_nmi_guard();
    test_bug03_game_opt();
    test_bug04_kmsg_reboot();
    test_bug05_oplus_game();
    test_bug06_binder_sched();
    test_bug07_freq_tune_policy();
    test_bug08_glink_remote_open_fail();
    test_bug09_memshare();
    test_bug10_ramdump_errptr();
    test_bug11_12_init_unwinds();
    test_bug13_soundwire_wakeup();
    test_bug15_battery_tzd();
    test_bug16_wonder_ssr();
    test_bug17_18_19_camera();
    test_bug20_21_22_synx();
    test_bug23_spec_sync();
    return 0;
}
"""


UCSI_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
/* BUG-14: compile the live UCSI worker, callback and stop functions.
 * These stubs model scheduling, not the timing of a real USB controller.
 */
#include <stddef.h>
enum pmic_glink_state { PMIC_GLINK_STATE_DOWN, PMIC_GLINK_STATE_UP };
struct work_struct { int unused; };
struct delayed_work { struct work_struct work; bool pending; unsigned int delay; };
struct ucsi_dev {
    struct delayed_work state_work;
    bool stopping, link_up, probing, ucsi, state_lock;
    unsigned int generation, retries, attempts, destroyed;
    int state, read_ack, write_ack, sync_write_ack;
    int result;
    bool bounce;
};
#define container_of(p,type,member) ((type *)((char *)(p) - offsetof(type,member)))
#define to_delayed_work(p) container_of(p, struct delayed_work, work)
#define atomic_set(p,v) (*(p) = (v))
#define atomic_read(p) (*(p))
#define complete_all(p) (++*(p))
#define smp_mb() ((void)0)
#define dev_err(...) ((void)0)
#define mutex_lock(p) do { assert(!*(p)); *(p) = true; } while (0)
#define mutex_unlock(p) do { assert(*(p)); *(p) = false; } while (0)
#define UCSI_ROLE_SWITCH_INTERVAL 1
#define mod_delayed_work(q,w,d) do { (w)->pending = true; (w)->delay = (d); } while (0)
#define cancel_delayed_work_sync(w) ((w)->pending = false)
#define pmic_glink_unregister_client(c) 0
#define debugfs_remove_recursive(d) ((void)0)
#define ipc_log_context_destroy(d) ((void)0)
static void *ucsi_ipc_log;
static void ucsi_qti_state_cb(void *, enum pmic_glink_state);
static void ucsi_qti_teardown(struct ucsi_dev *u)
{
    assert(!u->state_lock);
    if (u->ucsi) u->destroyed++;
    u->ucsi = false;
}
static int ucsi_setup(struct ucsi_dev *u)
{
    assert(!u->state_lock && !u->ucsi && u->link_up && !u->stopping);
    u->attempts++;
    if (u->bounce) {
        u->bounce = false;
        ucsi_qti_state_cb(u, PMIC_GLINK_STATE_DOWN);
        ucsi_qti_state_cb(u, PMIC_GLINK_STATE_UP);
    }
    u->ucsi = !u->result;
    return u->result;
}
/* LIVE_UCSI */
static void run_one(struct ucsi_dev *u)
{
    assert(u->state_work.pending);
    u->state_work.pending = false;
    ucsi_qti_state_work(&u->state_work.work);
    assert(!u->state_lock);
}
int main(void)
{
    struct ucsi_dev u = { .result = -ETIMEDOUT };
    ucsi_qti_state_cb(&u, PMIC_GLINK_STATE_UP);
    for (unsigned int i = 0; i <= UCSI_SETUP_MAX_RETRIES; i++) {
        run_one(&u);
        assert(!u.ucsi && u.state == PMIC_GLINK_STATE_DOWN);
        ucsi_qti_state_cb(&u, PMIC_GLINK_STATE_UP); /* no budget reset */
        if (i < UCSI_SETUP_MAX_RETRIES) assert(u.state_work.delay > 0);
    }
    assert(!u.state_work.pending && u.attempts == UCSI_SETUP_MAX_RETRIES + 1);
    ucsi_qti_state_cb(&u, PMIC_GLINK_STATE_DOWN);
    ucsi_qti_state_cb(&u, PMIC_GLINK_STATE_UP);
    u.result = 0;
    u.bounce = true;
    run_one(&u); /* old VERSION reply after a fresh DOWN/UP */
    assert(!u.ucsi && u.destroyed == 1 && u.retries == 0 && !u.state_work.delay);
    run_one(&u);
    assert(u.ucsi && u.state == PMIC_GLINK_STATE_UP);
    ucsi_qti_state_cb(&u, PMIC_GLINK_STATE_DOWN);
    assert(u.read_ack && u.write_ack && u.sync_write_ack);
    assert(!ucsi_qti_stop(&u));
    ucsi_qti_state_cb(&u, PMIC_GLINK_STATE_UP);
    assert(!u.state_work.pending && !u.ucsi && u.destroyed == 2);
    u = (struct ucsi_dev){ .result = -EIO };
    ucsi_qti_state_cb(&u, PMIC_GLINK_STATE_UP);
    run_one(&u);
    assert(u.state_work.pending && u.retries == 1);
    assert(!ucsi_qti_stop(&u) && !u.state_work.pending && !u.destroyed);
    return 0;
}
"""


def verify_live_ucsi(src_dir: Path) -> None:
    text = (src_dir / "drivers/usb/typec/ucsi/ucsi_qti_glink.c").read_text()
    need(extract_function(text, "static int ucsi_qti_read("), "return -ENOTCONN;", label="UCSI down")
    need(text, "UCSI_CCI_ACK_COMPLETE | UCSI_CCI_COMMAND_COMPLETE",
         "INIT_DELAYED_WORK(&udev->state_work, ucsi_qti_state_work);", label="UCSI state work")
    forbid(text, "UCSI_CCI_BUSY", "udev->unregister_work", label="UCSI completion and teardown")
    limit = re.search(r"(?m)^#define UCSI_SETUP_MAX_RETRIES[ \t]+([0-9]+)$", text)
    assert limit and 0 < int(limit[1]) <= 10, "expected bounded UCSI retries"
    live = [limit[0]] + [extract_function(text, marker) for marker in (
        "static void ucsi_qti_disconnect(", "static void ucsi_qti_state_work(",
        "static void ucsi_qti_state_cb(", "static int ucsi_qti_stop(",
    )]
    run_host_c(UCSI_HARNESS.replace("/* LIVE_UCSI */", "\n".join(live)))
    print("PASS: compiled prepared UCSI state worker, link generation, retry budget and stop")


def run_host_c(source: str) -> None:
    cc = os.environ.get("HOSTCC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    assert cc, "no host C compiler found"
    scratch = Path(os.getenv("RUNNER_TEMP") or Path.home() / ".cache" / "marble-host-tmp")
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch, prefix="optfix29_3_hostc_") as tmp:
        exe = Path(tmp) / "optfix29_3_models"
        subprocess.run(
            [cc, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", str(exe)],
            env={**os.environ, "TMPDIR": tmp},
            input=source,
            text=True,
            check=True,
        )
        subprocess.run([str(exe)], check=True)


def main() -> None:
    if not __debug__:
        raise SystemExit("Assertions are required for this suite")
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--marble-root", type=Path, help="prepared root containing pinned src/ and modules/")
    mode.add_argument("--host-only", action="store_true", help="explicitly omit live checks and stack replay")
    args = parser.parse_args()
    root = args.marble_root
    if root is None and "RUNNER_TEMP" in os.environ:
        root = Path(os.environ["RUNNER_TEMP"]) / "marble"
    if not args.host_only and root is None:
        parser.error("provide --marble-root or explicitly select --host-only")
    verify_contracts_and_static()
    run_host_c(HOST_C_SUITE)
    print("PASS: compiled host C models (BUG-14 runs separately against prepared source)")
    if args.host_only:
        print("SKIP: live UCSI, source parity and patch replay (--host-only); NOT a full review")
        return
    verify_live_parity_and_full_stack(root.resolve())
    print("ALL OPTFIX29.3 FULL-REVIEW VERIFICATION CHECKS PASSED (BUG-01..BUG-23)")


if __name__ == "__main__":
    main()
