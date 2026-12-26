#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, wiring, and host state-machine verification for
OptFix29 Marble m16t_36_0d_0b_dsc_vid ESD wake-loop fix + ci/marble-sources.sh
OptFix29 patch wiring.

Validates:
1. Patch contract:
   - patches/drivers/marble-optfix29-panel-0d0b-esd.patch touches ONLY the
     exact 6 display-drivers files (zero DTBO edits, zero DEFINE_PER_CPU,
     100% disjoint from voice-audio-bt + all 3 full-review driver slices).
   - `git apply --check --whitespace=error-all` passes standalone and stacked
     AFTER voice-audio-bt + fr-ipa-rmnet-dsp + fr-wlan-bt-nfc + fr-disp-gpu-cam.
2. ci/marble-sources.sh wiring contract:
   - `bash -n ci/marble-sources.sh` passes.
   - `marble-optfix29-fr-intree.patch` is wired immediately after
     `marble-sm8975-mm-swappiness.patch`.
   - All 4 remaining driver patches (`fr-ipa-rmnet-dsp`, `fr-wlan-bt-nfc`,
     `fr-disp-gpu-cam`, `panel-0d0b-esd`) are wired immediately after
     `marble-optfix29-voice-audio-bt.patch` inside `if (( ! offline_rootless ))`.
3. Static source & lock-order invariants across all 6 patched files.
4. Executable host state-machine models for:
   - 36_0d_0b vs 36_02_0a reset sequence expansion (`<0,t0>,<1,t1>` -> `<1,11>,<0,max(t0,2)>,<1,max(t1,20)>`)
   - Cold-wake 50 ms settle vs NOLP immediate arm + diagnostic low-GPIO warning
   - Cancel-before-fire, in-flight mutex race, stale-work rapid re-enable race,
     and strict `enable_irq`/`disable_irq` + `irq_wake` balance across all
     AOD/LP1/LP2/NOLP/pre_disable/deinit transitions
   - `sde_connector_esd_err_irq()` `esd_recovery_pending` deduplication and full
     ESD recovery cycle.
"""
from __future__ import annotations

import argparse
import random
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
PATCH_PATH = REPO / "patches/drivers/marble-optfix29-panel-0d0b-esd.patch"
SOURCES_SH = REPO / "ci/marble-sources.sh"
DEFAULT_OPTFIX28_ROOT = Path("/home/lazybones/work-tmp/marble-optfix28-rootless/marble")

OWNED_FILES = (
    "qcom/opensource/display-drivers/msm/dsi/dsi_display.c",
    "qcom/opensource/display-drivers/msm/dsi/dsi_drm.c",
    "qcom/opensource/display-drivers/msm/dsi/dsi_panel.c",
    "qcom/opensource/display-drivers/msm/dsi/dsi_panel_mi.c",
    "qcom/opensource/display-drivers/msm/dsi/dsi_panel_mi.h",
    "qcom/opensource/display-drivers/msm/sde/sde_connector.c",
)

PRIOR_DRIVER_PATCHES = (
    REPO / "patches/drivers/marble-optfix29-voice-audio-bt.patch",
    REPO / "patches/drivers/marble-optfix29-fr-ipa-rmnet-dsp.patch",
    REPO / "patches/drivers/marble-optfix29-fr-wlan-bt-nfc.patch",
    REPO / "patches/drivers/marble-optfix29-fr-disp-gpu-cam.patch",
)

KERNEL_PATCHES = (
    REPO / "patches/kernel/marble-sm8975-mm-swappiness.patch",
    REPO / "patches/kernel/marble-optfix29-fr-intree.patch",
)

PANEL_0D0B_NAME = "xiaomi 36 0d 0b video mode dsc dsi panel"
PANEL_020A_NAME = "xiaomi 36 02 0a video mode dsc dsi panel"

IRQF_TRIGGER_RISING = 0x00000001
IRQF_TRIGGER_FALLING = 0x00000002
IRQF_TRIGGER_HIGH = 0x00000004
IRQF_TRIGGER_LOW = 0x00000008
IRQF_TRIGGER_MASK = 0x0000000F
IRQF_ONESHOT = 0x00002000

DPMS_ON = 0
DPMS_LP1 = 1
DPMS_LP2 = 2
DPMS_OFF = 3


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


def patch_files(path: Path) -> set[str]:
    text = path.read_text()
    pairs = re.findall(r"^diff --git a/(\S+) b/(\S+)$", text, re.MULTILINE)
    for a, b in pairs:
        assert a == b, f"{path.name}: unexpected rename {a} -> {b}"
    return {a for a, _ in pairs}


def verify_patch_contract() -> None:
    assert PATCH_PATH.is_file(), f"missing {PATCH_PATH}"
    text = PATCH_PATH.read_text()
    files = patch_files(PATCH_PATH)
    assert files == set(OWNED_FILES), (
        f"patch file set mismatch:\n  got:      {sorted(files)}\n  expected: {sorted(OWNED_FILES)}"
    )
    assert "DEFINE_PER_CPU" not in text, "forbidden DEFINE_PER_CPU in driver patch"
    assert ".dts" not in text and "dtbo" not in text.lower(), "zero DTBO edits allowed"

    for prior in PRIOR_DRIVER_PATCHES:
        assert prior.is_file(), f"missing prior patch {prior}"
        overlap = files & patch_files(prior)
        assert not overlap, f"overlap with {prior.name}: {sorted(overlap)}"
    print("PASS: patch contract & 100% disjointness across all OptFix29 driver patches")


def verify_sources_sh() -> None:
    res = subprocess.run(["bash", "-n", str(SOURCES_SH)], capture_output=True, text=True)
    assert res.returncode == 0, f"bash -n failed:\n{res.stderr}"

    lines = [line.strip() for line in SOURCES_SH.read_text().splitlines()]

    # Verify kernel wiring immediately after marble-sm8975-mm-swappiness.patch
    swappiness_line = 'git -C src apply "$repo/patches/kernel/marble-sm8975-mm-swappiness.patch"'
    intree_line = 'git -C src apply "$repo/patches/kernel/marble-optfix29-fr-intree.patch"'
    idx_swap = lines.index(swappiness_line)
    assert lines[idx_swap + 1] == intree_line, (
        f"expected {intree_line!r} immediately after swappiness patch, got {lines[idx_swap + 1]!r}"
    )

    # Verify driver wiring immediately after marble-optfix29-voice-audio-bt.patch inside offline_rootless guard
    raw_lines = SOURCES_SH.read_text().splitlines()
    guard_start = next(i for i, l in enumerate(raw_lines) if l.strip() == "if (( ! offline_rootless )); then")
    guard_end = next(i for i in range(guard_start + 1, len(raw_lines)) if raw_lines[i].strip() == "fi")
    guard_block = [l.strip() for l in raw_lines[guard_start + 1 : guard_end]]

    voice_line = 'git -C modules apply "$repo/patches/drivers/marble-optfix29-voice-audio-bt.patch"'
    expected_tail = [
        'git -C modules apply "$repo/patches/drivers/marble-optfix29-fr-ipa-rmnet-dsp.patch"',
        'git -C modules apply "$repo/patches/drivers/marble-optfix29-fr-wlan-bt-nfc.patch"',
        'git -C modules apply "$repo/patches/drivers/marble-optfix29-fr-disp-gpu-cam.patch"',
        'git -C modules apply "$repo/patches/drivers/marble-optfix29-panel-0d0b-esd.patch"',
    ]
    idx_voice = guard_block.index(voice_line)
    assert guard_block[idx_voice + 1 : idx_voice + 1 + len(expected_tail)] == expected_tail, (
        f"driver patch order mismatch:\n  got:      {guard_block[idx_voice + 1 : idx_voice + 5]}\n"
        f"  expected: {expected_tail}"
    )
    print("PASS: ci/marble-sources.sh syntax (`bash -n`) and exact 5-patch wiring")


def verify_apply_and_static_invariants(optfix28_root: Path) -> None:
    modules_dir = optfix28_root / "modules"
    src_dir = optfix28_root / "src"
    assert modules_dir.is_dir(), f"missing OptFix28 modules dir: {modules_dir}"
    assert src_dir.is_dir(), f"missing OptFix28 src dir: {src_dir}"

    # Standalone apply check (read-only)
    subprocess.run(
        ["git", "-C", str(modules_dir), "apply", "--check", "--whitespace=error-all", str(PATCH_PATH)],
        check=True,
    )
    # Stacked driver apply check (read-only)
    subprocess.run(
        [
            "git",
            "-C",
            str(modules_dir),
            "apply",
            "--check",
            "--whitespace=error-all",
            *[str(p) for p in PRIOR_DRIVER_PATCHES],
            str(PATCH_PATH),
        ],
        check=True,
    )
    # Stacked kernel apply check (read-only)
    subprocess.run(
        [
            "git",
            "-C",
            str(src_dir),
            "apply",
            "--check",
            "--whitespace=error-all",
            *[str(p) for p in KERNEL_PATCHES],
        ],
        check=True,
    )
    print("PASS: git apply --check --whitespace=error-all (standalone + stacked drivers + stacked kernel)")

    # Apply to a clean temp copy of the 6 files and inspect patched code statically
    with tempfile.TemporaryDirectory(prefix="panel_esd_verify_") as td:
        tmp = Path(td)
        for rel in OWNED_FILES:
            dst = tmp / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(modules_dir / rel, dst)
        subprocess.run(["git", "apply", "--whitespace=error-all", str(PATCH_PATH)], cwd=tmp, check=True)

        dsi_panel_c = (tmp / OWNED_FILES[2]).read_text()
        dsi_display_c = (tmp / OWNED_FILES[0]).read_text()
        dsi_drm_c = (tmp / OWNED_FILES[1]).read_text()
        dsi_panel_mi_c = (tmp / OWNED_FILES[3]).read_text()
        dsi_panel_mi_h = (tmp / OWNED_FILES[4]).read_text()
        sde_conn_c = (tmp / OWNED_FILES[5]).read_text()

        # 1. dsi_panel.c reset sequence expansion + NOLP preserved
        fn_reset = extract_function(dsi_panel_c, "static int dsi_panel_parse_reset_sequence(struct dsi_panel *panel)")
        need(
            fn_reset,
            f'!strcmp(panel->name, "{PANEL_0D0B_NAME}")',
            "count == 2 && length == 4 && arr_32[0] == 0 && arr_32[2] == 1",
            "max_t(u32, arr_32[1], 2)",
            "max_t(u32, arr_32[3], 20)",
            "seq[0].level = 1;",
            "seq[0].sleep_ms = 11;",
            "seq[1].level = 0;",
            "seq[1].sleep_ms = low_ms;",
            "seq[2].level = 1;",
            "seq[2].sleep_ms = high_ms;",
            "DSI_INFO(",
            label="dsi_panel_parse_reset_sequence",
        )
        fn_nolp = extract_function(dsi_panel_c, "int dsi_panel_set_nolp(struct dsi_panel *panel)")
        need(fn_nolp, "mutex_lock(&panel->panel_lock);", "dsi_panel_mi_esd_irq_ctrl(panel, true);", label="dsi_panel_set_nolp")

        # 2. dsi_display.c: removed from post_enable, retained in pre_disable
        fn_post_en = extract_function(dsi_display_c, "int dsi_display_post_enable(struct dsi_display *display)")
        forbid(fn_post_en, "dsi_panel_mi_esd_irq_ctrl", label="dsi_display_post_enable")
        need(fn_post_en, "dsi_display_mi_set_allowed(display, true);", label="dsi_display_post_enable")

        fn_pre_dis = extract_function(dsi_display_c, "int dsi_display_pre_disable(struct dsi_display *display)")
        need(
            fn_pre_dis,
            "dsi_panel_acquire_panel_lock(display->panel);",
            "dsi_panel_mi_esd_irq_ctrl(display->panel, false);",
            "dsi_panel_release_panel_lock(display->panel);",
            label="dsi_display_pre_disable",
        )

        # 3. dsi_drm.c: armed at end of dsi_bridge_enable after sde_connector_helper_bridge_enable
        fn_br_en = extract_function(dsi_drm_c, "static void dsi_bridge_enable(struct drm_bridge *bridge)")
        idx_helper = fn_br_en.index("sde_connector_helper_bridge_enable(display->drm_conn);")
        idx_arm = fn_br_en.index("dsi_panel_mi_esd_irq_ctrl_delay(display->panel, true,")
        assert idx_arm > idx_helper, "ESD IRQ arm must run AFTER sde_connector_helper_bridge_enable()"
        need(
            fn_br_en[idx_helper:],
            "dsi_panel_acquire_panel_lock(display->panel);",
            "DSI_PANEL_MI_ESD_IRQ_SETTLE_MS",
            "dsi_panel_release_panel_lock(display->panel);",
            label="dsi_bridge_enable",
        )
        fn_br_pre = extract_function(dsi_drm_c, "static void dsi_bridge_pre_enable(struct drm_bridge *bridge)")
        need(
            fn_br_pre,
            "atomic_set(&c_bridge->display->panel->esd_recovery_pending, 0);",
            label="dsi_bridge_pre_enable",
        )

        # 4. dsi_panel_mi.h & dsi_panel_mi.c
        need(
            dsi_panel_mi_h,
            "int esd_gpio;",
            "bool esd_irq_want_enabled;",
            "unsigned long esd_irq_arm_jiffies;",
            "struct delayed_work esd_irq_work;",
            "#define DSI_PANEL_MI_ESD_IRQ_SETTLE_MS 50",
            "void dsi_panel_mi_esd_irq_ctrl_delay(struct dsi_panel *panel, bool enable,",
            label="dsi_panel_mi.h",
        )
        fn_parse_esd = extract_function(dsi_panel_mi_c, "static void dsi_panel_mi_parse_esd(struct dsi_panel *panel)")
        need(fn_parse_esd, "mi->esd_gpio = -EINVAL;", "mi->esd_gpio = gpio;", label="dsi_panel_mi_parse_esd")

        fn_parse = extract_function(dsi_panel_mi_c, "void dsi_panel_mi_parse(struct dsi_panel *panel)")
        need(
            fn_parse,
            "INIT_DELAYED_WORK(&mi->esd_irq_work, dsi_panel_mi_esd_irq_work);",
            label="dsi_panel_mi_parse",
        )

        fn_work = extract_function(dsi_panel_mi_c, "static void dsi_panel_mi_esd_irq_work(struct work_struct *work)")
        need(
            fn_work,
            "mutex_lock(&panel->panel_lock);",
            "!mi->esd_irq || !mi->esd_irq_want_enabled || mi->esd_irq_enabled ||",
            "!panel->panel_initialized ||",
            "atomic_read(&panel->esd_recovery_pending) ||",
            "time_before(jiffies, mi->esd_irq_arm_jiffies)",
            "gpio_is_valid(mi->esd_gpio)",
            "gpio_get_value(mi->esd_gpio)",
            "DSI_WARN(",
            "enable_irq_wake(mi->esd_irq);",
            "enable_irq(mi->esd_irq);",
            "mi->esd_irq_enabled = true;",
            label="dsi_panel_mi_esd_irq_work",
        )

        fn_ctrl = extract_function(dsi_panel_mi_c, "void dsi_panel_mi_esd_irq_ctrl_delay(struct dsi_panel *panel, bool enable,")
        need(
            fn_ctrl,
            "lockdep_assert_held(&panel->panel_lock);",
            "!panel->panel_initialized ||",
            "atomic_read(&panel->esd_recovery_pending)",
            "mi->esd_irq_want_enabled = true;",
            "mi->esd_irq_arm_jiffies = jiffies + delay;",
            "mod_delayed_work(system_wq, &mi->esd_irq_work, delay);",
            "mi->esd_irq_want_enabled = false;",
            "cancel_delayed_work(&mi->esd_irq_work);",
            "disable_irq_wake(mi->esd_irq);",
            "disable_irq_nosync(mi->esd_irq);",
            "mi->esd_irq_enabled = false;",
            label="dsi_panel_mi_esd_irq_ctrl_delay",
        )
        forbid(fn_ctrl, "cancel_delayed_work_sync", label="dsi_panel_mi_esd_irq_ctrl_delay lock-order")
        assert fn_ctrl.index("mi->esd_irq_arm_jiffies = jiffies + delay;") < fn_ctrl.index("mod_delayed_work("), (
            "esd_irq_arm_jiffies must be set BEFORE mod_delayed_work()"
        )

        fn_deinit = extract_function(dsi_panel_mi_c, "void dsi_panel_mi_deinit(struct dsi_panel *panel)")
        idx_unlock = fn_deinit.index("mutex_unlock(&panel->panel_lock);")
        idx_sync = fn_deinit.index("cancel_delayed_work_sync(&panel->mi.esd_irq_work);")
        assert idx_sync > idx_unlock, "cancel_delayed_work_sync() must run OUTSIDE panel_lock"

        # 5. sde_connector.c
        fn_irq = extract_function(sde_conn_c, "static irqreturn_t sde_connector_esd_err_irq(int irq, void *data)")
        idx_guard = fn_irq.index("atomic_read(&panel->esd_recovery_pending) ||")
        idx_doze = fn_irq.index("panel->mi.esd_ignore_in_doze &&")
        idx_set = fn_irq.index("atomic_set(&panel->esd_recovery_pending, 1);")
        idx_irq_unlock = fn_irq.index("mutex_unlock(&panel->panel_lock);", idx_set)
        assert idx_guard < idx_doze < idx_set < idx_irq_unlock, (
            "esd_recovery_pending check/set ordering invalid in sde_connector_esd_err_irq()"
        )

    print("PASS: all static source & lock-order invariants across 6 patched display files")


# ---------------------------------------------------------------------------
# Host executable state-machine models
# ---------------------------------------------------------------------------

def model_parse_reset_sequence(panel_name: str | None, arr_32: list[int]) -> tuple[list[tuple[int, int]], bool]:
    """Exact model of dsi_panel_parse_reset_sequence()."""
    length = len(arr_32)
    count = length // 2
    if (
        panel_name is not None
        and panel_name == PANEL_0D0B_NAME
        and count == 2
        and length == 4
        and arr_32[0] == 0
        and arr_32[2] == 1
    ):
        low_ms = max(arr_32[1], 2)
        high_ms = max(arr_32[3], 20)
        return [(1, 11), (0, low_ms), (1, high_ms)], True
    return [(arr_32[i], arr_32[i + 1]) for i in range(0, length, 2)], False


def test_reset_sequence_model() -> None:
    # 36_0d_0b DTBO <0 1>, <1 20> -> expanded to <1 11>, <0 2>, <1 20>
    seq, expanded = model_parse_reset_sequence(PANEL_0D0B_NAME, [0, 1, 1, 20])
    assert expanded is True
    assert seq == [(1, 11), (0, 2), (1, 20)], seq

    # 36_0d_0b larger DTBO durations preserved via max_t
    seq, expanded = model_parse_reset_sequence(PANEL_0D0B_NAME, [0, 5, 1, 35])
    assert expanded is True
    assert seq == [(1, 11), (0, 5), (1, 35)], seq

    # 36_0d_0b with already 3-step sequence untouched
    seq, expanded = model_parse_reset_sequence(PANEL_0D0B_NAME, [1, 11, 0, 2, 1, 20])
    assert expanded is False
    assert seq == [(1, 11), (0, 2), (1, 20)], seq

    # 36_02_0a untouched (both real 3-step DTBO and hypothetical 2-step)
    seq, expanded = model_parse_reset_sequence(PANEL_020A_NAME, [1, 11, 0, 1, 1, 11])
    assert expanded is False
    assert seq == [(1, 11), (0, 1), (1, 11)], seq

    seq, expanded = model_parse_reset_sequence(PANEL_020A_NAME, [0, 1, 1, 20])
    assert expanded is False
    assert seq == [(0, 1), (1, 20)], seq

    # NULL panel name safe
    seq, expanded = model_parse_reset_sequence(None, [0, 1, 1, 20])
    assert expanded is False
    assert seq == [(0, 1), (1, 20)], seq
    print("PASS: host model for 36_0d_0b vs 36_02_0a reset sequence expansion")


@dataclass
class PanelEsdModel:
    esd_irq: int = 247
    esd_gpio: int = 116
    esd_irq_flags: int = IRQF_ONESHOT | IRQF_TRIGGER_LOW
    esd_ignore_in_doze: bool = True

    panel_initialized: bool = False
    power_mode: int = DPMS_OFF
    esd_recovery_pending: int = 0
    panel_dead: bool = False

    esd_irq_enabled: bool = False
    esd_irq_want_enabled: bool = False
    esd_irq_arm_jiffies: int = 0

    # Simulated clock (1 jiffy = 1 ms for simple deterministic ticks)
    now_ms: int = 1000
    work_pending: bool = False
    work_due_ms: int = 0

    # Hardware/kernel audit counters
    gpio_level: int = 1
    irq_depth: int = 0
    wake_depth: int = 0
    warn_count: int = 0
    panel_dead_reports: int = 0
    off_cmds_sent: int = 0

    def check_invariants(self) -> None:
        assert self.irq_depth in (0, 1), f"unbalanced enable_irq/disable_irq: {self.irq_depth}"
        assert self.wake_depth in (0, 1), f"unbalanced irq_wake: {self.wake_depth}"
        assert self.irq_depth == self.wake_depth == int(self.esd_irq_enabled), (
            f"state desync: irq={self.irq_depth} wake={self.wake_depth} enabled={self.esd_irq_enabled}"
        )

    def ctrl_delay(self, enable: bool, delay_ms: int) -> None:
        if not self.esd_irq:
            return
        if enable:
            if not self.panel_initialized or self.esd_recovery_pending:
                self.check_invariants()
                return
            self.esd_irq_want_enabled = True
            if self.esd_irq_enabled:
                self.check_invariants()
                return
            self.esd_irq_arm_jiffies = self.now_ms + delay_ms
            self.work_pending = True
            self.work_due_ms = self.now_ms + delay_ms
            self.check_invariants()
            return

        self.esd_irq_want_enabled = False
        self.work_pending = False
        if not self.esd_irq_enabled:
            self.check_invariants()
            return
        self.wake_depth -= 1
        self.irq_depth -= 1
        self.esd_irq_enabled = False
        self.check_invariants()

    def ctrl(self, enable: bool) -> None:
        self.ctrl_delay(enable, 0)

    def run_work_callback(self) -> bool:
        """Executes dsi_panel_mi_esd_irq_work() body (may be called for a stale dequeued item)."""
        if (
            not self.esd_irq
            or not self.esd_irq_want_enabled
            or self.esd_irq_enabled
            or not self.panel_initialized
            or self.esd_recovery_pending
            or self.now_ms < self.esd_irq_arm_jiffies
        ):
            self.check_invariants()
            return False

        if self.esd_gpio >= 0:
            val = self.gpio_level
            active_low = bool(self.esd_irq_flags & (IRQF_TRIGGER_LOW | IRQF_TRIGGER_FALLING)) or not (
                self.esd_irq_flags & IRQF_TRIGGER_MASK
            )
            if active_low and val == 0:
                self.warn_count += 1

        self.wake_depth += 1
        self.irq_depth += 1
        self.esd_irq_enabled = True
        self.check_invariants()
        return True

    def advance_ms(self, dt: int) -> bool:
        self.now_ms += dt
        if self.work_pending and self.now_ms >= self.work_due_ms:
            self.work_pending = False
            return self.run_work_callback()
        return False

    def bridge_pre_enable(self, active_changed: bool = True) -> None:
        if active_changed:
            self.esd_recovery_pending = 0
        self.panel_initialized = True
        self.power_mode = DPMS_ON

    def bridge_enable(self) -> None:
        self.ctrl_delay(True, 50)

    def bridge_disable_and_post_disable(self) -> None:
        self.ctrl(False)
        if not self.esd_recovery_pending:
            self.off_cmds_sent += 1
        self.panel_initialized = False
        self.power_mode = DPMS_OFF
        self.panel_dead = False

    def enter_lp(self, lp_mode: int) -> None:
        assert lp_mode in (DPMS_LP1, DPMS_LP2)
        if self.panel_initialized:
            self.power_mode = lp_mode

    def set_nolp(self) -> None:
        if not self.panel_initialized:
            return
        self.power_mode = DPMS_ON
        self.ctrl(True)

    def esd_err_irq(self) -> bool:
        """Models sde_connector_esd_err_irq(). Returns True iff PANEL_DEAD reported."""
        self.ctrl(False)
        pm = self.power_mode
        if (
            not self.panel_initialized
            or self.panel_dead
            or self.esd_recovery_pending
            or (self.esd_ignore_in_doze and pm in (DPMS_LP1, DPMS_LP2))
        ):
            self.check_invariants()
            return False
        self.esd_recovery_pending = 1
        self.panel_dead = True
        self.panel_dead_reports += 1
        self.check_invariants()
        return True

    def deinit(self) -> None:
        self.ctrl(False)
        self.work_pending = False
        self.check_invariants()


def test_esd_state_machine_models() -> None:
    # 1. Cold wake 50ms settle with healthy gpio116 == 1
    m = PanelEsdModel(gpio_level=1)
    m.bridge_pre_enable()
    m.bridge_enable()
    assert m.work_pending and not m.esd_irq_enabled and m.irq_depth == 0
    assert m.advance_ms(49) is False
    assert not m.esd_irq_enabled and m.irq_depth == 0
    assert m.advance_ms(1) is True
    assert m.esd_irq_enabled and m.irq_depth == 1 and m.wake_depth == 1 and m.warn_count == 0

    # 2. Cold wake with stuck-low gpio116 == 0 logs exactly 1 diagnostic DSI_WARN
    m2 = PanelEsdModel(gpio_level=0)
    m2.bridge_pre_enable()
    m2.bridge_enable()
    assert m2.advance_ms(50) is True
    assert m2.warn_count == 1 and m2.esd_irq_enabled and m2.irq_depth == 1

    # Active-high panel with gpio == 0 must NOT spam DSI_WARN
    m_hi = PanelEsdModel(gpio_level=0, esd_irq_flags=IRQF_ONESHOT | IRQF_TRIGGER_HIGH)
    m_hi.bridge_pre_enable()
    m_hi.bridge_enable()
    assert m_hi.advance_ms(50) is True
    assert m_hi.warn_count == 0 and m_hi.esd_irq_enabled

    # 3. AOD/LP2 ignored ESD IRQ -> NOLP immediate (0ms) re-arm
    m.enter_lp(DPMS_LP2)
    assert m.esd_err_irq() is False  # ignored in doze, must NOT set esd_recovery_pending
    assert m.esd_recovery_pending == 0 and not m.esd_irq_enabled and m.irq_depth == 0
    m.set_nolp()
    assert m.work_pending and m.work_due_ms == m.now_ms
    assert m.advance_ms(0) is True  # immediate arm!
    assert m.esd_irq_enabled and m.irq_depth == 1 and m.wake_depth == 1

    # NOLP when already armed is a no-op (no duplicate enable_irq)
    m.enter_lp(DPMS_LP1)
    m.set_nolp()
    assert not m.work_pending and m.esd_irq_enabled and m.irq_depth == 1

    # 4. Cancel-before-fire keeps irq_depth/wake_depth strictly balanced at 0
    m3 = PanelEsdModel()
    m3.bridge_pre_enable()
    m3.bridge_enable()
    m3.advance_ms(20)
    m3.bridge_disable_and_post_disable()
    assert not m3.work_pending and not m3.esd_irq_enabled and m3.irq_depth == 0 and m3.wake_depth == 0
    assert m3.advance_ms(100) is False
    assert m3.irq_depth == 0 and m3.wake_depth == 0

    # 5. In-flight race: work already dequeued waiting for panel_lock when disable runs
    m4 = PanelEsdModel()
    m4.bridge_pre_enable()
    m4.bridge_enable()
    m4.now_ms += 50
    m4.work_pending = False  # dequeued, blocked on panel_lock
    m4.ctrl(False)  # pre_disable wins panel_lock first
    assert m4.run_work_callback() is False  # work wakes up, sees !want, bails
    assert not m4.esd_irq_enabled and m4.irq_depth == 0 and m4.wake_depth == 0

    # 6. Stale-work rapid disable -> re-enable race prevented by esd_irq_arm_jiffies
    m5 = PanelEsdModel()
    m5.bridge_pre_enable()
    m5.bridge_enable()  # Enable #1 due at 1050
    m5.now_ms = 1050
    m5.work_pending = False  # Enable #1 work dequeued & stalled before panel_lock
    m5.bridge_disable_and_post_disable()  # Disable #1
    m5.now_ms = 1060
    m5.bridge_pre_enable()
    m5.bridge_enable()  # Enable #2 due at 1110, arm_jiffies = 1110
    m5.now_ms = 1065
    # Stale Enable #1 callback finally gets panel_lock at t=1065 < 1110: MUST bail!
    assert m5.run_work_callback() is False
    assert not m5.esd_irq_enabled and m5.irq_depth == 0
    # Enable #2 fires at t=1110: arms cleanly!
    assert m5.advance_ms(45) is True
    assert m5.esd_irq_enabled and m5.irq_depth == 1

    # 7. sde_connector_esd_err_irq() esd_recovery_pending dedupe + recovery cycle
    m6 = PanelEsdModel()
    m6.bridge_pre_enable()
    m6.bridge_enable()
    assert m6.advance_ms(50) is True
    assert m6.esd_err_irq() is True
    assert m6.esd_recovery_pending == 1 and m6.panel_dead_reports == 1
    assert not m6.esd_irq_enabled and m6.irq_depth == 0

    # Simulate duplicate IRQ racing before panel_dead is visible -> blocked by esd_recovery_pending!
    m6.panel_dead = False
    assert m6.esd_err_irq() is False
    assert m6.panel_dead_reports == 1 and m6.irq_depth == 0

    # Racing NOLP while esd_recovery_pending == 1 must NOT re-arm ESD IRQ
    m6.set_nolp()
    assert not m6.work_pending and not m6.esd_irq_enabled and m6.irq_depth == 0

    # Recovery disable skips DSI_CMD_SET_OFF when esd_recovery_pending == 1
    off_before = m6.off_cmds_sent
    m6.bridge_disable_and_post_disable()
    assert m6.off_cmds_sent == off_before

    # Recovery wake clears esd_recovery_pending and re-arms after 50ms settle
    m6.bridge_pre_enable(active_changed=True)
    assert m6.esd_recovery_pending == 0
    m6.bridge_enable()
    assert m6.advance_ms(50) is True
    assert m6.esd_irq_enabled and m6.irq_depth == 1

    # 8. Deterministic fuzz stress over 2,000 random lifecycle transitions
    rng = random.Random(0x360D0B)
    mf = PanelEsdModel()
    for _ in range(2000):
        op = rng.choice([
            "pre_enable",
            "enable",
            "disable",
            "lp1",
            "lp2",
            "nolp",
            "irq",
            "tick_10",
            "tick_50",
            "stale_work",
            "deinit",
        ])
        if op == "pre_enable":
            mf.bridge_pre_enable(active_changed=True)
        elif op == "enable":
            mf.bridge_enable()
        elif op == "disable":
            mf.bridge_disable_and_post_disable()
        elif op == "lp1":
            mf.enter_lp(DPMS_LP1)
        elif op == "lp2":
            mf.enter_lp(DPMS_LP2)
        elif op == "nolp":
            mf.set_nolp()
        elif op == "irq":
            mf.esd_err_irq()
        elif op == "tick_10":
            mf.advance_ms(10)
        elif op == "tick_50":
            mf.advance_ms(50)
        elif op == "stale_work":
            mf.run_work_callback()
        elif op == "deinit":
            mf.deinit()
        mf.check_invariants()

    print("PASS: host state-machine models (settle/NOLP/cancel/races/dedupe + 2000-op stress)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--optfix28-root",
        type=Path,
        default=DEFAULT_OPTFIX28_ROOT,
        help="Read-only OptFix28 marble root containing src/ and modules/",
    )
    args = parser.parse_args()

    verify_patch_contract()
    verify_sources_sh()
    if (args.optfix28_root / "modules").is_dir():
        verify_apply_and_static_invariants(args.optfix28_root)
    else:
        print(f"SKIP: OptFix28 root not present at {args.optfix28_root}")
    test_reset_sequence_model()
    test_esd_state_machine_models()
    print("ALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
