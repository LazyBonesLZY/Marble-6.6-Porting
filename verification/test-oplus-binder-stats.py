#!/usr/bin/env python3
"""Verify Marble Linux 6.6 port of OnePlusOSS /dev/binder_stats in oplus_bsp_midas."""

from pathlib import Path
import re
import sys


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} REPO_OR_SRC_ROOT", file=sys.stderr)
        return 2

    root = Path(sys.argv[1])
    candidates = [
        root / "kernel-overlay/kernel/sched/oplus_cpu",
        root / "kernel/sched/oplus_cpu",
    ]
    midas_dir = next((p for p in candidates if (p / "midas_binder_stats.c").is_file()), None)
    assert midas_dir is not None, f"midas_binder_stats.c not found under {root}"

    bs_c = (midas_dir / "midas_binder_stats.c").read_text(encoding="utf-8")
    main_c = (midas_dir / "oplus_bsp_midas_main.c").read_text(encoding="utf-8")
    hdr_h = (midas_dir / "midas_internal.h").read_text(encoding="utf-8")
    mk = (midas_dir / "Makefile").read_text(encoding="utf-8")

    # 1. Exact OnePlusOSS ioctl ABI constants
    expected_cmds = {
        "BINDER_STATS_CTL_VERSION_CODE": "1",
        "BINDER_STATS_CTL_GET_VERSION": "100",
        "BINDER_STATS_CTL_ENABLE": "101",
        "BINDER_STATS_CTL_UPDATE": "102",
        "BINDER_STATS_CTL_CFG_CLEAR": "110",
        "BINDER_STATS_CTL_CFG_MAX_ITEM": "111",
        "BINDER_STATS_CTL_CFG_SVR_FILTER_NAME": "112",
        "BINDER_STATS_CTL_CFG_SVR_FILTER_PROC_COMM": "113",
        "BINDER_STATS_CTL_CFG_SVR_FILTER_UID": "114",
        "BINDER_STATS_CTL_CFG_ENABLE_BINDER_COMM": "115",
        "BINDER_STATS_CTL_SRVMGR_INT": "120",
        "BINDER_STATS_CTL_SRVMGR_SET_HANDLE_NAME": "121",
        "OPLUS_MAX_SERVICE_NAME_LEN": "32",
    }
    for name, val in expected_cmds.items():
        assert re.search(rf"#define\s+{name}\s+{val}\b", bs_c), f"missing {name}={val}"

    # 2. Linux 6.6 APIs and tracehook signatures
    assert 'class_create("binder_stats_class")' in bs_c, "must use Linux 6.6 1-arg class_create"
    assert "class_create(THIS_MODULE" not in bs_c, "legacy 2-arg class_create found"
    assert "struct binder_transaction *t," in bs_c, (
        "android_vh_binder_proc_transaction callback must take struct binder_transaction *"
    )
    for hook in (
        "android_vh_binder_proc_transaction",
        "android_vh_binder_new_ref",
        "android_vh_binder_del_ref",
    ):
        assert f"register_trace_{hook}(" in bs_c, f"missing register_trace_{hook}"
        assert f"unregister_trace_{hook}(" in bs_c, f"missing unregister_trace_{hook}"
    assert "tracepoint_synchronize_unregister();" in bs_c, (
        "exit must wait for in-flight tracepoint callbacks before freeing handles"
    )

    # 3. Safety fixes over raw upstream
    assert "atomic_read(&g_binder_stats_driver.active_users)" in bs_c, (
        "hot path must fast-return when no stats consumer is active"
    )
    assert "in_debug_id_hash" in bs_c, "must track debug_id hash membership before hash_del"
    assert "user_mmap_count" in bs_c, "must refcount VMAs across fork/mremap/close"
    assert ".open = binder_stats_mmap_open" in bs_c, "vm_ops must implement .open for fork/mremap"
    assert "cpufreq_times.h" not in bs_c, "unused cpufreq_times.h include must be omitted"
    assert "strncpy(" not in bs_c, "use strscpy instead of strncpy"

    # 4. Wired into oplus_bsp_midas
    assert "midas_binder_stats.o" in mk, "midas_binder_stats.o missing from Makefile"
    assert "int binder_stats_dev_init(void);" in hdr_h, "missing init decl in midas_internal.h"
    assert "void binder_stats_dev_exit(void);" in hdr_h, "missing exit decl in midas_internal.h"
    assert "binder_stats_dev_init();" in main_c, "midas_init must call binder_stats_dev_init()"
    assert "binder_stats_dev_exit();" in main_c, "midas_cleanup must call binder_stats_dev_exit()"

    print("PASS: OPlus /dev/binder_stats Linux 6.6 port checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
