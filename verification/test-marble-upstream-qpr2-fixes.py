#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, and host C verification for Marble upstream QPR2 sync fixes:
- patches/kernel/marble-upstream-mtdoops-memremap.patch:
  1. drivers/mtd/mtdoops.c: map no-map ramoops pmsg region with memremap(MEMREMAP_WC)
     and unmap on module exit instead of phys_to_virt().
- patches/drivers/marble-upstream-qpr2-module-fixes.patch:
  2. audio-kernel lpass-cdc-{tx,va}-macro.c: count TX decoders only when bit changes.
  3. audio-kernel msm_common.c: validate sscanf("%u %u") == 2 and pcm_id >= num_aud_devs.
  4. bt-kernel btpower.c: copy 32-entry 5.10 legacy power_src layout (128 B) instead of
     overrunning BT HAL stack buffer with 432 B 6.6 struct.
  5. touch-drivers goodix_brl_spi.c: pre-allocate separate 256 B DMA-safe TX/RX SPI
     buffers under spi_lock with dynamic fallback for larger transfers.
  6. video-driver: expose SIGNAL_COLOR_INFO on waipio/tofino, send HFI_LEVEL_NONE when
     client omits level on platforms without adjust callback, use is_in_range().
  7. wlan qca-wifi-host-cmn: acquire hif_pm_runtime_get_sync() in dp_request_rx_hw_stats()
     and recover lost REO command statuses on ring wrap via dp_reo_cmd_dequeue().
"""
from __future__ import annotations

import subprocess
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
KERNEL_PATCH = REPO / "patches/kernel/marble-upstream-mtdoops-memremap.patch"
KERNEL_BUGFIX_PATCH = REPO / "patches/kernel/marble-upstream-qpr2-kernel-bugfixes.patch"
DRIVER_PATCH = REPO / "patches/drivers/marble-upstream-qpr2-module-fixes.patch"
DRIVER_BUGFIX_PATCH = REPO / "patches/drivers/marble-upstream-qpr2-driver-bugfixes.patch"
SOURCES_SH = REPO / "ci/marble-sources.sh"

EXPECTED_KERNEL_FILES = [
    "drivers/mtd/mtdoops.c",
]
EXPECTED_KERNEL_BUGFIX_FILES = [
    "drivers/input/misc/qcom-hv-haptics.c",
    "drivers/mtd/mtdoops.c",
    "kernel/sched/rt.c",
    "kernel/sched/walt/mvp_locking.c",
]
EXPECTED_DRIVER_FILES = [
    "qcom/opensource/audio-kernel/asoc/codecs/lpass-cdc/lpass-cdc-tx-macro.c",
    "qcom/opensource/audio-kernel/asoc/codecs/lpass-cdc/lpass-cdc-va-macro.c",
    "qcom/opensource/audio-kernel/asoc/msm_common.c",
    "qcom/opensource/bt-kernel/pwr/btpower.c",
    "qcom/opensource/touch-drivers/goodix_berlin_driver/goodix_brl_spi.c",
    "qcom/opensource/video-driver/driver/platform/waipio/src/msm_vidc_waipio.c",
    "qcom/opensource/video-driver/driver/vidc/src/msm_vidc_control.c",
    "qcom/opensource/video-driver/driver/vidc/src/msm_vidc_driver.c",
    "qcom/opensource/wlan/qca-wifi-host-cmn/dp/wifi3.0/dp_main.c",
    "qcom/opensource/wlan/qca-wifi-host-cmn/dp/wifi3.0/dp_reo.c",
    "qcom/opensource/wlan/qca-wifi-host-cmn/dp/wifi3.0/dp_types.h",
]
EXPECTED_DRIVER_BUGFIX_FILES = [
    "qcom/opensource/audio-kernel/asoc/codecs/lpass-cdc/lpass-cdc-tx-macro.c",
    "qcom/opensource/display-drivers/msm/dsi/dsi_display.c",
    "qcom/opensource/touch-drivers/goodix_berlin_driver/goodix_brl_hw.c",
    "qcom/opensource/touch-drivers/goodix_berlin_driver/goodix_ts_core.c",
]

HOST_C_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* 1. btpower 5.10 32-entry legacy packing model */
#define PWR_SRC_NOT_AVAILABLE (-2)
#define BT_VDD_ANT_LDO 14
#define BT_VDD_WLAN_AON_LDO 15
#define BT_VDD_ANT_LDO_CURRENT 32
#define BT_VDD_WLAN_AON_LDO_CURRENT 33
#define BT_POWER_SRC_SIZE 36

static void pack_bt_legacy(const int bt_state[BT_POWER_SRC_SIZE],
                           const int plat_state[BT_POWER_SRC_SIZE],
                           int legacy[32])
{
    int itr, j = 0;
    for (itr = 0; itr < BT_POWER_SRC_SIZE; itr++) {
        if (itr == BT_VDD_ANT_LDO || itr == BT_VDD_WLAN_AON_LDO ||
            itr == BT_VDD_ANT_LDO_CURRENT || itr == BT_VDD_WLAN_AON_LDO_CURRENT)
            continue;
        legacy[j++] = plat_state[itr] != PWR_SRC_NOT_AVAILABLE ?
            plat_state[itr] : bt_state[itr];
    }
    assert(j == 32);
}

/* 2. lpass-cdc idempotent TX/VA channel count model */
static void mixer_put(uint64_t *mask, int *cnt, unsigned int dec_id, bool enable)
{
    uint64_t bit = 1ULL << dec_id;
    if (enable) {
        if (!(*mask & bit)) {
            *mask |= bit;
            (*cnt)++;
        }
    } else {
        if (*mask & bit) {
            *mask &= ~bit;
            (*cnt)--;
        }
    }
}

/* 3. msm_common aud_dev/state parse & bounds model */
static int aud_dev_validate(const char *buf, uint32_t num_aud_devs,
                            uint32_t *out_pcm, uint32_t *out_state)
{
    uint32_t pcm_id = 0xdeadbeefu, state = 0xdeadbeefu;
    if (sscanf(buf, "%u %u", &pcm_id, &state) != 2)
        return -1;
    if (pcm_id >= num_aud_devs)
        return -2;
    *out_pcm = pcm_id;
    *out_state = state;
    return 0;
}

/* 4. video-driver is_in_range vs broken in_range + HFI_LEVEL_NONE fallback */
static bool is_in_range_u32(uint32_t val, uint32_t min, uint32_t max)
{
    return min <= val && val <= max;
}

#define CAP_FLAG_CLIENT_SET (1u << 0)
#define HFI_LEVEL_NONE 0x7FFFFFFFu
static uint32_t resolve_vidc_level(uint32_t val, uint32_t flags, bool has_adjust)
{
    if (!(flags & CAP_FLAG_CLIENT_SET) && !has_adjust)
        return HFI_LEVEL_NONE;
    return val;
}

/* 5. WLAN dp_reo_cmd_dequeue lost-status recovery model */
#define DP_REO_CMD_LOST_MS 2000UL
struct mock_reo_cmd {
    int cmd;
    unsigned long post_ts;
    bool active;
};

static int dequeue_reo_cmd(struct mock_reo_cmd *q, int n, int num,
                           unsigned long now, bool *lost)
{
    int found = -1;
    *lost = false;
    for (int i = 0; i < n; i++) {
        if (!q[i].active || q[i].cmd != num)
            continue;
        if (found >= 0) {
            *lost = (now - q[found].post_ts) > DP_REO_CMD_LOST_MS;
            break;
        }
        found = i;
    }
    if (found >= 0)
        q[found].active = false;
    return found;
}

/* 6. Goodix SPI prealloc buffer selection */
#define GOODIX_SPI_BUF_SIZE 256u
static bool goodix_use_prealloc(bool has_bufs, unsigned int prefix, unsigned int len)
{
    return has_bufs && len <= GOODIX_SPI_BUF_SIZE - prefix;
}

/* 7. mtdoops pmsg_size bounds check and WB/WC selection */
#define MOCK_MEMREMAP_WB 1
#define MOCK_MEMREMAP_WC 2
static bool mtdoops_can_map(unsigned long mem_size, unsigned long pmsg_size)
{
    return pmsg_size > 0 && pmsg_size <= mem_size;
}
static int mtdoops_memremap_flag(bool dt_nomap, bool ramoops_nomap)
{
    return (dt_nomap || ramoops_nomap) ? MOCK_MEMREMAP_WC : MOCK_MEMREMAP_WB;
}

/* 8. pull_rt_task asymmetric uclamp.min capacity guard */
static bool pull_rt_should_skip(bool asym, unsigned long uclamp_min,
                                unsigned long this_cap, unsigned long src_cap)
{
    bool fits = this_cap >= uclamp_min;
    return asym && !fits && this_cap < src_cap;
}

/* 9. mvp_locking NULL already_on_list guard */
static bool mvp_locking_allow(void *lock, void *waiter, void *list,
                              bool *already_on_list, void *wait_list, void *ww_ctx)
{
    if (!lock || !waiter || !list || !already_on_list || *already_on_list ||
        list != wait_list || ww_ctx != NULL)
        return false;
    return true;
}

/* 10. dsi_display_post_enable DPMS_OFF -> DPMS_ON state sync */
#define MOCK_DPMS_ON 0
#define MOCK_DPMS_LP1 1
#define MOCK_DPMS_OFF 5
static bool post_enable_should_notify_on(int panel_power_mode, bool has_conn, int conn_lp)
{
    return panel_power_mode == MOCK_DPMS_OFF && has_conn && conn_lp == MOCK_DPMS_ON;
}

int main(void)
{
    /* 1. btpower */
    int bt[BT_POWER_SRC_SIZE], plat[BT_POWER_SRC_SIZE], legacy[32];
    for (int i = 0; i < BT_POWER_SRC_SIZE; i++) {
        bt[i] = 100 + i;
        plat[i] = PWR_SRC_NOT_AVAILABLE;
    }
    plat[0] = 1; /* BT_RESET_GPIO lives in platform_state */
    plat[1] = 0; /* BT_SW_CTRL_GPIO */
    pack_bt_legacy(bt, plat, legacy);
    assert(legacy[0] == 1 && legacy[1] == 0);
    assert(legacy[13] == 113);
    assert(legacy[14] == 116); /* skips 14 (ANT) and 15 (WLAN_AON) */
    assert(legacy[29] == 131); /* BT_VDD_IPA_2p2_CURRENT */
    assert(legacy[30] == 134); /* skips 32/33, maps BT_VDD_SMPS */
    assert(legacy[31] == 135); /* BT_VDD_SMPS_CURRENT */

    /* 2. audio TX/VA count */
    uint64_t mask = 0;
    int cnt = 0;
    mixer_put(&mask, &cnt, 2, true);
    mixer_put(&mask, &cnt, 2, true); /* duplicate enable must not double count */
    assert(cnt == 1);
    mixer_put(&mask, &cnt, 2, false);
    mixer_put(&mask, &cnt, 2, false); /* PAL + MCS duplicate disable must not underflow */
    assert(cnt == 0);

    /* 3. msm_common */
    uint32_t pcm = 0, st = 0;
    assert(aud_dev_validate("bad", 16, &pcm, &st) == -1);
    assert(aud_dev_validate("16 1", 16, &pcm, &st) == -2); /* off-by-one rejected */
    assert(aud_dev_validate("15 1", 16, &pcm, &st) == 0 && pcm == 15 && st == 1);

    /* 4. video-driver */
    assert(is_in_range_u32(4096, 128, 4096) == true);
    assert(is_in_range_u32(4097, 128, 4096) == false); /* kernel in_range(4097,128,4096) falsely returned true! */
    assert(resolve_vidc_level(50, 0, false) == HFI_LEVEL_NONE);
    assert(resolve_vidc_level(50, CAP_FLAG_CLIENT_SET, false) == 50);
    assert(resolve_vidc_level(50, 0, true) == 50);

    /* 5. WLAN REO lost status recovery */
    struct mock_reo_cmd q[3] = {
        { .cmd = 7, .post_ts = 1000, .active = true },
        { .cmd = 8, .post_ts = 2500, .active = true },
        { .cmd = 7, .post_ts = 3500, .active = true },
    };
    bool lost = false;
    int idx = dequeue_reo_cmd(q, 3, 7, 3600, &lost);
    assert(idx == 0 && lost == true); /* stale entry flushed + lost triggers loop */
    idx = dequeue_reo_cmd(q, 3, 7, 3600, &lost);
    assert(idx == 2 && lost == false); /* fresh entry matched on second iteration */

    /* 6. Goodix SPI */
    assert(goodix_use_prealloc(true, 8, 64) == true);
    assert(goodix_use_prealloc(true, 8, 248) == true);
    assert(goodix_use_prealloc(true, 8, 249) == false);
    assert(goodix_use_prealloc(false, 8, 64) == false);

    /* 7. mtdoops */
    assert(mtdoops_can_map(0x100000, 0) == false);
    assert(mtdoops_can_map(0x100000, 0x200000) == false);
    assert(mtdoops_can_map(0x100000, 0x40000) == true);
    assert(mtdoops_memremap_flag(false, false) == MOCK_MEMREMAP_WB);
    assert(mtdoops_memremap_flag(false, true) == MOCK_MEMREMAP_WC);
    assert(mtdoops_memremap_flag(true, false) == MOCK_MEMREMAP_WC);

    /* 8. pull_rt_task uclamp fitness */
    assert(pull_rt_should_skip(true, 512, 320, 800) == true);   /* LITTLE must not pull Gold/Prime RT UI */
    assert(pull_rt_should_skip(true, 128, 320, 800) == false);  /* low-uclamp audio/touch IRQ fits LITTLE */
    assert(pull_rt_should_skip(true, 512, 800, 800) == false);  /* peer Gold core fits */
    assert(pull_rt_should_skip(true, 900, 800, 320) == false);  /* migrating UP from LITTLE to Gold allowed */

    /* 9. mvp_locking */
    int dummy = 0;
    bool on_list = false;
    assert(mvp_locking_allow(&dummy, &dummy, &dummy, NULL, &dummy, NULL) == false);
    assert(mvp_locking_allow(&dummy, &dummy, &dummy, &on_list, &dummy, NULL) == true);
    on_list = true;
    assert(mvp_locking_allow(&dummy, &dummy, &dummy, &on_list, &dummy, NULL) == false);
    on_list = false;
    assert(mvp_locking_allow(&dummy, &dummy, &dummy, &on_list, &dummy, &dummy) == false);

    /* 10. dsi_display_post_enable */
    assert(post_enable_should_notify_on(MOCK_DPMS_OFF, true, MOCK_DPMS_ON) == true);
    assert(post_enable_should_notify_on(MOCK_DPMS_OFF, true, MOCK_DPMS_LP1) == false);
    assert(post_enable_should_notify_on(MOCK_DPMS_ON, true, MOCK_DPMS_ON) == false);
    assert(post_enable_should_notify_on(MOCK_DPMS_OFF, false, MOCK_DPMS_ON) == false);

    puts("test-marble-upstream-qpr2-fixes host C checks: PASS");
    return 0;
}
"""


def parse_diff_files(patch_text: str) -> list[str]:
    files = []
    for line in patch_text.splitlines():
        if line.startswith("diff --git a/"):
            rest = line[len("diff --git a/") :]
            files.append(rest.split(" b/", 1)[0])
    return files


def check_no_trailing_ws(path: Path) -> None:
    for idx, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if line.startswith("+") and not line.startswith("+++") and line.rstrip(" \t") != line:
            raise AssertionError(f"{path}:{idx}: trailing whitespace in added line")


def main() -> None:
    kp_text = KERNEL_PATCH.read_text(encoding="utf-8")
    kbf_text = KERNEL_BUGFIX_PATCH.read_text(encoding="utf-8")
    dp_text = DRIVER_PATCH.read_text(encoding="utf-8")
    dbf_text = DRIVER_BUGFIX_PATCH.read_text(encoding="utf-8")
    sh_text = SOURCES_SH.read_text(encoding="utf-8")

    assert parse_diff_files(kp_text) == EXPECTED_KERNEL_FILES, parse_diff_files(kp_text)
    assert parse_diff_files(kbf_text) == EXPECTED_KERNEL_BUGFIX_FILES, parse_diff_files(kbf_text)
    assert parse_diff_files(dp_text) == EXPECTED_DRIVER_FILES, parse_diff_files(dp_text)
    assert parse_diff_files(dbf_text) == EXPECTED_DRIVER_BUGFIX_FILES, parse_diff_files(dbf_text)
    check_no_trailing_ws(KERNEL_PATCH)
    check_no_trailing_ws(KERNEL_BUGFIX_PATCH)
    check_no_trailing_ws(DRIVER_PATCH)
    check_no_trailing_ws(DRIVER_BUGFIX_PATCH)

    assert 'git -C src apply "$repo/patches/kernel/marble-upstream-mtdoops-memremap.patch"' in sh_text
    assert 'git -C src apply "$repo/patches/kernel/marble-upstream-qpr2-kernel-bugfixes.patch"' in sh_text
    assert 'git -C modules apply "$repo/patches/drivers/marble-upstream-qpr2-module-fixes.patch"' in sh_text
    assert 'git -C modules apply "$repo/patches/drivers/marble-upstream-qpr2-driver-bugfixes.patch"' in sh_text
    assert "memremap(pmsg_phys" in kp_text and "memunmap(cxt->pmsg_virt)" in kp_text
    assert "mtdoops_pmsg_is_nomap(" in kbf_text and "MEMREMAP_WC : MEMREMAP_WB" in kbf_text
    assert "!already_on_list || *already_on_list" in kbf_text
    assert "!rt_task_fits_capacity(p, this_cpu)" in kbf_text
    assert "-		input_set_capability(input_dev, EV_FF, FF_DAMPER);" in kbf_text
    assert "copy_power_srcs_legacy(" in dp_text
    assert "test_and_set_bit(dec_id" in dp_text and "test_and_clear_bit(dec_id" in dp_text
    assert 'sscanf(buf, "%u %u", &pcm_id, &state) != 2' in dp_text
    assert "HFI_LEVEL_NONE" in dp_text and "is_in_range(" in dp_text and "SIGNAL_COLOR_INFO" in dp_text
    assert "hif_pm_runtime_get_sync(soc->hif_handle" in dp_text
    assert "dp_reo_cmd_dequeue(" in dp_text and "DP_REO_CMD_LOST_MS" in dp_text
    assert "GOODIX_SPI_BUF_SIZE" in dp_text and "mutex_init(&bus->spi_lock)" in dp_text
    assert "cancel_delayed_work_sync(&tx_priv->tx_hs_unmute_dwork);" in dbf_text
    assert "INIT_DELAYED_WORK(&tx_priv->tx_hs_unmute_dwork," in dbf_text
    assert "sde_connector_get_lp(display->drm_conn) == SDE_MODE_DPMS_ON" in dbf_text
    assert "dsi_panel_mi_esd_irq_ctrl" not in dbf_text
    assert "struct goodix_ts_cmd cmd = { 0 };" in dbf_text
    assert "cancel_delayed_work(&core_data->gesture_work);" in dbf_text
    assert "case TOUCH_MODE_REPORT_RATE:" in dbf_text
    assert "+	xiaomi_touch_init(cd);" in dbf_text and "-	xiaomi_touch_init(core_data);" in dbf_text

    subprocess.run(["bash", "-n", str(SOURCES_SH)], check=True)

    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(HOST_C_TEST, encoding="utf-8")
        subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

    print("test-marble-upstream-qpr2-fixes: ALL PASS")


if __name__ == "__main__":
    main()
