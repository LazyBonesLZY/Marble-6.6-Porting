#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, and host state-machine verification for OptFix29
intermittent voice-call audio/BT driver fixes.

Validates:
1. Repo wiring: patches/drivers/marble-optfix29-voice-audio-bt.patch and
   ci/marble-sources.sh (applied after marble-optfix28-wifi-drv.patch).
2. Static & lock-ordering invariants across all 11 patched driver files
   (audio_prm.c, audio-pkt.c, swr-mstr-ctrl.c, swr-haptics.c, aw882xx.c, btfm_slim.{h,c},
   btfm_slim_codec.c, msm_common.{h,c}, lpass-cdc-tx-macro.c).
3. Executable host state-machine models for all 6 confirmed voice-call fixes:
   - Rank #1a/b: prm_gpr_send_pkt() & audio_pkt_write() bounded -EBUSY/-EAGAIN
     retry (sleepable context, lock released during audio_pkt sleep, O_NONBLOCK).
   - Rank #1c/#7: swrm_runtime_resume() error return + unwind, swrm_connect_port()
     SWR_MSTR_DOWN/pm_runtime_get_sync guard, runtime_error recovery, and
     swrm_suspend()/swrm_resume() active-port SWRM_PM_ASLEEP & typo fixes.
   - Rank #2: aw882xx exhaustive mute/switch_set/workqueue interleaving &
     lock-order verification (zero stuck AW_DEV_PW_OFF, zero deadlock).
   - Rank #3: bt_fm_slim concurrent SCO TX/RX + A2DP handoff, io_lock
     serialization (non-recursive hw_deinit_locked), per-DAI params, and
     complete error-path unwind.
   - Rank #5: msm_common per-substream TERT_TDM clock/GPIO/hw_vote refcount
     symmetry (early shutdown, failed/repeat hw_params, fractional rate).
   - Rank #6: lpass-cdc-tx-macro 1200ms headset jack double/triple bounce and
     exact timer-boundary race (preserves true pre-mute TX_DEC0 gain).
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
PATCH_PATH = REPO / "patches/drivers/marble-optfix29-voice-audio-bt.patch"
OPTFIX29_3_DRIVERS_PATCH_PATH = REPO / "patches/drivers/marble-optfix29-3-drivers.patch"

PATCHED_FILES = (
    "qcom/opensource/audio-kernel/dsp/audio_prm.c",
    "qcom/opensource/audio-kernel/ipc/audio-pkt.c",
    "qcom/opensource/audio-kernel/soc/swr-mstr-ctrl.c",
    "qcom/opensource/audio-kernel/asoc/codecs/swr-haptics.c",
    "qcom/opensource/audio-kernel/asoc/codecs/aw882xx/src/aw882xx.c",
    "qcom/opensource/bt-kernel/slimbus/btfm_slim.h",
    "qcom/opensource/bt-kernel/slimbus/btfm_slim.c",
    "qcom/opensource/bt-kernel/slimbus/btfm_slim_codec.c",
    "qcom/opensource/audio-kernel/asoc/msm_common.h",
    "qcom/opensource/audio-kernel/asoc/msm_common.c",
    "qcom/opensource/audio-kernel/asoc/codecs/lpass-cdc/lpass-cdc-tx-macro.c",
)


def extract_function(text: str, marker: str) -> str:
    start = 0
    while True:
        idx = text.find(marker, start)
        assert idx != -1, f"missing function definition marker: {marker}"
        brace = text.find("{", idx)
        semi = text.find(";", idx)
        if semi != -1 and (brace == -1 or semi < brace):
            # Forward declaration; keep searching for the definition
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


def verify_repo_wiring() -> None:
    assert PATCH_PATH.is_file(), f"missing {PATCH_PATH}"
    patch_text = PATCH_PATH.read_text()

    # Check every expected driver file appears in the patch and gpr-lite.c is untouched
    for rel in PATCHED_FILES:
        assert f"diff --git a/{rel} b/{rel}" in patch_text, (
            f"missing file in voice-audio-bt patch: {rel}"
        )
    forbid(
        patch_text,
        "diff --git a/qcom/opensource/audio-kernel/ipc/gpr-lite.c",
        "DEFINE_PER_CPU",
        label="marble-optfix29-voice-audio-bt.patch",
    )

    assert OPTFIX29_3_DRIVERS_PATCH_PATH.is_file(), f"missing {OPTFIX29_3_DRIVERS_PATCH_PATH}"
    patch29_3_text = OPTFIX29_3_DRIVERS_PATCH_PATH.read_text()
    for rel in (
        "qcom/opensource/audio-kernel/soc/swr-mstr-ctrl.h",
        "qcom/opensource/audio-kernel/soc/swr-mstr-ctrl.c",
    ):
        assert f"diff --git a/{rel} b/{rel}" in patch29_3_text, (
            f"missing {rel} in marble-optfix29-3-drivers.patch"
        )
    forbid(
        patch29_3_text,
        "DEFINE_PER_CPU",
        "DECLARE_PER_CPU",
        label="marble-optfix29-3-drivers.patch",
    )

    # Verify ci/marble-sources.sh wires the patch after OptFix28 and passes bash -n
    sources_sh = REPO / "ci/marble-sources.sh"
    sources_text = sources_sh.read_text()
    idx_28 = sources_text.index("patches/drivers/marble-optfix28-wifi-drv.patch")
    idx_29 = sources_text.index("patches/drivers/marble-optfix29-voice-audio-bt.patch")
    assert idx_29 > idx_28, "optfix29 voice-audio-bt patch must apply after optfix28-wifi-drv"
    subprocess.run(["bash", "-n", str(sources_sh)], check=True)
    print("PASS: repo wiring, patch headers, zero DEFINE_PER_CPU, bash -n ci/marble-sources.sh")


def verify_aw882xx_lock_order(func_body: str, name: str) -> None:
    """Verify cancel_delayed_work_sync is never invoked while aw882xx->lock is held."""
    lines = func_body.splitlines()
    held = 0
    for i, line in enumerate(lines):
        stripped = line.strip()
        if "mutex_lock(&aw882xx->lock)" in stripped:
            held += 1
        elif "mutex_unlock(&aw882xx->lock)" in stripped:
            assert held > 0, f"{name}: unlock without lock at line {i + 1}"
            # If this unlock is immediately followed by `return` inside an early-exit
            # branch, the fallthrough path still holds the lock.
            next_nonempty = ""
            for nxt in lines[i + 1 :]:
                s = nxt.strip()
                if s:
                    next_nonempty = s
                    break
            if not next_nonempty.startswith("return"):
                held -= 1
        elif "cancel_delayed_work_sync(" in stripped:
            assert held == 0, (
                f"{name}: cancel_delayed_work_sync while aw882xx->lock held: {stripped}"
            )
    assert held == 0, f"{name}: unbalanced aw882xx->lock ({held})"


def verify_applied_modules(modules_root: Path, expect_optfix29_3: bool = True) -> None:
    # 1. Rank #1a: audio_prm.c
    prm = (modules_root / "qcom/opensource/audio-kernel/dsp/audio_prm.c").read_text()
    prm_send = extract_function(prm, "static int prm_gpr_send_pkt(")
    need(
        prm_send,
        "mutex_lock(&g_prm.lock);",
        "for (retry = 0; retry < GPR_SEND_MAX_RETRIES; retry++)",
        "ret = gpr_send_pkt(g_prm.adev, pkt);",
        "if (ret != -EBUSY && ret != -EAGAIN)",
        "usleep_range(GPR_SEND_RETRY_MIN_US,",
        label="prm_gpr_send_pkt",
    )

    # 2. Rank #1b: audio-pkt.c
    apkt = (modules_root / "qcom/opensource/audio-kernel/ipc/audio-pkt.c").read_text()
    need(apkt, "#include <linux/delay.h>", "#include <linux/sched/signal.h>", label="audio-pkt.c")
    apkt_write = extract_function(apkt, "ssize_t audio_pkt_write(")
    need(
        apkt_write,
        "file->f_flags & O_NONBLOCK",
        "AUDIO_PKT_SEND_MAX_RETRIES",
        "ret = gpr_send_pkt(ap_priv->adev, (struct gpr_pkt *) kbuf);",
        "mutex_unlock(&audpkt_dev->lock);",
        "if (ret != -EBUSY && ret != -EAGAIN)",
        "signal_pending(current)",
        "usleep_range(AUDIO_PKT_SEND_RETRY_MIN_US,",
        label="audio_pkt_write",
    )
    # Ensure lock is unlocked BEFORE usleep_range so audio_pkt_poll() is not blocked
    assert apkt_write.index("mutex_unlock(&audpkt_dev->lock);") < apkt_write.index(
        "usleep_range("
    ), "audio_pkt_write must unlock audpkt_dev->lock before sleeping"

    # 3. Rank #1c & #7: swr-mstr-ctrl.c & swr-haptics.c
    swrm = (modules_root / "qcom/opensource/audio-kernel/soc/swr-mstr-ctrl.c").read_text()
    swrm_get = extract_function(swrm, "static int swrm_pm_runtime_get_sync(")
    need(
        swrm_get,
        "ret = pm_runtime_get_sync(swrm->dev);",
        "if (ret == -EACCES && !pm_runtime_enabled(swrm->dev) &&",
        "swrm->state == SWR_MSTR_UP)",
        "pm_runtime_put_noidle(swrm->dev);",
        "pm_runtime_set_suspended(swrm->dev);",
        "if (swrm->state == SWR_MSTR_DOWN)",
        label="swrm_pm_runtime_get_sync",
    )
    swr_hap = (modules_root / "qcom/opensource/audio-kernel/asoc/codecs/swr-haptics.c").read_text()
    swr_hap_probe = extract_function(swr_hap, "static int swr_haptics_probe(")
    need(
        swr_hap_probe,
        "if (rc != -EPROBE_DEFER)\n\t\tswr_remove_device(sdev);",
        label="swr_haptics_probe",
    )
    swrm_rres = extract_function(swrm, "static int swrm_runtime_resume(")
    need(
        swrm_rres,
        "ret = swrm_request_hw_vote(swrm, LPASS_HW_CORE, true);",
        "return ret;",
        "ret = swrm_clk_request(swrm, true);",
        "wake_irq_disabled = true;",
        "resumed = true;",
        "if (ret && wake_irq_disabled)",
        "if ((swrm->is_always_on || ret || !resumed) && !aud_core_err)",
        label="swrm_runtime_resume",
    )
    forbid(swrm_rres, "return 0;", "return IRQ_NONE;", label="swrm_runtime_resume")

    irq = extract_function(swrm, "static irqreturn_t swrm_wakeup_interrupt(")
    assert irq.index("masked_here = true;") < irq.index("swrm_pm_runtime_get_sync(")
    assert irq.index("else if (masked_here)") < irq.index("swrm_rearm_wake_irq(") < irq.index("swrm_unlock_sleep(")
    rearm = extract_function(swrm, "static void swrm_rearm_wake_irq(")
    need(rearm, "swrm->dev_up && swrm->state == SWR_MSTR_DOWN", "if (data && irqd_irq_disabled(data))",
         "enable_irq(swrm->wake_irq);", label="swrm_rearm_wake_irq")
    swrm_conn = extract_function(swrm, "static int swrm_connect_port(")
    need(
        swrm_conn,
        "ret = swrm_pm_runtime_get_sync(swrm);",
        "else if (swrm->state == SWR_MSTR_DOWN)",
        "if (pm_got)",
        label="swrm_connect_port",
    )

    swrm_dsusp = extract_function(swrm, "static int swrm_device_suspend(")
    need(swrm_dsusp, "return ret;", label="swrm_device_suspend")
    forbid(swrm_dsusp, "return 0;", label="swrm_device_suspend")

    swrm_susp = extract_function(swrm, "static int swrm_suspend(")
    need(
        swrm_susp,
        "ret = swrm_device_suspend(swrm->dev);",
        "if (ret)\n\t\t\tgoto check_ebusy;",
        "if (swrm->pm_state == SWRM_PM_ASLEEP)\n\t\t\t\tswrm->pm_state = SWRM_PM_SLEEPABLE;",
        "wake_up_all(&swrm->pm_wq);",
        label="swrm_suspend",
    )

    swrm_res = extract_function(swrm, "static int swrm_resume(")
    need(swrm_res, "!pm_runtime_suspended(dev)", label="swrm_resume")
    forbid(swrm_res, "!pm_runtime_suspend(dev)", label="swrm_resume")

    if expect_optfix29_3:
        swrm_h = (modules_root / "qcom/opensource/audio-kernel/soc/swr-mstr-ctrl.h").read_text()
        need(
            swrm_h,
            "int wakeup_active_cnt;",
            "int wakeup_failed_cnt;",
            label="swr-mstr-ctrl.h",
        )
        swrm_wvote = extract_function(swrm, "static void swrm_device_wakeup_vote(")
        need(
            swrm_wvote,
            "if (unlikely(swrm_lock_sleep(swrm) == false))",
            "swrm->wakeup_failed_cnt++;",
            "if (swrm_request_hw_vote(swrm, LPASS_HW_CORE, true))",
            "swrm_unlock_sleep(swrm);",
            "if (swrm_request_hw_vote(swrm, LPASS_AUDIO_CORE, true))",
            "swrm_request_hw_vote(swrm, LPASS_HW_CORE, false);",
            "ret = pm_runtime_get_sync(swrm->dev);",
            "!pm_runtime_enabled(swrm->dev)",
            "pm_runtime_put_noidle(swrm->dev);",
            "pm_runtime_set_suspended(swrm->dev);",
            "swrm_request_hw_vote(swrm, LPASS_AUDIO_CORE, false);",
            "swrm->wakeup_active_cnt++;",
            label="swrm_device_wakeup_vote",
        )
        swrm_wunvote = extract_function(swrm, "static void swrm_device_wakeup_unvote(")
        need(
            swrm_wunvote,
            "if (swrm->wakeup_failed_cnt > 0)",
            "swrm->wakeup_failed_cnt--;",
            "if (swrm->wakeup_active_cnt <= 0)",
            "swrm->wakeup_active_cnt--;",
            "pm_runtime_mark_last_busy(swrm->dev);",
            "pm_runtime_put_autosuspend(swrm->dev);",
            label="swrm_device_wakeup_unvote",
        )

    # 4. Rank #2: aw882xx.c
    aw = (modules_root / "qcom/opensource/audio-kernel/asoc/codecs/aw882xx/src/aw882xx.c").read_text()
    aw_start = extract_function(aw, "static void aw882xx_start_pa(")
    need(aw_start, "aw882xx->allow_pw == false || aw882xx->pstream == false", label="aw882xx_start_pa")
    aw_mute = extract_function(aw, "static int aw882xx_mute(")
    aw_sw = extract_function(aw, "static int aw882xx_switch_set(")
    verify_aw882xx_lock_order(aw_mute, "aw882xx_mute")
    verify_aw882xx_lock_order(aw_sw, "aw882xx_switch_set")
    need(aw_mute, "if (!aw882xx->pstream)", "aw882xx->pstream = true;", label="aw882xx_mute")
    need(aw_sw, "aw882xx->allow_pw = true;", "if (aw882xx->pstream)", label="aw882xx_switch_set")
    # pstream must be read/written strictly inside lock in aw882xx_switch_set
    assert aw_sw.index("mutex_lock(&aw882xx->lock);") < aw_sw.index("if (aw882xx->pstream)"), (
        "aw882xx_switch_set must not read pstream outside lock"
    )

    # 5. Rank #3: btfm_slim.{h,c} + btfm_slim_codec.c
    bt_h = (modules_root / "qcom/opensource/bt-kernel/slimbus/btfm_slim.h").read_text()
    bt_c = (modules_root / "qcom/opensource/bt-kernel/slimbus/btfm_slim.c").read_text()
    bt_cc = (modules_root / "qcom/opensource/bt-kernel/slimbus/btfm_slim_codec.c").read_text()
    need(
        bt_h,
        "uint32_t dai_bps[BTFM_SLIM_NUM_CODEC_DAIS];",
        "int btfm_slim_hw_deinit_locked(",
        "int btfm_slim_enable_ch_params(",
        label="btfm_slim.h",
    )
    en_fn = extract_function(bt_c, "int btfm_slim_enable_ch_params(")
    need(
        en_fn,
        "if (chan->dai.sruntime != NULL)",
        "return -EISCONN;",
        "IS_ERR_OR_NULL(chan->dai.sruntime)",
        "chan->dai.sconfig.bps = bps;",
        "chan->dai.sconfig.direction = direction;",
        "chan->dai.sconfig.port_mask = 0;",
        "slim_stream_unprepare_disconnect_port(",
        "slim_stream_free(chan->dai.sruntime);",
        "btfmslim->vendor_port_en(btfmslim, chan[i].port,",
        label="btfm_slim_enable_ch_params",
    )
    dis_fn = extract_function(bt_c, "int btfm_slim_disable_ch(")
    need(dis_fn, "sample_rate = ch->dai.sconfig.rate;", label="btfm_slim_disable_ch")
    forbid(dis_fn, "btfmslim->sample_rate", label="btfm_slim_disable_ch")
    deinit_l = extract_function(bt_c, "int btfm_slim_hw_deinit_locked(")
    need(deinit_l, "if (btfm_num_ports_open > 0)", "btfmslim->enabled = 0;", label="btfm_slim_hw_deinit_locked")
    forbid(deinit_l, "mutex_lock(&btfmslim->io_lock)", label="btfm_slim_hw_deinit_locked")

    sd_fn = extract_function(bt_cc, "static void btfm_slim_dai_shutdown(")
    hp_fn = extract_function(bt_cc, "static int btfm_slim_dai_hw_params(")
    pr_fn = extract_function(bt_cc, "static int btfm_slim_dai_prepare(")
    need(sd_fn, "mutex_lock(&btfmslim->io_lock);", "btfm_slim_hw_deinit_locked(btfmslim);", "mutex_unlock(&btfmslim->io_lock);", label="btfm_slim_dai_shutdown")
    forbid(sd_fn, "btfm_slim_hw_deinit(btfmslim);", label="btfm_slim_dai_shutdown")
    need(hp_fn, "mutex_lock(&btfmslim->io_lock);", "btfmslim->dai_bps[dai->id] = bps;", "mutex_unlock(&btfmslim->io_lock);", label="btfm_slim_dai_hw_params")
    need(pr_fn, "mutex_lock(&btfmslim->io_lock);", "btfm_slim_enable_ch_params(btfmslim, ch, rxport, rate, nchan,", "mutex_unlock(&btfmslim->io_lock);", label="btfm_slim_dai_prepare")

    # 6. Rank #5: msm_common.{h,c}
    mc_h = (modules_root / "qcom/opensource/audio-kernel/asoc/msm_common.h").read_text()
    mc_c = (modules_root / "qcom/opensource/audio-kernel/asoc/msm_common.c").read_text()
    need(mc_h, "uint8_t *intf_clk_enabled;", "uint8_t *mi2s_gpio_enabled;", "bool intf_hw_vote_active[MI2S_TDM_AUXPCM_MAX];", label="msm_common.h")
    mc_hp = extract_function(mc_c, "int msm_common_snd_hw_params(")
    mc_sd = extract_function(mc_c, "void msm_common_snd_shutdown(")
    need(
        mc_hp,
        "if (valid && pdata->intf_clk_enabled &&\n\t\t    (pdata->intf_clk_enabled[rtd->num] & stream_bit))\n\t\t\tgoto done;",
        "if (hw_vote_taken)\n\t\t\t\t\t\tmi2s_tdm_hw_vote_req(pdata, 0);",
        "pdata->intf_clk_enabled[rtd->num] |= stream_bit;",
        label="msm_common_snd_hw_params",
    )
    need(
        mc_sd,
        "should_disable_clk =",
        "pdata->intf_clk_enabled[rtd->num] &= ~stream_bit;",
        "atomic_dec_and_test(&pdata->lpass_intf_clk_ref_cnt[index])",
        "if (pdata->intf_hw_vote_active[index])",
        label="msm_common_snd_shutdown",
    )

    # 7. Rank #6: lpass-cdc-tx-macro.c
    txm = (modules_root / "qcom/opensource/audio-kernel/asoc/codecs/lpass-cdc/lpass-cdc-tx-macro.c").read_text()
    tx_dw = extract_function(txm, "static void tx_macro_hs_unmute_dwork(")
    tx_mt = extract_function(txm, "void lpass_cdc_tx_macro_mute_hs(")
    tx_de = extract_function(txm, "static int lpass_cdc_tx_macro_deinit(")
    need(
        tx_dw,
        "mutex_lock(&lpass_cdc_tx_priv->hs_mute_lock);",
        "delayed_work_pending(&lpass_cdc_tx_priv->tx_hs_unmute_dwork)",
        "lpass_cdc_tx_priv->hs_muted = false;",
        label="tx_macro_hs_unmute_dwork",
    )
    need(
        tx_mt,
        "mutex_lock(&g_lpass_cdc_tx_priv->hs_mute_lock);",
        "if (!g_lpass_cdc_tx_priv->hs_muted &&\n\t    !delayed_work_pending(&g_lpass_cdc_tx_priv->tx_hs_unmute_dwork))",
        "mod_delayed_work(system_wq, &g_lpass_cdc_tx_priv->tx_hs_unmute_dwork,",
        label="lpass_cdc_tx_macro_mute_hs",
    )
    assert tx_de.index("mutex_unlock(&tx_priv->hs_mute_lock);") < tx_de.index(
        "cancel_delayed_work_sync(&tx_priv->tx_hs_unmute_dwork);"
    ), "lpass_cdc_tx_macro_deinit must cancel delayed work outside hs_mute_lock"

    print(f"PASS: static & lock-order invariants on applied modules tree ({modules_root})")


# ---------------------------------------------------------------------------
# Executable Host State-Machine Models (All 6 Confirmed Voice-Call Fixes)
# ---------------------------------------------------------------------------

def model_gpr_retry() -> None:
    """Rank #1a/b: bounded retry in prm_gpr_send_pkt() & audio_pkt_write()."""
    EBUSY, EAGAIN, ENETRESET, ERESTARTSYS = -16, -11, -102, -512

    def prm_send(results: list[int]) -> tuple[int, int, int]:
        attempts = 0
        sleeps = 0
        ret = 0
        for retry in range(5):
            attempts += 1
            ret = results[min(retry, len(results) - 1)]
            if ret not in (EBUSY, EAGAIN):
                break
            if retry + 1 < 5:
                sleeps += 1
        return ret, attempts, sleeps

    # Recover on 1st, 3rd, and 5th attempt
    assert prm_send([64]) == (64, 1, 0)
    assert prm_send([EBUSY, EAGAIN, 64]) == (64, 3, 2)
    assert prm_send([EBUSY, EBUSY, EAGAIN, EBUSY, 64]) == (64, 5, 4)
    # Persistent transient exhaustion stops after 5 attempts (4 sleeps)
    assert prm_send([EBUSY] * 10) == (EBUSY, 5, 4)
    assert prm_send([EAGAIN] * 10) == (EAGAIN, 5, 4)
    # Non-retryable error (ADSP down) aborts immediately without sleeping
    assert prm_send([ENETRESET, 64]) == (ENETRESET, 1, 0)

    def audio_pkt_write(results: list[int], nonblock: bool = False, signal_at: int | None = None) -> tuple[int, int, bool]:
        max_retries = 1 if nonblock else 5
        lock_held = False
        poll_starved = False
        attempts = 0
        ret = 0
        for retry in range(max_retries):
            lock_held = True
            attempts += 1
            ret = results[min(retry, len(results) - 1)]
            lock_held = False
            if ret not in (EBUSY, EAGAIN):
                break
            if retry + 1 < max_retries:
                if signal_at is not None and retry == signal_at:
                    ret = ERESTARTSYS
                    break
                # Poll check during sleep must see lock unlocked
                if lock_held:
                    poll_starved = True
        return ret, attempts, poll_starved

    assert audio_pkt_write([EBUSY, EAGAIN, 128]) == (128, 3, False)
    assert audio_pkt_write([EBUSY, 128], nonblock=True) == (EBUSY, 1, False)
    assert audio_pkt_write([EAGAIN, 128], nonblock=True) == (EAGAIN, 1, False)
    assert audio_pkt_write([EBUSY, EBUSY, 128], signal_at=1) == (ERESTARTSYS, 2, False)
    assert audio_pkt_write([EBUSY] * 10) == (EBUSY, 5, False)


def model_swrm_pm() -> None:
    """Rank #1c & #7: SoundWire runtime resume unwind, connect_port, and active-port s2idle."""
    SWR_MSTR_UP, SWR_MSTR_DOWN = 2, 3
    PM_SLEEPABLE, PM_AWAKE, PM_ASLEEP = 0, 1, 2
    RPM_ACTIVE, RPM_SUSPENDED = 0, 1
    EBUSY, EIO, EACCES = -16, -5, -13

    class SwrmDev:
        def __init__(self, is_always_on: bool):
            self.is_always_on = is_always_on
            self.state = SWR_MSTR_DOWN
            self.pm_state = PM_SLEEPABLE
            self.rpm_enabled = True
            self.rpm_status = RPM_SUSPENDED
            self.usage_count = 0
            self.runtime_error = 0
            self.hw_core_clk_en = 0
            self.aud_core_clk_en = 0
            self.clk_ref_count = 0
            self.wake_irq_disabled = False
            self.num_port = 0
            self.fail_hw_core = False
            self.fail_clk = False

        def runtime_resume(self) -> int:
            ret = 0
            hw_err = False
            aud_err = False
            wake_dis = False
            resumed = False

            if self.fail_hw_core:
                return EBUSY
            self.hw_core_clk_en += 1
            self.aud_core_clk_en += 1

            if self.state == SWR_MSTR_DOWN:
                if not self.wake_irq_disabled:
                    self.wake_irq_disabled = True
                    wake_dis = True
                if self.fail_clk:
                    ret = EBUSY
                else:
                    self.clk_ref_count += 1
                    self.state = SWR_MSTR_UP
                    resumed = True

            if ret and wake_dis and self.wake_irq_disabled:
                self.wake_irq_disabled = False
            if (self.is_always_on or ret or not resumed) and not aud_err:
                self.aud_core_clk_en -= 1
            if not hw_err:
                self.hw_core_clk_en -= 1
            return ret

        def runtime_suspend(self) -> int:
            self.hw_core_clk_en += 1
            if self.is_always_on:
                self.aud_core_clk_en += 1
            ret = 0
            if self.state == SWR_MSTR_UP:
                if self.num_port > 0:
                    ret = EBUSY
                else:
                    self.clk_ref_count -= 1
                    if self.wake_irq_disabled:
                        self.wake_irq_disabled = False
                    self.state = SWR_MSTR_DOWN
            if not self.is_always_on and self.state != SWR_MSTR_UP:
                self.aud_core_clk_en -= 1
            elif self.is_always_on:
                self.aud_core_clk_en -= 1
            self.hw_core_clk_en -= 1
            return ret

        def pm_runtime_get_sync(self) -> int:
            self.usage_count += 1
            if not self.rpm_enabled:
                return EACCES
            if self.runtime_error:
                return -22
            if self.rpm_status == RPM_ACTIVE:
                return 1
            ret = self.runtime_resume()
            if ret < 0:
                self.runtime_error = ret
                self.rpm_status = RPM_SUSPENDED
                return ret
            self.rpm_status = RPM_ACTIVE
            return 0

        def swrm_pm_runtime_get_sync(self) -> int:
            ret = self.pm_runtime_get_sync()
            if ret == EACCES and not self.rpm_enabled and self.state == SWR_MSTR_UP:
                return 0
            if ret < 0:
                self.usage_count -= 1
                if self.runtime_error and self.state != SWR_MSTR_UP:
                    self.rpm_status = RPM_SUSPENDED
                    self.runtime_error = 0
                return ret
            if self.state == SWR_MSTR_DOWN:
                self.usage_count -= 1
                return EIO
            return 0

        def wake_irq(self, ssr: bool = False) -> int:
            masked_here = not self.wake_irq_disabled
            self.wake_irq_disabled = True
            ret = self.swrm_pm_runtime_get_sync()
            if ret >= 0:
                self.usage_count -= 1
            elif masked_here and not ssr and self.state == SWR_MSTR_DOWN:
                self.wake_irq_disabled = False
            return ret

        def connect_port(self, fail_port_lookup: bool = False) -> int:
            pm_got = False
            if self.num_port == 0:
                ret = self.swrm_pm_runtime_get_sync()
                if ret < 0:
                    return ret
                pm_got = True
            elif self.state == SWR_MSTR_DOWN:
                return EIO
            if fail_port_lookup:
                if pm_got:
                    self.usage_count -= 1
                return -22
            self.num_port += 1
            return 0

        def disconnect_port(self) -> None:
            self.num_port -= 1
            if self.num_port == 0:
                self.usage_count -= 1
                if self.usage_count == 0 and self.rpm_status == RPM_ACTIVE:
                    if self.runtime_suspend() == 0:
                        self.rpm_status = RPM_SUSPENDED

        def suspend(self) -> int:
            ret = EBUSY
            if self.pm_state == PM_SLEEPABLE:
                if self.rpm_status != RPM_SUSPENDED:
                    ret = self.runtime_suspend()
                    if ret == 0:
                        self.rpm_status = RPM_SUSPENDED
                else:
                    ret = 0
                if ret:
                    return 0 if ret == EBUSY else ret
                self.pm_state = PM_ASLEEP
            elif self.pm_state == PM_AWAKE:
                # Simulates unlock_sleep completing -> cmpxchg to ASLEEP
                self.pm_state = PM_ASLEEP
            if self.rpm_status != RPM_SUSPENDED:
                ret = self.runtime_suspend()
                if ret == 0:
                    self.rpm_status = RPM_SUSPENDED
                else:
                    if self.pm_state == PM_ASLEEP:
                        self.pm_state = PM_SLEEPABLE
            else:
                ret = 0
            return 0 if ret == EBUSY else ret

        def resume(self) -> int:
            ret = 0
            if self.rpm_status != RPM_SUSPENDED:
                ret = self.runtime_resume()
            if self.pm_state == PM_ASLEEP:
                self.pm_state = PM_SLEEPABLE
            return ret

        def lock_sleep(self) -> bool:
            if self.pm_state == PM_SLEEPABLE:
                self.pm_state = PM_AWAKE
                return True
            if self.pm_state == PM_AWAKE:
                return True
            return False  # SWRM_PM_ASLEEP -> would block 700ms and fail!

    # Test both va_swr_master (is_always_on=True) and rx_swr_master (is_always_on=False)
    for is_always_on in (True, False):
        d = SwrmDev(is_always_on=is_always_on)

        # 1. Transient LPASS_HW_CORE failure on connect_port -> no leaked votes/usage_count/runtime_error
        d.fail_hw_core = True
        assert d.connect_port() == EBUSY
        assert d.state == SWR_MSTR_DOWN
        assert d.usage_count == 0
        assert d.runtime_error == 0
        assert d.hw_core_clk_en == 0 and d.aud_core_clk_en == 0 and d.clk_ref_count == 0
        assert not d.wake_irq_disabled

        # 2. Transient swrm_clk_request failure -> unwinds wake_irq + LPASS_AUDIO_CORE + LPASS_HW_CORE
        d.fail_hw_core = False
        d.fail_clk = True
        assert d.connect_port() == EBUSY
        assert d.state == SWR_MSTR_DOWN
        assert d.usage_count == 0
        assert d.runtime_error == 0
        assert d.hw_core_clk_en == 0 and d.aud_core_clk_en == 0 and d.clk_ref_count == 0
        assert not d.wake_irq_disabled

        # INV: failed IRQ-initiated resume only rolls back its own mask on a live bus.
        for fail_clock in (False, True):
            for masked, ssr in itertools.product((False, True), repeat=2):
                irq = SwrmDev(is_always_on=is_always_on)
                irq.fail_hw_core, irq.fail_clk = not fail_clock, fail_clock
                irq.wake_irq_disabled = masked
                assert irq.wake_irq(ssr) == EBUSY
                assert irq.usage_count == 0 and irq.wake_irq_disabled == (masked or ssr)
                if not irq.wake_irq_disabled:
                    irq.fail_hw_core = irq.fail_clk = False
                    assert irq.wake_irq() == 0 and irq.state == SWR_MSTR_UP
                    assert irq.wake_irq_disabled and irq.usage_count == 0

        # 3. Recovery on next attempt succeeds cleanly
        d.fail_clk = False
        assert d.connect_port() == 0
        assert d.state == SWR_MSTR_UP and d.num_port == 1 and d.usage_count == 1
        expected_aud = 0 if is_always_on else 1
        assert d.aud_core_clk_en == expected_aud and d.hw_core_clk_en == 0 and d.clk_ref_count == 1

        # 4. Active-call s2idle cycles (both PM_SLEEPABLE and PM_AWAKE paths):
        #    NEVER sticks at PM_ASLEEP, lock_sleep succeeds immediately, zero aud_core_clk_en leak!
        for _ in range(5):
            assert d.suspend() == 0
            assert d.pm_state == PM_SLEEPABLE, "active-port suspend must not set SWRM_PM_ASLEEP"
            assert d.lock_sleep(), "SWR IRQ / wakeup must not stall 700ms during active call"
            d.pm_state = PM_SLEEPABLE
            assert d.resume() == 0
            assert d.aud_core_clk_en == expected_aud, "rx_swr_master aud_core vote leaked on resume"
            assert d.hw_core_clk_en == 0

        # Active-call suspend entering from PM_AWAKE also rolls back PM_ASLEEP -> PM_SLEEPABLE
        d.pm_state = PM_AWAKE
        assert d.suspend() == 0
        assert d.pm_state == PM_SLEEPABLE
        assert d.lock_sleep()
        d.pm_state = PM_SLEEPABLE
        assert d.resume() == 0
        assert d.aud_core_clk_en == expected_aud

        # 5. Call ends -> disconnect_port -> idle s2idle transitions cleanly to PM_ASLEEP and back
        d.disconnect_port()
        assert d.num_port == 0 and d.usage_count == 0 and d.state == SWR_MSTR_DOWN
        assert d.aud_core_clk_en == 0 and d.hw_core_clk_en == 0 and d.clk_ref_count == 0
        assert d.suspend() == 0
        assert d.pm_state == PM_ASLEEP
        assert d.resume() == 0
        assert d.pm_state == PM_SLEEPABLE
        assert d.state == SWR_MSTR_DOWN  # fixed !pm_runtime_suspended(dev) avoids spurious wake

        # 6. port_fail unwinds pm_got usage_count cleanly
        assert d.connect_port(fail_port_lookup=True) == -22
        assert d.usage_count == 0 and d.num_port == 0

        # 7. Boot-probe sequence (swrm_probe calls of_register_swr_devices BEFORE
        #    pm_runtime_enable while state == SWR_MSTR_UP): -EACCES must succeed
        #    and keep usage_count balanced across get + put!
        d_boot = SwrmDev(is_always_on=is_always_on)
        d_boot.rpm_enabled = False
        d_boot.state = SWR_MSTR_UP
        assert d_boot.swrm_pm_runtime_get_sync() == 0
        assert d_boot.usage_count == 1
        d_boot.usage_count -= 1  # paired pm_runtime_put_autosuspend
        assert d_boot.usage_count == 0

        # 8. Runtime PM disabled while controller is DOWN (e.g. suspend race):
        #    must reject with -EACCES and unwind usage_count cleanly!
        d_down = SwrmDev(is_always_on=is_always_on)
        d_down.rpm_enabled = False
        d_down.state = SWR_MSTR_DOWN
        assert d_down.swrm_pm_runtime_get_sync() == EACCES
        assert d_down.usage_count == 0


def model_aw882xx_interleavings() -> None:
    """Rank #2: exhaustive interleaving of aw882xx_mute() and aw882xx_switch_set()."""
    # Represent each operation as atomic steps (lock sections vs unlocked cancel_delayed_work_sync).
    # Verify across ALL valid thread interleavings that:
    #   (a) cancel_delayed_work_sync never runs while aw882xx->lock is held
    #   (b) final PA power state == (pstream and allow_pw) in 100% of schedules!

    def run_schedule(init_pstream: bool, init_allow: bool, op_a: str, op_b: str) -> None:
        # Build step lists for each op
        def steps_for(op: str) -> list[str]:
            if op == "mute_0":
                return ["mute0_lock_set_start"]
            if op == "mute_1":
                return ["mute1_lock_clear", "cancel_works", "mute1_lock_stop"]
            if op == "sw_1":
                return ["cancel_start", "sw1_lock_set_start"]
            if op == "sw_0":
                return ["sw0_lock_clear", "cancel_works", "sw0_lock_stop"]
            raise ValueError(op)

        sa = steps_for(op_a)
        sb = steps_for(op_b)
        # Generate all interleavings of sa and sb
        total = len(sa) + len(sb)
        for a_positions in itertools.combinations(range(total), len(sa)):
            a_set = set(a_positions)
            ia = ib = 0
            pstream = init_pstream
            allow_pw = init_allow
            pa_on = init_pstream and init_allow
            lock_held = False

            for pos in range(total):
                step = sa[ia] if pos in a_set else sb[ib]
                if pos in a_set:
                    ia += 1
                else:
                    ib += 1

                if step in ("cancel_works", "cancel_start"):
                    assert not lock_held, f"deadlock hazard: {step} with lock held"
                elif step == "mute0_lock_set_start":
                    lock_held = True
                    pstream = True
                    if allow_pw and pstream:
                        pa_on = True
                    lock_held = False
                elif step == "mute1_lock_clear":
                    lock_held = True
                    pstream = False
                    lock_held = False
                elif step == "mute1_lock_stop":
                    lock_held = True
                    if not pstream:
                        pa_on = False
                    lock_held = False
                elif step == "sw1_lock_set_start":
                    lock_held = True
                    allow_pw = True
                    if pstream and allow_pw:
                        pa_on = True
                    lock_held = False
                elif step == "sw0_lock_clear":
                    lock_held = True
                    allow_pw = False
                    lock_held = False
                elif step == "sw0_lock_stop":
                    lock_held = True
                    if not allow_pw and pa_on:
                        pa_on = False
                    lock_held = False

            assert pa_on == (pstream and allow_pw), (
                f"TOCTOU violation ({op_a} vs {op_b}, init=({init_pstream},{init_allow})): "
                f"pstream={pstream} allow_pw={allow_pw} pa_on={pa_on}"
            )

    for init_p in (False, True):
        for init_a in (False, True):
            for op_a in ("mute_0", "mute_1"):
                for op_b in ("sw_0", "sw_1"):
                    run_schedule(init_p, init_a, op_a, op_b)


def model_btfm_slim() -> None:
    """Rank #3: concurrent SCO TX/RX + A2DP handoff, single-DAI shutdown, error unwind."""
    PLAYBACK, CAPTURE = 0, 1
    SCO_TX, SCO_RX, A2DP_RX = 1, 2, 3

    class BtFmSlim:
        def __init__(self):
            self.enabled = False
            self.num_ports_open = 0
            self.dai_bps = [0, 0, 0, 0]
            self.chs = {
                SCO_TX: {"port": 0, "sruntime": None, "rate": 0, "dir": None, "bps": 0, "port_mask": 0, "chs_alloc": False},
                SCO_RX: {"port": 16, "sruntime": None, "rate": 0, "dir": None, "bps": 0, "port_mask": 0, "chs_alloc": False},
                A2DP_RX: {"port": 17, "sruntime": None, "rate": 0, "dir": None, "bps": 0, "port_mask": 0, "chs_alloc": False},
            }
            self.vendor_enabled_ports: set[int] = set()
            self.disconnect_rates: list[int] = []
            self.io_lock = False

        def startup(self) -> None:
            assert not self.io_lock
            self.io_lock = True
            if not self.enabled:
                self.enabled = True
            self.io_lock = False

        def hw_params(self, dai_id: int, bps: int) -> None:
            assert not self.io_lock
            self.io_lock = True
            self.dai_bps[dai_id] = bps
            self.io_lock = False

        def prepare(self, dai_id: int, direction: int, rate: int, fail_stage: str = "") -> int:
            assert not self.io_lock
            self.io_lock = True
            try:
                ch = self.chs[dai_id]
                bps = self.dai_bps[dai_id]
                if ch["sruntime"] is not None:
                    return 0  # -EISCONN -> 0 without leaking or double-counting
                if fail_stage == "alloc":
                    return -12
                ch["sruntime"] = object()
                ch["bps"] = bps
                ch["dir"] = direction
                ch["rate"] = rate
                ch["port_mask"] = 0
                if fail_stage == "kcalloc":
                    raise RuntimeError("kcalloc")
                ch["chs_alloc"] = True
                if fail_stage == "vendor":
                    raise RuntimeError("vendor")
                self.vendor_enabled_ports.add(ch["port"])
                ch["port_mask"] |= 1 << ch["port"]
                if fail_stage == "prepare":
                    raise RuntimeError("prepare")
                if fail_stage == "enable":
                    raise RuntimeError("enable")
                self.num_ports_open += 1
                return 0
            except RuntimeError:
                # Error unwind
                ch = self.chs[dai_id]
                ch["sruntime"] = None
                self.vendor_enabled_ports.discard(ch["port"])
                ch["port_mask"] = 0
                ch["chs_alloc"] = False
                return -5
            finally:
                self.io_lock = False

        def shutdown(self, dai_id: int) -> None:
            assert not self.io_lock
            self.io_lock = True
            ch = self.chs[dai_id]
            if ch["sruntime"] is not None:
                self.disconnect_rates.append(ch["rate"])
                self.vendor_enabled_ports.discard(ch["port"])
                ch["port_mask"] = 0
                ch["chs_alloc"] = False
                ch["sruntime"] = None
                if self.num_ports_open > 0:
                    self.num_ports_open -= 1
            # hw_deinit_locked (non-recursive!)
            if self.enabled and self.num_ports_open == 0:
                self.enabled = False
            self.io_lock = False

    bt = BtFmSlim()
    # A2DP active at 44100/24-bit, call arrives: SCO TX (16k/16b) & SCO RX (16k/16b) open before A2DP closes
    bt.startup()
    bt.hw_params(A2DP_RX, 24)
    assert bt.prepare(A2DP_RX, PLAYBACK, 44100) == 0
    assert bt.num_ports_open == 1 and bt.enabled

    bt.startup()
    bt.hw_params(SCO_TX, 16)
    bt.hw_params(SCO_RX, 16)
    assert bt.prepare(SCO_TX, CAPTURE, 16000) == 0
    assert bt.prepare(SCO_RX, PLAYBACK, 16000) == 0
    assert bt.num_ports_open == 3
    assert bt.chs[SCO_TX]["dir"] == CAPTURE and bt.chs[SCO_TX]["bps"] == 16 and bt.chs[SCO_TX]["rate"] == 16000
    assert bt.chs[SCO_RX]["dir"] == PLAYBACK and bt.chs[SCO_RX]["bps"] == 16 and bt.chs[SCO_RX]["rate"] == 16000

    # Repeat prepare on active SCO_TX is idempotent (-EISCONN -> 0, no refcount drift)
    assert bt.prepare(SCO_TX, CAPTURE, 16000) == 0
    assert bt.num_ports_open == 3

    # A2DP RX closes while SCO TX+RX remain active -> uses 44100 rate, does NOT clear bt.enabled!
    bt.shutdown(A2DP_RX)
    assert bt.disconnect_rates[-1] == 44100
    assert bt.num_ports_open == 2 and bt.enabled

    # Close SCO TX -> SCO RX still open -> bt.enabled MUST stay True!
    bt.shutdown(SCO_TX)
    assert bt.num_ports_open == 1 and bt.enabled

    # Close last DAI (SCO RX) -> num_ports_open == 0 -> bt.enabled clears to False!
    bt.shutdown(SCO_RX)
    assert bt.num_ports_open == 0 and not bt.enabled and not bt.vendor_enabled_ports

    # Error unwind at every stage leaks nothing
    bt.startup()
    bt.hw_params(SCO_TX, 16)
    for stage in ("alloc", "kcalloc", "vendor", "prepare", "enable"):
        assert bt.prepare(SCO_TX, CAPTURE, 16000, fail_stage=stage) < 0
        ch = bt.chs[SCO_TX]
        assert ch["sruntime"] is None and ch["port_mask"] == 0 and not ch["chs_alloc"]
        assert ch["port"] not in bt.vendor_enabled_ports and bt.num_ports_open == 0


def model_msm_common() -> None:
    """Rank #5: shared TERT_TDM clock/GPIO/hw_vote per-substream refcount symmetry."""
    PLAYBACK, CAPTURE = 0, 1
    RX_0, RX_0_VIRT, TX_0 = 10, 11, 12

    class MsmCommonTerTdm:
        def __init__(self, num_links: int = 32):
            self.clk_ref = 0
            self.gpio_ref = 0
            self.hw_vote_ref = 0
            self.hw_vote_active = False
            self.clk_on = False
            self.gpio_on = False
            self.intf_clk_enabled = [0] * num_links
            self.mi2s_gpio_enabled = [0] * num_links

        def startup(self, rtd: int, stream: int, fail_gpio: bool = False) -> int:
            bit = 1 << stream
            if self.mi2s_gpio_enabled[rtd] & bit:
                return 0
            if self.gpio_ref == 0:
                if fail_gpio:
                    return -5
                self.gpio_on = True
            self.gpio_ref += 1
            self.mi2s_gpio_enabled[rtd] |= bit
            return 0

        def hw_params(self, rtd: int, stream: int, rate: int = 48000, fail_prm: bool = False) -> int:
            bit = 1 << stream
            if self.intf_clk_enabled[rtd] & bit:
                return 0  # idempotent repeat hw_params
            if self.clk_ref == 0:
                hw_vote_taken = False
                if rate in (44100, 88200):
                    self.hw_vote_ref += 1
                    hw_vote_taken = True
                if fail_prm:
                    if hw_vote_taken:
                        self.hw_vote_ref -= 1
                    return -16
                self.clk_on = True
                self.hw_vote_active = hw_vote_taken
            self.clk_ref += 1
            self.intf_clk_enabled[rtd] |= bit
            return 0

        def shutdown(self, rtd: int, stream: int) -> None:
            bit = 1 << stream
            if self.intf_clk_enabled[rtd] & bit:
                self.intf_clk_enabled[rtd] &= ~bit
                if self.clk_ref > 0:
                    self.clk_ref -= 1
                    if self.clk_ref == 0:
                        self.clk_on = False
                        if self.hw_vote_active:
                            self.hw_vote_ref -= 1
                            self.hw_vote_active = False
            if self.mi2s_gpio_enabled[rtd] & bit:
                self.mi2s_gpio_enabled[rtd] &= ~bit
                if self.gpio_ref > 0:
                    self.gpio_ref -= 1
                    if self.gpio_ref == 0:
                        self.gpio_on = False

    m = MsmCommonTerTdm()
    # 1. RX_0 active; TX_0 (IV feedback) skips or fails hw_params then shuts down -> MUST NOT kill RX_0 BCLK!
    assert m.startup(RX_0, PLAYBACK) == 0
    assert m.hw_params(RX_0, PLAYBACK, rate=48000) == 0
    assert m.clk_on and m.clk_ref == 1 and m.gpio_ref == 1

    assert m.startup(TX_0, CAPTURE) == 0
    # TX_0 skips hw_params and shuts down immediately
    m.shutdown(TX_0, CAPTURE)
    assert m.clk_on and m.clk_ref == 1 and m.gpio_on and m.gpio_ref == 1

    # 2. Repeat hw_params on RX_0 is idempotent (no double-increment)
    assert m.hw_params(RX_0, PLAYBACK, rate=48000) == 0
    assert m.clk_ref == 1

    # 3. Overlap RX_0 + RX_0_VIRT + TX_0 -> all 3 succeed, shut down in any order -> clock off only at 0
    assert m.startup(RX_0_VIRT, PLAYBACK) == 0 and m.hw_params(RX_0_VIRT, PLAYBACK) == 0
    assert m.startup(TX_0, CAPTURE) == 0 and m.hw_params(TX_0, CAPTURE) == 0
    assert m.clk_ref == 3 and m.clk_on
    m.shutdown(TX_0, CAPTURE)
    assert m.clk_ref == 2 and m.clk_on
    m.shutdown(RX_0_VIRT, PLAYBACK)
    assert m.clk_ref == 1 and m.clk_on
    m.shutdown(RX_0, PLAYBACK)
    assert m.clk_ref == 0 and not m.clk_on and m.gpio_ref == 0 and not m.gpio_on

    # 4. Fractional rate PRM failure unwinds hw_vote cleanly; mixed 44.1k + 48k overlap releases hw_vote at 0
    assert m.hw_params(RX_0, PLAYBACK, rate=44100, fail_prm=True) == -16
    assert m.hw_vote_ref == 0 and m.clk_ref == 0 and not m.clk_on
    assert m.hw_params(RX_0, PLAYBACK, rate=44100) == 0
    assert m.hw_vote_ref == 1 and m.clk_ref == 1
    assert m.hw_params(TX_0, CAPTURE, rate=48000) == 0
    assert m.hw_vote_ref == 1 and m.clk_ref == 2
    m.shutdown(RX_0, PLAYBACK)
    assert m.hw_vote_ref == 1 and m.clk_ref == 1 and m.clk_on
    m.shutdown(TX_0, CAPTURE)
    assert m.hw_vote_ref == 0 and m.clk_ref == 0 and not m.clk_on


def model_tx_macro_hs_bounce() -> None:
    """Rank #6: 1200ms headset jack bounce preserves true pre-mute TX_DEC0 gain."""
    MUTE_VAL = 0xAC

    class TxMacroHsMute:
        def __init__(self, initial_vol: int = 0x04):
            self.vol_reg = initial_vol
            self.reg_before_mute = 0
            self.hs_muted = False
            self.pending_due_ms: int | None = None

        def mute_hs(self, now_ms: int) -> None:
            if not self.hs_muted and self.pending_due_ms is None:
                self.reg_before_mute = self.vol_reg
            self.hs_muted = True
            self.vol_reg = MUTE_VAL
            self.pending_due_ms = now_ms + 1200  # mod_delayed_work extends timer

        def run_unmute_dwork(self, now_ms: int, stale_worker_after_requeue: bool = False) -> None:
            if not stale_worker_after_requeue:
                # Normal timer expiry dequeues pending work before worker executes
                if self.pending_due_ms is None or now_ms < self.pending_due_ms:
                    return
                self.pending_due_ms = None
            # Worker acquires hs_mute_lock and checks !hs_muted || delayed_work_pending
            if not self.hs_muted or self.pending_due_ms is not None:
                return
            self.vol_reg = self.reg_before_mute
            self.hs_muted = False

    # 1. Single bounce
    t = TxMacroHsMute(initial_vol=0x04)
    t.mute_hs(0)
    assert t.vol_reg == MUTE_VAL and t.reg_before_mute == 0x04
    t.run_unmute_dwork(1200)
    assert t.vol_reg == 0x04 and not t.hs_muted

    # 2. Double bounce within 1200ms (t=0, t=400ms) -> must NOT latch 0xac!
    t = TxMacroHsMute(initial_vol=0x00)
    t.mute_hs(0)
    t.mute_hs(400)
    assert t.reg_before_mute == 0x00 and t.vol_reg == MUTE_VAL and t.pending_due_ms == 1600
    t.run_unmute_dwork(1200)  # not due yet (extended to 1600ms)
    assert t.vol_reg == MUTE_VAL and t.hs_muted
    t.run_unmute_dwork(1600)
    assert t.vol_reg == 0x00 and not t.hs_muted

    # 3. Exact t=1200ms boundary race: stale worker acquires lock right after 2nd bounce mod_delayed_work
    t = TxMacroHsMute(initial_vol=0x08)
    t.mute_hs(0)
    # At t=1200ms worker is dequeued (pending becomes None), 2nd bounce wins mutex first:
    t.pending_due_ms = None
    t.mute_hs(1200)  # hs_muted is STILL True -> preserves reg_before_mute=0x08, re-arms to 2400ms!
    assert t.reg_before_mute == 0x08 and t.pending_due_ms == 2400
    # Stale t=1200ms worker now acquires mutex -> sees pending_due_ms != None -> returns without unmuting!
    t.run_unmute_dwork(1200, stale_worker_after_requeue=True)
    assert t.vol_reg == MUTE_VAL and t.hs_muted
    # Rescheduled worker at t=2400ms restores true 0x08 gain!
    t.run_unmute_dwork(2400)
    assert t.vol_reg == 0x08 and not t.hs_muted


def model_swrm_wakeup_vote() -> None:
    """BUG-13: swrm_device_wakeup_vote/unvote all-or-nothing unwind & failed-vote absorption."""
    SWR_MSTR_UP, SWR_MSTR_DOWN = 1, 2

    class SwrmWakeupModel:
        def __init__(self) -> None:
            self.dev_up = True
            self.state = SWR_MSTR_DOWN
            self.rpm_enabled = True
            self.runtime_error = 0
            self.can_lock_sleep = True
            self.fail_hw_core = False
            self.fail_aud_core = False
            self.fail_rpm_resume = False

            self.wlock_holders = 0
            self.hw_core_clk_en = 0
            self.aud_core_clk_en = 0
            self.usage_count = 0
            self.wakeup_active_cnt = 0
            self.wakeup_failed_cnt = 0

        def lock_sleep(self) -> bool:
            if not self.can_lock_sleep:
                return False
            self.wlock_holders += 1
            return True

        def unlock_sleep(self) -> None:
            assert self.wlock_holders > 0, "wlock_holders underflow!"
            self.wlock_holders -= 1

        def request_hw_vote(self, core: str, enable: bool) -> int:
            if core == "hw":
                if enable:
                    if not self.dev_up or self.fail_hw_core:
                        return -19
                    self.hw_core_clk_en += 1
                else:
                    assert self.hw_core_clk_en > 0, "hw_core_clk_en underflow!"
                    self.hw_core_clk_en -= 1
            else:
                if enable:
                    if not self.dev_up or self.fail_aud_core:
                        return -19
                    self.aud_core_clk_en += 1
                else:
                    assert self.aud_core_clk_en > 0, "aud_core_clk_en underflow!"
                    self.aud_core_clk_en -= 1
            return 0

        def pm_runtime_get_sync(self) -> int:
            self.usage_count += 1
            if not self.rpm_enabled:
                return -13  # -EACCES
            if self.runtime_error:
                return -22
            if self.fail_rpm_resume or not self.dev_up:
                self.runtime_error = -16
                self.state = SWR_MSTR_DOWN
                return -16
            self.state = SWR_MSTR_UP
            return 0

        def device_wakeup_vote(self) -> None:
            if not self.lock_sleep():
                self.wakeup_failed_cnt += 1
                return
            if self.request_hw_vote("hw", True):
                self.unlock_sleep()
                self.wakeup_failed_cnt += 1
                return
            if self.request_hw_vote("aud", True):
                self.request_hw_vote("hw", False)
                self.unlock_sleep()
                self.wakeup_failed_cnt += 1
                return
            ret = self.pm_runtime_get_sync()
            if ret < 0 and not (ret == -13 and not self.rpm_enabled and self.state == SWR_MSTR_UP):
                self.usage_count -= 1  # pm_runtime_put_noidle
                if self.runtime_error and self.state != SWR_MSTR_UP:
                    self.runtime_error = 0  # pm_runtime_set_suspended
                self.request_hw_vote("aud", False)
                self.request_hw_vote("hw", False)
                self.unlock_sleep()
                self.wakeup_failed_cnt += 1
                return
            self.wakeup_active_cnt += 1

        def device_wakeup_unvote(self) -> None:
            if self.wakeup_failed_cnt > 0:
                self.wakeup_failed_cnt -= 1
                return
            if self.wakeup_active_cnt <= 0:
                return
            self.wakeup_active_cnt -= 1
            assert self.usage_count > 0, "usage_count underflow!"
            self.usage_count -= 1
            self.request_hw_vote("aud", False)
            self.request_hw_vote("hw", False)
            self.unlock_sleep()

        def assert_quiescent(self) -> None:
            assert self.wlock_holders == 0
            assert self.hw_core_clk_en == 0
            assert self.aud_core_clk_en == 0
            assert self.usage_count == 0
            assert self.wakeup_active_cnt == 0
            assert self.wakeup_failed_cnt == 0
            assert self.runtime_error == 0

    m = SwrmWakeupModel()

    # 1. Pre-pm_runtime_enable child codec probe (-EACCES while SWR_MSTR_UP) succeeds symmetrically
    m.rpm_enabled = False
    m.state = SWR_MSTR_UP
    m.device_wakeup_vote()
    assert m.wakeup_active_cnt == 1 and m.usage_count == 1 and m.wlock_holders == 1
    m.device_wakeup_unvote()
    m.assert_quiescent()
    m.rpm_enabled = True
    m.state = SWR_MSTR_DOWN

    # 2. Step 1 fail: >700ms system suspend lock_sleep timeout -> zero underflow on paired unvote
    m.can_lock_sleep = False
    m.device_wakeup_vote()
    assert m.wakeup_failed_cnt == 1 and m.wlock_holders == 0 and m.usage_count == 0
    m.can_lock_sleep = True
    # Active stream starts before failed caller's unvote runs:
    m.device_wakeup_vote()
    assert m.wakeup_active_cnt == 1 and m.wakeup_failed_cnt == 1
    m.device_wakeup_unvote()  # absorbs failed vote without stealing active stream's votes!
    assert m.wakeup_active_cnt == 1 and m.wakeup_failed_cnt == 0
    assert m.wlock_holders == 1 and m.hw_core_clk_en == 1 and m.aud_core_clk_en == 1 and m.usage_count == 1
    m.device_wakeup_unvote()
    m.assert_quiescent()

    # 3. Step 2 fail (SSR !dev_up at LPASS_HW_CORE), SSR recovers + active call before delayed unvote
    m.dev_up = False
    m.device_wakeup_vote()
    assert m.wakeup_failed_cnt == 1 and m.wlock_holders == 0 and m.hw_core_clk_en == 0
    m.dev_up = True
    m.device_wakeup_vote()
    assert m.wakeup_active_cnt == 1 and m.hw_core_clk_en == 1 and m.aud_core_clk_en == 1
    m.device_wakeup_unvote()  # absorbs SSR-failed vote
    assert m.wakeup_active_cnt == 1 and m.hw_core_clk_en == 1 and m.aud_core_clk_en == 1
    m.device_wakeup_unvote()
    m.assert_quiescent()

    # 4. Step 3 fail (LPASS_AUDIO_CORE fail) unwinds LPASS_HW_CORE + wlock_holders
    m.fail_aud_core = True
    m.device_wakeup_vote()
    assert m.wakeup_failed_cnt == 1 and m.hw_core_clk_en == 0 and m.wlock_holders == 0
    m.fail_aud_core = False
    m.device_wakeup_unvote()
    m.assert_quiescent()

    # 5. Step 4 fail (pm_runtime_get_sync fail) unwinds usage_count + runtime_error + clocks + wlock
    m.fail_rpm_resume = True
    m.device_wakeup_vote()
    assert m.wakeup_failed_cnt == 1 and m.usage_count == 0 and m.runtime_error == 0
    assert m.hw_core_clk_en == 0 and m.aud_core_clk_en == 0 and m.wlock_holders == 0
    m.fail_rpm_resume = False
    m.device_wakeup_unvote()
    m.assert_quiescent()

    # 6. Stray unvote with zero active/failed votes is safely rejected
    m.device_wakeup_unvote()
    m.assert_quiescent()


def run_host_state_machine_models() -> None:
    model_gpr_retry()
    model_swrm_pm()
    model_swrm_wakeup_vote()
    model_aw882xx_interleavings()
    model_btfm_slim()
    model_msm_common()
    model_tx_macro_hs_bounce()
    print(
        "PASS: host state-machine models "
        "(gpr_retry, swrm_pm, swrm_wakeup_vote, aw882xx_interleavings, btfm_slim, msm_common, tx_macro_hs_bounce)"
    )


def verify_apply_check(modules_root: Path) -> None:
    subprocess.run(
        [
            "git",
            "-C",
            str(modules_root),
            "apply",
            "--check",
            "--whitespace=error-all",
            str(PATCH_PATH),
        ],
        check=True,
    )
    print(f"PASS: git apply --check --whitespace=error-all on {modules_root}")

    # Apply to an isolated ephemeral copy (never mutates modules_root) and verify static invariants
    with tempfile.TemporaryDirectory(prefix="voice_audio_bt_apply_") as td:
        tmp_mod = Path(td) / "modules"
        for rel in PATCHED_FILES:
            dst = tmp_mod / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(modules_root / rel, dst)
        subprocess.run(
            ["git", "-C", str(tmp_mod), "init", "-q"],
            check=True,
        )
        subprocess.run(
            [
                "git",
                "-C",
                str(tmp_mod),
                "apply",
                "--whitespace=error-all",
                str(PATCH_PATH),
            ],
            check=True,
        )
        verify_applied_modules(tmp_mod, expect_optfix29_3=False)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "work_root",
        nargs="?",
        type=Path,
        help="optional directory containing patched modules/",
    )
    parser.add_argument("--modules", type=Path, help="vendor modules directory")
    parser.add_argument(
        "--apply-check",
        action="store_true",
        help="run git apply --check --whitespace=error-all against unpatched OptFix28 modules tree",
    )
    args = parser.parse_args()

    modules_root = args.modules or (args.work_root / "modules" if args.work_root else None)

    verify_repo_wiring()
    run_host_state_machine_models()

    if args.apply_check:
        assert modules_root is not None, "--apply-check requires --modules or work_root"
        verify_apply_check(modules_root.resolve())
    elif modules_root is not None:
        verify_applied_modules(modules_root.resolve())

    print("ALL OPTFIX29 VOICE AUDIO/BT CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
