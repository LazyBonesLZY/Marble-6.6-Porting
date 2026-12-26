"""Check the actual arm64 Image banner and all in-tree and external modules."""
from pathlib import Path
from hashlib import sha256
import fnmatch
import json
import os
import shutil
import struct
import subprocess

import sys
from marble_btf import module_btf_sha256, require_image_btf, require_rootless_btf_config
from marble_early import (
    EXTRA_SOFT_PRE,
    apply_soft_pre,
    compute_depmod,
    create_early_archive,
    merge_softdep_text,
    topological_load_order,
)
from marble_release import provenance, require_module_release
from marble_sign import check_signer, sign_all

repo = Path(__file__).resolve().parents[1]
root = Path(os.environ["RUNNER_TEMP"]) / "marble"
out = root / "out"
dest = root / "artifacts"
release = (out / "include/config/kernel.release").read_text().strip()
expected = provenance(root / "src", out, repo / "config/upstream-lock.json")["kernel_release"]
image = out / "arch/arm64/boot/Image"
if release != expected or f"Linux version {release} ".encode() not in image.read_bytes():
    raise ValueError(f"Image banner / kernel.release mismatch: {release}, expected {expected}")
if "CONFIG_FINGERPRINT_XIAOMI_FP=y" not in (out / ".config").read_text().splitlines():
    raise ValueError("ColorOS fingerdown driver missing from configuration")
if not any(m.removeprefix("kernel/") == "drivers/input/fingerprint/xiaomi_fingerprint.ko"
           for m in (out / "modules.builtin").read_text().splitlines()):
    raise ValueError("ColorOS fingerdown driver not built into Image")
if b"xiaomi-fingerprint\0" not in image.read_bytes() or b"fingerdown\0" not in image.read_bytes():
    raise ValueError("Fingerprint OF match or attribute name missing from Image")
variant = os.environ["VARIANT"]
if variant == "nova":
    if b"v3.0.0-5a3ec414@builtin-new" not in image.read_bytes():
        raise ValueError("Nova version missing")
    marker = json.loads((repo / "config/nova-lock.json").read_text())["nova"]["version_marker"]
    if marker.encode() not in image.read_bytes():
        raise ValueError("Nova version marker missing")
    # These must survive as real kernel symbols for the in-tree hooks and the
    # KernelPatch bridge. They are hidden from /proc/kallsyms by
    # CONFIG_KSU_SUSFS_HIDE_KSU_SUSFS_SYMBOLS, so only the ELF map can prove them.
    with (out / "System.map").open() as symbols:
        present = {fields[-1] for line in symbols if (fields := line.split())}
    wanted = {"ksu_init", "ksu_handle_setresuid", "susfs_init", "sukisu_kpm_bridge",
              "sukisu_compact_find_symbol", "__arm64_sys_truncate"}

    def has(name):
        # ThinLTO may internalize a global and append ".llvm.<hash>".
        return name in present or any(s.startswith(name + ".llvm.") for s in present)

    missing = sorted(name for name in wanted if not has(name))
    if missing:
        raise ValueError(f"Missing Nova symbols: {missing}")
else:
    if b"v3.0.0-5a3ec414@builtin-new" in image.read_bytes():
        raise ValueError("Unexpected Nova version in rootless Image")
    with (out / "System.map").open() as symbols:
        for line in symbols:
            if (fields := line.split()) and fields[-1].startswith(("ksu_", "kernelsu_", "susfs_", "sukisu_")):
                raise ValueError(f"Unexpected root symbol: {fields[-1]}")
if variant == "rootless":
    require_rootless_btf_config((out / ".config").read_text().splitlines())
    digest = require_image_btf(out / "vmlinux", image, out / "System.map")
    print(f"Image BTF matches vmlinux: {digest}")
if sys.argv[1:] == ["--cert-only"]:
    check_signer(out, image.read_bytes(), initial=True)
    sys.exit(0)
if sys.argv[1:]:
    raise SystemExit("Unexpected arguments")
dest.mkdir()
for f in (image, out / ".config", out / "Module.symvers", out / "System.map",
          out / "include/config/kernel.release", out / "kernel-build-identity.json"):
    if not f.stat().st_size:
        raise ValueError(f"Empty {f}")
    shutil.copyfile(f, dest / f.name)

layout = json.loads((repo / "config/module-layout-reference.json").read_text())
required = {Path(r["path"]).name for entries in layout.values() for r in entries
            if r["path"].endswith(".ko") and r.get("payload_sha256")}
if len(required) != 441:
    raise ValueError("Unexpected historical module manifest")
# Non-Marble / bare-metal-incompatible modules disabled in kernel config:
# ptp_kvm.ko (-ENODEV on bare metal), synaptics_tcm_* & fts_touch_spi.ko (Marble is Goodix GT9916S-only).
_PRUNED_HISTORICAL_MODULES = frozenset({
    "ptp_kvm.ko",
    "fts_touch_spi.ko",
    "synaptics_tcm_spi.ko",
    "synaptics_tcm_core_module.ko",
    "synaptics_tcm_reflash.ko",
})
if not _PRUNED_HISTORICAL_MODULES <= required:
    raise ValueError(f"Unexpected pruned historical modules: {sorted(_PRUNED_HISTORICAL_MODULES - required)}")
required -= _PRUNED_HISTORICAL_MODULES
# Rename historical WLAN module to align THIS_MODULE.name (/proc/modules "qca6490 "
# and /sys/module/qca6490/parameters/con_mode) with ColorOS & QCOM WiFi HALs.
_RENAMED_HISTORICAL_MODULES = {
    "qca_cld3_qca6490.ko": "qca6490.ko",
}
for _old_name, _new_name in _RENAMED_HISTORICAL_MODULES.items():
    if _old_name not in required:
        raise ValueError(f"Unexpected renamed historical module missing: {_old_name}")
    if _new_name in required:
        raise ValueError(f"Unexpected duplicate renamed module: {_new_name}")
    required.remove(_old_name)
    required.add(_new_name)
_DISABLED_NON_MARBLE_CONFIGS = (
    "CONFIG_PTP_1588_CLOCK_KVM",
    "CONFIG_TOUCHSCREEN_ST_FTS_V521_SPI",
    "CONFIG_TOUCHSCREEN_SYNAPTICS_TCM_S3907",
    "CONFIG_TOUCHSCREEN_SYNAPTICS_TCM_SPI",
    "CONFIG_TOUCHSCREEN_SYNAPTICS_TCM_CORE",
    "CONFIG_TOUCHSCREEN_SYNAPTICS_TCM_REFLASH",
)
cfg_lines = (out / ".config").read_text().splitlines()
unexpected_cfg = [
    line for line in cfg_lines
    if any(line.startswith(f"{sym}=") for sym in _DISABLED_NON_MARBLE_CONFIGS)
]
if unexpected_cfg:
    raise ValueError(f"Non-Marble/failing modules unexpectedly enabled in .config: {unexpected_cfg}")
# Shared ColorOS additions are built from source, not historical payload hashes.
ufs_module = "oplus_bsp_storage_io_metrics.ko"
if "CONFIG_OPLUS_FEATURE_STORAGE_IO_METRICS=m" not in (out / ".config").read_text().splitlines():
    raise ValueError("ColorOS UFS metrics module not selected")
if ufs_module in required:
    raise ValueError("Unexpected duplicate UFS metrics module")
required.add(ufs_module)
controls = ["oplus_bsp_sched_assist.ko", "oplus_bsp_frame_boost.ko",
            "oplus_bsp_game_opt.ko", "storage_log.ko", "oplus_hans.ko",
            "cpufreq_bouncing.ko", "oplus_bsp_task_overload.ko",
            "oplus_bsp_eas_opt.ko"]
mm_modules = ["oplus_bsp_mm_osvelte.ko", "oplus_bsp_uxmem_opt.ko",
              "oplus_bsp_proactive_compact.ko"]
mm_ext_modules = ["oplus_bsp_async_reclaim.ko", "oplus_bsp_memload_opt.ko",
                  "oplus_bsp_boost_pool.ko", "oplus_bsp_mm_reclaim_ext.ko"]
mm_ext_early = ["oplus_bsp_async_reclaim.ko", "oplus_bsp_memload_opt.ko",
                "oplus_bsp_boost_pool.ko"]
cpu_ext_modules = ["oplus_bsp_uad.ko", "oplus_bsp_freqqos.ko",
                   "oplus_bsp_schedinfo.ko", "oplus_bsp_geas.ko",
                   "oplus_bsp_midas.ko"]
ddr_module = "marble_ddr_devinfo.ko"
task_ctx_module = "marble_task_ctx.ko"
net_modules = ["oplus_game_first.ko", "oplus_connectivity_routerboost.ko",
               "oplus_score.ko"]
net_ext_modules = ["oplus_network_data_module.ko",
                   "oplus_connectivity_sla.ko",
                   "oplus_network_tuning.ko",
                   "oplus_linkpower.ko"]
dfr_power_modules = ["oplus_bsp_power_monitor.ko", "oplus_bsp_theia.ko",
                     "oplus_bsp_dfr_stability.ko", "oplus_bsp_fmonitor.ko"]
dfr_power_early = ["oplus_bsp_power_monitor.ko", "oplus_bsp_dfr_stability.ko",
                   "oplus_bsp_fmonitor.ko"]
hw_bridge_modules = ["oplus_haptic_bridge.ko", "oplus_audio_bridge.ko",
                     "oplus_cam_bridge.ko"]
p5_modules = {
    "oplus_bsp_aizerofs.ko": "mm/oplus_mm_p5/aizerofs/oplus_bsp_aizerofs.ko",
    "oplus_bsp_dump_tasks_mm.ko": "mm/oplus_mm_p5/dump_tasks_mem/oplus_bsp_dump_tasks_mm.ko",
    "oplus_bsp_file_read_record.ko": "mm/oplus_mm_p5/file_read_record/oplus_bsp_file_read_record.ko",
    "oplus_bsp_gloom.ko": "mm/oplus_mm_p5/gloom/oplus_bsp_gloom.ko",
    "oplus_bsp_kswapd_opt.ko": "mm/oplus_mm_p5/kswapd_opt/oplus_bsp_kswapd_opt.ko",
    "oplus_bsp_lz4k.ko": "mm/oplus_mm_p5/lz4k/oplus_bsp_lz4k.ko",
    "oplus_bsp_memleak_detect.ko": "mm/oplus_mm_p5/memleak_detect/oplus_bsp_memleak_detect.ko",
    "oplus_bsp_zstdn_o.ko": "mm/oplus_mm_p5/zstd_o/oplus_bsp_zstdn_o.ko",
    "oplus_bsp_freq_tune_policy.ko": "kernel/sched/oplus_cpu_p5/oplus_bsp_freq_tune_policy.ko",
    "oplus_bsp_task_overtime.ko": "kernel/sched/oplus_cpu_p5/oplus_bsp_task_overtime.ko",
    "oplus_bsp_sched_tune.ko": "kernel/sched/oplus_cpu_p5/oplus_bsp_sched_tune.ko",
    "oplus_bsp_task_sched_info.ko": "kernel/sched/oplus_cpu_p5/oplus_bsp_task_sched_info.ko",
    "oplus_bsp_oplus_game.ko": "kernel/sched/oplus_cpu_p5/oplus_bsp_oplus_game.ko",
    "oplus_bsp_cpufreq_effiency.ko": "kernel/sched/oplus_cpu_p5/cpufreq/oplus_bsp_cpufreq_effiency.ko",
    "oplus_bsp_cpufreq_health.ko": "kernel/sched/oplus_cpu_p5/cpufreq/oplus_bsp_cpufreq_health.ko",
    "oplus_binder_strategy.ko": "kernel/sched/oplus_cpu_p5/ipc/oplus_binder_strategy.ko",
    "oplus_locking_strategy.ko": "kernel/sched/oplus_cpu_p5/synchronize/oplus_locking_strategy.ko",
    "horae_shell_temp.ko": "drivers/thermal/oplus_thermal_p5/horae_shell_temp.ko",
    "oplus_ipa_thermal.ko": "drivers/thermal/oplus_thermal_p5/oplus_ipa_thermal.ko",
    "oplus_network_socket_stats_report.ko": "net/oplus_net_p5/oplus_network_socket_stats_report.ko",
    "oplus_network_qr_scan.ko": "net/oplus_net_p5/oplus_network_qr_scan.ko",
    "oplus_network_oem_qmi.ko": "net/oplus_net_p5/oplus_network_oem_qmi.ko",
    "oplus_network_sim_detect.ko": "net/oplus_net_p5/oplus_network_sim_detect.ko",
    "oplus_network_rf_cable_monitor.ko": "net/oplus_net_p5/oplus_network_rf_cable_monitor.ko",
    "oplus_wifi_swtp.ko": "net/oplus_net_p5/oplus_wifi_swtp.ko",
    "oplus_wifi_wsa.ko": "net/oplus_net_p5/oplus_wifi_wsa.ko",
    "oplus_wifi_wonder.ko": "net/oplus_net_p5/wonder/oplus_wifi_wonder.ko",
    "oplus_bsp_boot_projectinfo.ko": "kernel/oplus_dfr_p5/boot/oplus_bsp_boot_projectinfo.ko",
    "oplus_bsp_bootloader_log.ko": "kernel/oplus_dfr_p5/boot/oplus_bsp_bootloader_log.ko",
    "oplus_bsp_oplus_custom.ko": "kernel/oplus_dfr_p5/boot/oplus_bsp_oplus_custom.ko",
    "oplus_bsp_boot_htb.ko": "kernel/oplus_dfr_p5/boot/oplus_bsp_boot_htb.ko",
    "oplus_bsp_dfr_last_boot_reason.ko": "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_last_boot_reason.ko",
    "oplus_bsp_dfr_keyevent_handler.ko": "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_keyevent_handler.ko",
    "oplus_bsp_dfr_combkey_monitor.ko": "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_combkey_monitor.ko",
    "oplus_bsp_dfr_init_watchdog.ko": "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_init_watchdog.ko",
    "oplus_bsp_dfr_kp_freeze_detect.ko": "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_kp_freeze_detect.ko",
    "oplus_bsp_dfr_ubt.ko": "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_ubt.ko",
    "oplus_bsp_dfr_saupwk.ko": "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_saupwk.ko",
    "oplus_bsp_dfr_kmsg_reboot.ko": "kernel/oplus_dfr_p5/dfr_common/oplus_bsp_dfr_kmsg_reboot.ko",
    "oplus_bsp_dfr_dump_reason.ko": "kernel/oplus_dfr_p5/dfr_qcom/oplus_bsp_dfr_dump_reason.ko",
    "oplus_bsp_dfr_force_shutdown.ko": "kernel/oplus_dfr_p5/dfr_qcom/oplus_bsp_dfr_force_shutdown.ko",
    "oplus_bsp_dfr_qcom_wdog.ko": "kernel/oplus_dfr_p5/dfr_qcom/oplus_bsp_dfr_qcom_wdog.ko",
    "oplus_bsp_fault_inject.ko": "kernel/oplus_dfr_p5/dfr_qcom/oplus_bsp_fault_inject.ko",
    "oplus_bsp_freeze_debug.ko": "kernel/oplus_dfr_p5/power/oplus_bsp_freeze_debug.ko",
    "oplus_rpmh_statics.ko": "kernel/oplus_dfr_p5/power/oplus_rpmh_statics.ko",
    "oplus_bsp_smp2p_stats.ko": "kernel/oplus_dfr_p5/power/oplus_bsp_smp2p_stats.ko",
    "oplus_overlayfs.ko": "fs/oplus_overlayfs/oplus_overlayfs.ko",
    "oplus_bsp_dft_olc.ko": "drivers/oplus_p5_misc/dft/oplus_bsp_dft_olc.ko",
    "oplus_bsp_dft_kernel_fb.ko": "drivers/oplus_p5_misc/dft/oplus_bsp_dft_kernel_fb.ko",
    "oplus_mm_kevent.ko": "drivers/oplus_p5_misc/multimedia_fb/oplus_mm_kevent.ko",
    "oplus_mm_kevent_fb.ko": "drivers/oplus_p5_misc/multimedia_fb/oplus_mm_kevent_fb.ko",
    "oplus_patch.ko": "drivers/oplus_p5_misc/patch/oplus_patch.ko",
    "oplus_bsp_file_record.ko": "drivers/oplus_p5_misc/storage_extras/oplus_bsp_file_record.ko",
    "oplus_bsp_f2fslog_storage.ko": "drivers/oplus_p5_misc/storage_extras/oplus_bsp_f2fslog_storage.ko",
    "oplus_bsp_uprobe.ko": "drivers/oplus_p5_misc/storage_extras/oplus_bsp_uprobe.ko",
    "oplus_bsp_ufs_dbg.ko": "drivers/oplus_p5_misc/storage_extras/oplus_bsp_ufs_dbg.ko",
}
if len(p5_modules) != 56:
    raise ValueError(f"Expected 56 P5 modules, got {len(p5_modules)}")
p5_early = ["oplus_bsp_boot_projectinfo.ko", "oplus_bsp_dfr_last_boot_reason.ko",
            "horae_shell_temp.ko", "oplus_locking_strategy.ko",
            "oplus_binder_strategy.ko", "oplus_bsp_lz4k.ko",
            "oplus_bsp_zstdn_o.ko", "oplus_bsp_dft_olc.ko",
            "oplus_bsp_dft_kernel_fb.ko", "oplus_mm_kevent.ko",
            "oplus_mm_kevent_fb.ko"]
p5_configs = [line.strip() for line in (repo / "config/kernels/marble-coloros-abi.fragment").read_text().splitlines()
              if line.startswith(("CONFIG_OPLUS_", "CONFIG_MARBLE_"))]
missing_cfg = sorted(set(p5_configs) - set((out / ".config").read_text().splitlines()))
if missing_cfg:
    raise ValueError(f"Missing ColorOS ABI configs in .config: {missing_cfg}")
required.update(controls)
required.update(mm_modules)
required.update(mm_ext_modules)
required.update(cpu_ext_modules)
required.add(ddr_module)
required.add(task_ctx_module)
required.update(net_modules)
required.update(net_ext_modules)
required.update(dfr_power_modules)
required.update(hw_bridge_modules)
required.update(p5_modules)
names = set()
modules = []
rows = []
magic = None
for group, folder in [("kernel", out), ("external", root / "modules")]:
    for mod in sorted(folder.rglob("*.ko")):
        if mod.is_symlink() or not mod.is_file():
            raise ValueError(mod)
        if mod.name in names:
            raise ValueError(f"Duplicated module name: {mod.name}")
        if mod.name in controls and mod != out / "kernel/sched/walt" / mod.name:
            raise ValueError(f"Expected in-tree ColorOS module: {mod}")
        if mod.name in mm_modules and mod != out / "mm/oplus_mm" / mod.name:
            raise ValueError(f"Expected in-tree ColorOS MM module: {mod}")
        if mod.name in mm_ext_modules and mod != out / "mm/oplus_mm_ext" / mod.name:
            raise ValueError(f"Expected in-tree ColorOS MM ext module: {mod}")
        if mod.name in cpu_ext_modules and mod != out / "kernel/sched/oplus_cpu" / mod.name:
            raise ValueError(f"Expected in-tree ColorOS CPU ext module: {mod}")
        if mod.name in net_ext_modules and mod != out / "net/oplus_net_ext" / mod.name:
            raise ValueError(f"Expected in-tree ColorOS network ext module: {mod}")
        if mod.name in dfr_power_modules and mod != out / "kernel/oplus_dfr_power" / mod.name:
            raise ValueError(f"Expected in-tree ColorOS DFR/power module: {mod}")
        if mod.name in hw_bridge_modules and mod != out / "drivers/oplus_hw" / mod.name:
            raise ValueError(f"Expected in-tree ColorOS HW bridge module: {mod}")
        if mod.name in p5_modules and mod != out / p5_modules[mod.name]:
            raise ValueError(f"Expected in-tree P5 module {p5_modules[mod.name]}: {mod}")
        if mod.name == ddr_module and mod != out / "drivers/soc/qcom" / ddr_module:
            raise ValueError(f"Expected in-tree DDR devinfo module: {mod}")
        if mod.name == task_ctx_module and mod != out / "drivers/oplus_p5_misc/task_ctx" / task_ctx_module:
            raise ValueError(f"Expected in-tree task_ctx module: {mod}")
        if mod.name in net_modules and mod != out / "net/oplus_net" / mod.name:
            raise ValueError(f"Expected in-tree ColorOS network module: {mod}")
        if mod.name == ufs_module and mod != out / "drivers/ufs/core" / ufs_module:
            raise ValueError(f"UFS metrics must be the in-tree module: {mod}")
        names.add(mod.name)
        modules.append((mod, Path("modules") / group / mod.relative_to(folder)))
if required != names:
    raise ValueError(sorted(required ^ names))
for req_canon in ("zram.ko", "zsmalloc.ko"):
    if req_canon not in names:
        raise ValueError(f"Missing canonical extended module: {req_canon}")

# Reject an older/stale module before signing or staging any module payload.
btf_hashes = {}
for mod, rel in modules:
    value = subprocess.check_output(["modinfo", "-F", "vermagic", mod], text=True).strip()
    require_module_release(value, release, rel)
    if variant == "rootless":
        btf_hashes[rel] = module_btf_sha256(mod)

sign_all(out, dest, image.read_bytes(), modules)
details = ["name\tsha256\tvermagic\tCMS"]
signed_hashes = {}
for mod, rel in modules:
    target = dest / rel
    if variant == "rootless" and module_btf_sha256(target) != btf_hashes[rel]:
        raise ValueError(f"Module BTF changed during staging: {rel}")
    value = subprocess.check_output(["modinfo", "-F", "vermagic", target], text=True).strip()
    if magic is None:
        magic = value
    if not value.startswith(release + " ") or value != magic:
        raise ValueError(f"vermagic mismatch: {rel}: {value!r} vs {magic!r}")
    if mod.name in ("msm_drm.ko", "sched-walt.ko"):
        symbols = subprocess.check_output(["llvm-nm", "--defined-only", target], text=True)
        actual = {s[-1].split(".llvm.")[0] for line in symbols.splitlines() if (s := line.split())}
        if mod.name == "msm_drm.ko":
            wanted = set((repo / "config/mi-display-symbols.txt").read_text().splitlines())
            if len(wanted) != 61:
                raise ValueError("Expected the 61 A3 symbols")
        else:
            wanted = {"do_core_ctl", "core_ctl_thread", "store_min_cpus", "store_max_cpus"}
        if wanted - actual:
            raise ValueError(f"Missing from {rel}: {sorted(wanted - actual)}")
    digest = sha256(target.read_bytes()).hexdigest()
    signed_hashes[mod.name] = digest
    rows.append(f"{digest}  {rel}")
    details.append(f"{mod.name}\t{digest}\t{value}\tverified")
(dest / "verified-modules.tsv").write_text("\n".join(details) + "\n")
(dest / "modules.sha256").write_text("\n".join(rows) + "\n")
early = [r["path"] for r in layout["vendor_boot"]
         if r["path"].endswith(".ko") and r.get("payload_sha256")]
by_name = {mod.name: dest / rel for mod, rel in modules}
if len(set(early)) != 86 or len(early) != 86:
    raise ValueError("Invalid historical early module manifest")
early.append(f"lib/modules/{ufs_module}")
early.extend(f"lib/modules/{name}" for name in controls)
early.extend(f"lib/modules/{name}" for name in mm_modules)
early.extend(f"lib/modules/{name}" for name in mm_ext_early)
early.extend(f"lib/modules/{name}" for name in cpu_ext_modules)
early.append(f"lib/modules/{ddr_module}")
early.append(f"lib/modules/{task_ctx_module}")
early.extend(f"lib/modules/{name}" for name in net_ext_modules)
early.extend(f"lib/modules/{name}" for name in net_modules)
early.extend(f"lib/modules/{name}" for name in dfr_power_early)
early.extend(f"lib/modules/{name}" for name in p5_early)
wifi = by_name["qca6490.ko"]
print("Signed Wi-Fi bytes:", wifi.stat().st_size)
if not 10_000_000 < wifi.stat().st_size < 20_000_000:
    raise ValueError("Check Wi-Fi debug stripping")
verified = {name: (by_name[name], digest) for name, digest in signed_hashes.items()}
# Pure test, KUnit, CoreSight/STM, and debug-only modules excluded from boot auto-load.
_BOOT_EXCLUDE_PATTERNS = (
    "kunit*.ko",
    "*-test.ko",
    "*_test.ko",
    "*-test-*.ko",
    "*_kunit*.ko",
    "*-kunit*.ko",
    "coresight*.ko",
    "stm_*.ko",
)
_BOOT_EXCLUDE_EXACT = frozenset({
    "kheaders.ko",
    "regmap-ram.ko",
    "regmap-raw-ram.ko",
    "lvstest.ko",
    "ehset.ko",
    "rdbg.ko",
    "qcom_iommu_debug.ko",
    "oplus_bsp_fault_inject.ko",
    "oplus_bsp_freeze_debug.ko",
    "oplus_bsp_uprobe.ko",
    "oplus_wifi_wonder.ko",
})


def _is_boot_excluded(name: str) -> bool:
    return name in _BOOT_EXCLUDE_EXACT or any(fnmatch.fnmatch(name, pat) for pat in _BOOT_EXCLUDE_PATTERNS)


# Full-set depmod verifies zero unresolved symbols across all in-tree + 28 external groups.
full_meta = compute_depmod(root, release, out / "System.map",
                           [by_name[n] for n in sorted(by_name)],
                           prefix="/vendor/lib/modules/")
full_soft_pre = apply_soft_pre(full_meta["soft_pre"], EXTRA_SOFT_PRE, by_name)
full_softdep_text = merge_softdep_text(full_meta["modules.softdep"], full_soft_pre, by_name)
excluded_mods = sorted(n for n in by_name if _is_boot_excluded(n))
excluded_set = set(excluded_mods)
early_names = {Path(p).name for p in early}
if _PRUNED_HISTORICAL_MODULES & early_names:
    raise ValueError(f"Pruned non-Marble module present in early manifest: {sorted(_PRUNED_HISTORICAL_MODULES & early_names)}")
if excluded_set & early_names:
    raise ValueError(f"Boot-excluded module present in early manifest: {sorted(excluded_set & early_names)}")
autoload_names = [n for n in sorted(by_name) if n not in excluded_set]
bad_deps = sorted(
    (mod, dep)
    for mod in autoload_names
    for dep in full_meta["deps_map"].get(mod, ())
    if dep in excluded_set
)
if bad_deps:
    raise ValueError(f"Auto-loaded modules hard-depend on boot-excluded modules: {bad_deps}")
excluded_norm = {Path(n).stem.replace("_", "-") for n in excluded_mods}
autoload_norm = {Path(n).stem.replace("_", "-") for n in autoload_names}
bad_softdeps = sorted({
    (mod, dep)
    for mod in autoload_names
    for dep in full_soft_pre.get(Path(mod).stem.replace("_", "-"), ())
    if dep in excluded_norm
} | {
    (parts[1], tok.replace("_", "-"))
    for line in full_softdep_text.splitlines()
    if len(parts := line.split()) >= 4 and parts[0] == "softdep"
    and parts[1].replace("_", "-") in autoload_norm
    for tok in parts[2:]
    if not tok.endswith(":") and tok.replace("_", "-") in excluded_norm
})
if bad_softdeps:
    raise ValueError(f"Auto-loaded modules softdep on boot-excluded modules: {bad_softdeps}")
full_load = topological_load_order(autoload_names, full_meta["deps_map"], full_soft_pre)
blocklist_lines = [
    "# Pure test, KUnit, CoreSight/STM, and debug-only modules excluded from boot auto-load.",
    *(f"blocklist {Path(name).stem}" for name in excluded_mods),
]
meta_dir = dest / "modules" / "metadata"
meta_dir.mkdir(parents=True, exist_ok=True)
(meta_dir / "modules.dep").write_text(full_meta["modules.dep"], encoding="utf-8", newline="\n")
(meta_dir / "modules.alias").write_text(full_meta["modules.alias"], encoding="utf-8", newline="\n")
(meta_dir / "modules.softdep").write_text(full_softdep_text, encoding="utf-8", newline="\n")
(meta_dir / "modules.load").write_text("\n".join(full_load) + "\n", encoding="utf-8", newline="\n")
(meta_dir / "modules.blocklist").write_text("\n".join(blocklist_lines) + "\n", encoding="utf-8", newline="\n")
print(
    f"Verified full depmod across {len(by_name)} signed modules (0 unresolved symbols); "
    f"curated modules.load={len(full_load)}, modules.blocklist={len(excluded_mods)}"
)

def _elf_percpu_info(path: Path) -> tuple[int, int]:
    data = path.read_bytes()
    if len(data) < 64 or data[:5] != b"\x7fELF\x02":
        return 0, 1
    e_shoff, _, _, _, _, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<QIHHHHHH", data, 40)
    if not e_shoff or e_shentsize < 64 or e_shstrndx >= e_shnum:
        return 0, 1
    if e_shoff + e_shnum * e_shentsize > len(data):
        raise RuntimeError(f"Truncated ELF section table in {path.name}")
    str_off, str_sz = struct.unpack_from("<QQ", data, e_shoff + e_shstrndx * e_shentsize + 24)
    if str_off + str_sz > len(data):
        raise RuntimeError(f"Truncated ELF string table in {path.name}")
    shstr = data[str_off:str_off + str_sz]
    for idx in range(e_shnum):
        off = e_shoff + idx * e_shentsize
        sh_name, _, _, _, _, sh_size, _, _, sh_align, _ = struct.unpack_from("<IIQQQQIIQQ", data, off)
        if sh_name >= len(shstr):
            continue
        end = shstr.find(b"\x00", sh_name)
        if end != -1 and shstr[sh_name:end] == b".data..percpu":
            return int(sh_size), max(1, int(sh_align))
    return 0, 1

def _sim_percpu_order(seq: list[tuple[int, int, str]]) -> int:
    off = 0
    for sz, align, _ in seq:
        off = (off + align - 1) & ~(align - 1)
        off += sz
    return off


def _worst_case_percpu_bytes(items: list[tuple[int, int, str]]) -> int:
    """Simulate true interleaved worst-case alignment padding across arbitrary load orders."""
    if not items:
        return 0
    max_a = max(align for _, align, _ in items)
    rem = sorted(items, key=lambda x: (-x[1], -(x[0] % max_a), -x[0], x[2]))
    off = 0
    while rem:
        best_idx = max(range(len(rem)), key=lambda i: ((-off) % rem[i][1], rem[i][1], rem[i][0]))
        best_pad = (-off) % rem[best_idx][1]
        if best_pad > 0:
            sz, align, _ = rem.pop(best_idx)
            off += best_pad + sz
            continue
        max_rem_a = max(align for _, align, _ in rem)
        misaligners = [i for i, (_, align, _) in enumerate(rem) if align < max_rem_a]
        if misaligners:
            cand_idx = max(
                misaligners,
                key=lambda i: ((-(off + rem[i][0])) % max_rem_a, -rem[i][1], -rem[i][0]),
            )
        else:
            cand_idx = 0
        sz, align, _ = rem.pop(cand_idx)
        off = ((off + align - 1) & ~(align - 1)) + sz
    return off


PERCPU_MODULE_RESERVE = 8192
PERCPU_SAFE_LIMIT = 7168
pcpu_mods = []
for ko in sorted((dest / "modules").rglob("*.ko")):
    sz, align = _elf_percpu_info(ko)
    if sz:
        pcpu_mods.append((sz, align, ko.name))
pcpu_raw = sum(sz for sz, _, _ in pcpu_mods)
pcpu_by_name = {n: (sz, align, n) for sz, align, n in pcpu_mods}
autoload_pcpu_mods = [pcpu_by_name[n] for n in full_load if n in pcpu_by_name]
actual_pcpu = _sim_percpu_order(autoload_pcpu_mods)
cur_off = max(_worst_case_percpu_bytes(pcpu_mods), actual_pcpu)
top_pcpu = ", ".join(f"{n}={sz}B" for sz, _, n in sorted(pcpu_mods, reverse=True)[:5])
print(
    f"Verified static module percpu reserve: {pcpu_raw} B raw, "
    f"{actual_pcpu} B boot-load ({len(autoload_pcpu_mods)} mods), "
    f"<= {cur_off}/{PERCPU_MODULE_RESERVE} B worst-case interleaved across {len(pcpu_mods)} modules "
    f"(top: {top_pcpu})"
)
if cur_off > PERCPU_SAFE_LIMIT:
    raise RuntimeError(
        f"Static module .data..percpu ({cur_off} B aligned / {pcpu_raw} B raw) exceeds safe limit "
        f"{PERCPU_SAFE_LIMIT} B (PERCPU_MODULE_RESERVE={PERCPU_MODULE_RESERVE} B; top: {top_pcpu})"
    )

early_count = create_early_archive(root, dest / "early.tar.zst", early, verified,
                                   release, out / "System.map")
print(f"Verified early archive: {early_count} modules + depmod/load tables")
dtbo = Path(os.environ["RUNNER_TEMP"]) / "verified-dtbo.img"
if dtbo.is_file():
    shutil.copyfile(dtbo, dest / "dtbo.img")
    if sha256((dest / "dtbo.img").read_bytes()).hexdigest() != "534314b025c7c039e57fc90307218a09e53a32d36bbcb47f964f6c06c8cdfca8":
        raise ValueError("DTBO changed after preflight")
elif os.environ.get("MARBLE_ALLOW_SKIP_DTBO") != "1":
    raise FileNotFoundError(dtbo)
summary = (f"{len(rows)} CMS signatures verified against Image, "
           f"{len(required)}/{len(required)} expected names, vermagic: {magic}")
print(summary)
if os.environ.get("GITHUB_STEP_SUMMARY"):
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
        print(summary, file=f)
subprocess.run(["tar", "-I", "zstd -T2 -3", "-cf", "modules.tar.zst", "modules"], cwd=dest, check=True)
with (dest / "SHA256SUMS").open("w") as manifest:
    for item in sorted([*dest.iterdir(), dest / "certs/signing_key.x509"]):
        if item.is_file() and item.name != "SHA256SUMS":
            import hashlib
            with item.open("rb") as data:
                print(hashlib.file_digest(data, "sha256").hexdigest(), " ", item.relative_to(dest), sep="", file=manifest)
