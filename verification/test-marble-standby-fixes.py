#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Static, patch-contract, and host C verification for Marble standby fixes:
- patches/kernel/marble-standby-ufs-stats-mld.patch:
  1. drivers/ufs/host/ufs-qcom.c: enable UFSHCD_CAP_RPM_AUTOSUSPEND and default
     rpm_autosuspend_delay = UFS_QCOM_AUTO_SUSPEND_DELAY when !host->disable_lpm.
  2. drivers/soc/qcom/qcom_cpuss_sleep_stats.c: validate DT/SCM access before
     creating debugfs, return -ENODEV quietly when TZ denies SCM IO reads,
     guard smp_call_function_single failures, and remove debugfs on error.
  3. drivers/soc/qcom/qcom_stats.c: trigger QMP DDR freqsync in ddr_stats_show()
     under sleep_stats_mutex, initialize drv/qmp before exposing debugfs, and
     release qmp handle on error/remove.
  4. net/ipv6/mcast.c: mark multicast groups MAF_NOREPORT and skip unsolicited
     MLDv2 reports/work on non-multicast ARPHRD_RAWIP cellular links (rmnet_data*).
- patches/drivers/marble-ipa-pm-client-resolve.patch:
  5. qcom/opensource/dataipa/.../ipa_pm.c: resolve active pipe client via
     ipa3_get_client_mapping() with ep[].valid and bounds checks before falling
     back to static ipa3_get_client_by_pipe().
"""
from __future__ import annotations

import subprocess
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
KERNEL_PATCH = REPO / "patches/kernel/marble-standby-ufs-stats-mld.patch"
DRIVER_PATCH = REPO / "patches/drivers/marble-ipa-pm-client-resolve.patch"
SOURCES_SH = REPO / "ci/marble-sources.sh"

EXPECTED_KERNEL_FILES = [
    "drivers/soc/qcom/qcom_cpuss_sleep_stats.c",
    "drivers/soc/qcom/qcom_stats.c",
    "drivers/ufs/host/ufs-qcom.c",
    "net/ipv6/mcast.c",
]
EXPECTED_DRIVER_FILES = [
    "qcom/opensource/dataipa/drivers/platform/msm/ipa/ipa_v3/ipa_pm.c",
]

HOST_C_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* 1. UFS RPM autosuspend capability and delay model */
#define UFSHCD_CAP_CLK_GATING            (1u << 0)
#define UFSHCD_CAP_RPM_AUTOSUSPEND       (1u << 6)
#define UFS_QCOM_AUTO_SUSPEND_DELAY      3000

struct mock_shost {
    int rpm_autosuspend_delay;
};

struct mock_hba {
    uint32_t caps;
    struct mock_shost *host;
    bool disable_lpm;
};

static void model_ufs_set_caps(struct mock_hba *hba)
{
    if (!hba->disable_lpm) {
        hba->caps |= UFSHCD_CAP_CLK_GATING | UFSHCD_CAP_RPM_AUTOSUSPEND;
        if (hba->host && hba->host->rpm_autosuspend_delay == 0)
            hba->host->rpm_autosuspend_delay = UFS_QCOM_AUTO_SUSPEND_DELAY;
    }
}

/* 2. qcom_cpuss_sleep_stats probe + debugfs lifecycle model */
#define ENODEV_VAL 19
#define EINVAL_VAL 22

struct mock_cpuss_env {
    int scm_probe_rc;
    int scm_detail_rc;
    int debugfs_created;
    int debugfs_removed;
};

static int model_cpuss_probe(struct mock_cpuss_env *env)
{
    if (env->scm_probe_rc != 0)
        return -ENODEV_VAL;
    env->debugfs_created++;
    if (env->scm_detail_rc != 0) {
        env->debugfs_removed++;
        return -EINVAL_VAL;
    }
    return 0;
}

/* 3. qcom_stats ddr_stats_show freqsync model */
struct mock_ddr_env {
    bool ddr_freq_update;
    bool read_ddr_votes;
    bool has_qmp;
    int freqsync_calls;
    int count_after_sync;
    int count_now;
};

static int model_ddr_stats_show(struct mock_ddr_env *env)
{
    if (env->ddr_freq_update && env->read_ddr_votes && env->has_qmp) {
        env->freqsync_calls++;
        env->count_now = env->count_after_sync;
    }
    return env->count_now > 0 ? 0 : -1;
}

/* 4. IPv6 MLDv2 ARPHRD_RAWIP non-multicast filter model */
#define ARPHRD_ETHER 1
#define ARPHRD_RAWIP 519
#define IFF_MULTICAST (1u << 12)
#define MAF_NOREPORT  (1u << 3)

static bool model_rawip_noreport(uint16_t dev_type, uint32_t dev_flags)
{
    return dev_type == ARPHRD_RAWIP && !(dev_flags & IFF_MULTICAST);
}

/* 5. dataipa ipa_pm_resolve_client_type model */
enum {
    IPA_CLIENT_TEST_CONS = 1,
    IPA_CLIENT_APPS_WAN_CONS = 10,
    IPA_CLIENT_APPS_WAN_LOW_LAT_CONS = 42,
    IPA_CLIENT_MAX = 64,
};

struct mock_ep {
    int valid;
    int client;
};

struct mock_ipa {
    uint32_t num_pipes;
    struct mock_ep ep[64];
    int static_table[64];
};

static int model_ipa_resolve(const struct mock_ipa *ctx, uint32_t pipe)
{
    if (ctx && pipe < ctx->num_pipes && ctx->ep[pipe].valid) {
        int type = ctx->ep[pipe].client;
        if (type >= 0 && type < IPA_CLIENT_MAX)
            return type;
    }
    return pipe < 64 ? ctx->static_table[pipe] : IPA_CLIENT_MAX;
}

int main(void)
{
    /* 1. UFS */
    struct mock_shost sh = { .rpm_autosuspend_delay = 0 };
    struct mock_hba hba = { .caps = 0, .host = &sh, .disable_lpm = false };
    model_ufs_set_caps(&hba);
    assert((hba.caps & UFSHCD_CAP_RPM_AUTOSUSPEND) != 0);
    assert(sh.rpm_autosuspend_delay == 3000);

    struct mock_shost sh_pre = { .rpm_autosuspend_delay = 100 };
    struct mock_hba hba_pre = { .caps = 0, .host = &sh_pre, .disable_lpm = false };
    model_ufs_set_caps(&hba_pre);
    assert(sh_pre.rpm_autosuspend_delay == 100);

    struct mock_shost sh_off = { .rpm_autosuspend_delay = 0 };
    struct mock_hba hba_off = { .caps = 0, .host = &sh_off, .disable_lpm = true };
    model_ufs_set_caps(&hba_off);
    assert((hba_off.caps & UFSHCD_CAP_RPM_AUTOSUSPEND) == 0);
    assert(sh_off.rpm_autosuspend_delay == 0);

    /* 2. CPUSS sleep stats */
    struct mock_cpuss_env tz_denied = { .scm_probe_rc = -1, .scm_detail_rc = 0 };
    assert(model_cpuss_probe(&tz_denied) == -ENODEV_VAL);
    assert(tz_denied.debugfs_created == 0 && tz_denied.debugfs_removed == 0);

    struct mock_cpuss_env late_fail = { .scm_probe_rc = 0, .scm_detail_rc = -1 };
    assert(model_cpuss_probe(&late_fail) == -EINVAL_VAL);
    assert(late_fail.debugfs_created == 1 && late_fail.debugfs_removed == 1);

    struct mock_cpuss_env ok = { .scm_probe_rc = 0, .scm_detail_rc = 0 };
    assert(model_cpuss_probe(&ok) == 0);
    assert(ok.debugfs_created == 1 && ok.debugfs_removed == 0);

    /* 3. qcom_stats DDR */
    struct mock_ddr_env ddr = {
        .ddr_freq_update = true,
        .read_ddr_votes = true,
        .has_qmp = true,
        .count_after_sync = 1,
        .count_now = 0,
    };
    assert(model_ddr_stats_show(&ddr) == 0);
    assert(ddr.freqsync_calls == 1);

    /* 4. IPv6 MLDv2 filter */
    assert(model_rawip_noreport(ARPHRD_RAWIP, 0x1u) == true);
    assert(model_rawip_noreport(ARPHRD_RAWIP, 0x1u | IFF_MULTICAST) == false);
    assert(model_rawip_noreport(ARPHRD_ETHER, 0x1u | IFF_MULTICAST) == false);
    assert(model_rawip_noreport(ARPHRD_ETHER, 0x1u) == false);

    /* 5. dataipa IPA_5_1 shared pipe 32 resolution */
    struct mock_ipa ipa;
    memset(&ipa, 0, sizeof(ipa));
    ipa.num_pipes = 40;
    ipa.static_table[32] = IPA_CLIENT_TEST_CONS;
    ipa.static_table[15] = IPA_CLIENT_APPS_WAN_CONS;
    ipa.ep[32].valid = 1;
    ipa.ep[32].client = IPA_CLIENT_APPS_WAN_LOW_LAT_CONS;
    assert(model_ipa_resolve(&ipa, 32) == IPA_CLIENT_APPS_WAN_LOW_LAT_CONS);
    /* Invalid/unconnected ep falls back to static table */
    assert(model_ipa_resolve(&ipa, 15) == IPA_CLIENT_APPS_WAN_CONS);
    /* Out-of-bounds pipe degrades cleanly to IPA_CLIENT_MAX */
    assert(model_ipa_resolve(&ipa, 99) == IPA_CLIENT_MAX);

    puts("test-marble-standby-fixes host C checks: PASS");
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
    dp_text = DRIVER_PATCH.read_text(encoding="utf-8")
    sh_text = SOURCES_SH.read_text(encoding="utf-8")

    assert parse_diff_files(kp_text) == EXPECTED_KERNEL_FILES, parse_diff_files(kp_text)
    assert parse_diff_files(dp_text) == EXPECTED_DRIVER_FILES, parse_diff_files(dp_text)
    check_no_trailing_ws(KERNEL_PATCH)
    check_no_trailing_ws(DRIVER_PATCH)

    assert 'git -C src apply "$repo/patches/kernel/marble-standby-ufs-stats-mld.patch"' in sh_text
    assert 'git -C modules apply "$repo/patches/drivers/marble-ipa-pm-client-resolve.patch"' in sh_text
    assert "UFSHCD_CAP_RPM_AUTOSUSPEND" in kp_text
    assert "UFS_QCOM_AUTO_SUSPEND_DELAY" in kp_text
    assert "qcom_scm_io_readl(probe_addr, &probe_val)" in kp_text
    assert "debugfs_remove_recursive(root_dir);" in kp_text
    assert "qcom_stats_ddr_freqsync_msg();" in kp_text
    assert "qmp_put(drv->qmp);" in kp_text
    assert "ARPHRD_RAWIP" in kp_text and "MAF_NOREPORT" in kp_text
    assert "ipa_pm_resolve_client_type(" in dp_text
    assert "ipa3_get_client_mapping(pipe)" in dp_text
    assert '"Invalid Client"' in dp_text

    subprocess.run(["bash", "-n", str(SOURCES_SH)], check=True)

    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(HOST_C_TEST, encoding="utf-8")
        subprocess.run(["cc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

    print("test-marble-standby-fixes: ALL PASS")


if __name__ == "__main__":
    main()
