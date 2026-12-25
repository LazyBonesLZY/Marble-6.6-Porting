"""Archive verified early modules with depmod metadata and topological load order."""
from hashlib import file_digest
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile
from tempfile import TemporaryDirectory

_META_FILES = ("modules.dep", "modules.alias", "modules.softdep", "modules.load")

EXTRA_SOFT_PRE = (
    ("oplus-bsp-storage-io-metrics", "oplus-bsp-fmonitor"),
    ("oplus-network-data-module", "oplus-game-first"),
    ("oplus-bsp-lz4k", "zram"),
    ("oplus-bsp-zstdn-o", "zram"),
    ("oplus-bsp-mm-osvelte", "oplus-bsp-gloom"),
    ("oplus-bsp-mm-osvelte", "oplus-bsp-dump-tasks-mm"),
    ("oplus-bsp-mm-osvelte", "oplus-bsp-kswapd-opt"),
    ("oplus-bsp-storage-io-metrics", "oplus-bsp-file-record"),
    ("oplus-bsp-storage-io-metrics", "oplus-bsp-ufs-dbg"),
    ("sched-walt", "oplus-locking-strategy"),
    ("sched-walt", "oplus-binder-strategy"),
    ("sched-walt", "oplus-bsp-task-sched-info"),
    ("sched-walt", "oplus-bsp-sched-tune"),
    ("sched-walt", "oplus-bsp-task-overtime"),
    ("sched-walt", "oplus-bsp-oplus-game"),
    ("oplus-bsp-sched-assist", "oplus-locking-strategy"),
    ("oplus-bsp-sched-assist", "oplus-binder-strategy"),
    ("oplus-bsp-uad", "oplus-bsp-freq-tune-policy"),
    ("smem", "oplus-bsp-boot-projectinfo"),
    ("smem", "oplus-bsp-dfr-dump-reason"),
    ("smem", "oplus-bsp-dfr-qcom-wdog"),
    ("smem", "oplus-rpmh-statics"),
    ("oplus-bsp-dfr-keyevent-handler", "oplus-bsp-dfr-combkey-monitor"),
    ("oplus-mm-kevent", "oplus-mm-kevent-fb"),
    ("qmi-helpers", "oplus-network-oem-qmi"),
    ("qrtr", "oplus-network-oem-qmi"),
    ("oplus-network-oem-qmi", "oplus-network-sim-detect"),
    ("cfg80211", "oplus-wifi-wonder"),
    ("mac80211", "oplus-wifi-wonder"),
)


def apply_soft_pre(base_soft_pre, extra_pairs, present_names):
    """Merge extra (before, after) softdep pre: edges for modules present in the set."""
    norm_present = {Path(n).stem.replace("_", "-") for n in present_names}
    merged = {k: list(v) for k, v in base_soft_pre.items()}
    for before, after in extra_pairs:
        b = before.replace("_", "-")
        a = after.replace("_", "-")
        if b in norm_present and a in norm_present:
            lst = merged.setdefault(a, [])
            if b not in lst:
                lst.append(b)
    return merged


def merge_softdep_text(base_text, soft_pre, present_names):
    """Emit modules.softdep text with all in-set soft_pre entries merged without duplicates."""
    norm_to_stem = {Path(n).stem.replace("_", "-"): Path(n).stem for n in present_names}
    raw_lines = base_text.splitlines()
    existing_by_mod = {}
    for raw_line in raw_lines:
        parts = raw_line.split()
        if len(parts) >= 4 and parts[0] == "softdep" and "pre:" in parts:
            norm_mod = parts[1].replace("_", "-")
            pre_start = parts.index("pre:") + 1
            pre_end = pre_start
            while pre_end < len(parts) and not parts[pre_end].endswith(":"):
                pre_end += 1
            existing_by_mod.setdefault(norm_mod, set()).update(
                tok.replace("_", "-") for tok in parts[pre_start:pre_end]
            )

    out_lines = []
    handled = set()
    for raw_line in raw_lines:
        parts = raw_line.split()
        if len(parts) < 3 or parts[0] != "softdep":
            out_lines.append(raw_line)
            continue
        norm_mod = parts[1].replace("_", "-")
        if norm_mod in handled:
            out_lines.append(raw_line)
            continue
        existing_norm = existing_by_mod.get(norm_mod, set())
        missing = [
            norm_to_stem[d]
            for d in dict.fromkeys(soft_pre.get(norm_mod, ()))
            if d in norm_to_stem and d not in existing_norm
        ]
        if missing:
            if "pre:" in parts:
                pre_start = parts.index("pre:") + 1
                pre_end = pre_start
                while pre_end < len(parts) and not parts[pre_end].endswith(":"):
                    pre_end += 1
                parts = parts[:pre_end] + missing + parts[pre_end:]
            else:
                parts = parts[:2] + ["pre:"] + missing + parts[2:]
            out_lines.append(" ".join(parts))
        else:
            out_lines.append(raw_line)
        handled.add(norm_mod)

    for norm_mod in sorted(soft_pre):
        if norm_mod in handled or norm_mod not in norm_to_stem:
            continue
        deps = [norm_to_stem[d] for d in dict.fromkeys(soft_pre[norm_mod]) if d in norm_to_stem]
        if deps:
            mod_tok = norm_to_stem[norm_mod].replace("-", "_")
            out_lines.append(f"softdep {mod_tok} pre: {' '.join(deps)}")

    return "\n".join(out_lines) + ("\n" if out_lines else "")


def _depmod_bin():
    for candidate in (shutil.which("depmod"), "/usr/sbin/depmod", "/sbin/depmod"):
        if candidate and os.access(candidate, os.X_OK):
            return candidate
    raise FileNotFoundError("depmod not found on host")


def compute_depmod(workspace, release, system_map, module_paths, prefix="/lib/modules/",
                   allow_external_missing=False):
    """Run depmod on a staged flat module set and return normalized metadata texts."""
    depmod = _depmod_bin()
    names = {Path(p).name for p in module_paths}
    with TemporaryDirectory(prefix="marble-depmod-", dir=workspace) as work:
        root = Path(work)
        moddir = root / "lib/modules" / release
        moddir.mkdir(parents=True)
        for src in module_paths:
            shutil.copyfile(src, moddir / Path(src).name)
        res = subprocess.run(
            [depmod, "-b", str(root), "-F", str(system_map), "-e", release],
            capture_output=True, text=True,
        )
        if res.returncode != 0:
            raise RuntimeError(f"depmod failed (rc={res.returncode}):\n{res.stderr}")
        if not allow_external_missing and "needs unknown symbol" in res.stderr:
            raise ValueError(f"depmod reported unresolved symbols:\n{res.stderr}")

        raw_dep = (moddir / "modules.dep").read_text()
        dep_lines = []
        deps_map = {}
        for line in raw_dep.splitlines():
            if not line.strip():
                continue
            lhs, sep, rhs = line.partition(":")
            if not sep:
                raise ValueError(f"Malformed modules.dep line: {line!r}")
            mod_name = Path(lhs.strip()).name
            dep_names = [Path(tok).name for tok in rhs.split() if tok.strip()]
            deps_map[mod_name] = dep_names
            rhs_fmt = " ".join(f"{prefix}{d}" for d in dep_names)
            dep_lines.append(f"{prefix}{mod_name}:" + (f" {rhs_fmt}" if rhs_fmt else ""))
        if set(deps_map) != names:
            raise ValueError(f"modules.dep mismatch: {sorted(set(deps_map) ^ names)}")

        softdep_text = (moddir / "modules.softdep").read_text()
        soft_pre = {}
        for line in softdep_text.splitlines():
            parts = line.split()
            if len(parts) >= 4 and parts[0] == "softdep" and "pre:" in parts:
                mod = parts[1].replace("_", "-")
                idx = parts.index("pre:") + 1
                pres = []
                while idx < len(parts) and not parts[idx].endswith(":"):
                    pres.append(parts[idx].replace("_", "-"))
                    idx += 1
                soft_pre.setdefault(mod, []).extend(pres)

        alias_text = (moddir / "modules.alias").read_text()
        return {
            "modules.dep": "\n".join(dep_lines) + "\n",
            "modules.alias": alias_text,
            "modules.softdep": softdep_text,
            "deps_map": deps_map,
            "soft_pre": soft_pre,
        }


def topological_load_order(ordered_names, deps_map, soft_pre):
    """Order modules so every hard dep and in-set softdep pre: loads before its consumer."""
    present = list(dict.fromkeys(ordered_names))
    present_set = set(present)
    norm_to_ko = {Path(n).stem.replace("_", "-"): n for n in present}
    edges = {n: [] for n in present}
    for mod in present:
        seen = set()
        for dep in deps_map.get(mod, ()):
            if dep in present_set and dep != mod and dep not in seen:
                edges[mod].append(dep)
                seen.add(dep)
        stem = Path(mod).stem.replace("_", "-")
        for pre in soft_pre.get(stem, ()):
            dep_ko = norm_to_ko.get(pre)
            if dep_ko and dep_ko != mod and dep_ko not in seen:
                edges[mod].append(dep_ko)
                seen.add(dep_ko)

    result = []
    state = {}  # 1 = visiting, 2 = done

    def visit(node):
        st = state.get(node, 0)
        if st == 2:
            return
        if st == 1:
            raise ValueError(f"Module dependency cycle involving {node}")
        state[node] = 1
        for dep in edges[node]:
            visit(dep)
        state[node] = 2
        result.append(node)

    for name in present:
        visit(name)

    pos = {name: i for i, name in enumerate(result)}
    for mod, deps in edges.items():
        for dep in deps:
            if pos[dep] >= pos[mod]:
                raise ValueError(f"Load order violation: {dep} must precede {mod}")
    return result


def _verify_archive(archive, expected):
    dirs = {"early", "early/lib", "early/lib/modules"}
    seen = set()
    with subprocess.Popen(["zstd", "-qdc", "--", archive],
                          stdout=subprocess.PIPE) as proc:
        try:
            with tarfile.open(fileobj=proc.stdout, mode="r|") as src:
                for member in src:
                    name = member.name
                    if name in seen:
                        raise ValueError(f"Duplicate early archive member: {name}")
                    seen.add(name)
                    if member.isdir() and name in dirs:
                        continue
                    if not member.isfile() or name not in expected:
                        raise ValueError(f"Unexpected early archive member: {name}")
                    with src.extractfile(member) as entry:
                        actual = file_digest(entry, "sha256").hexdigest()
                    if actual != expected[name]:
                        raise ValueError(f"Early module content changed: {name}")
            while proc.stdout.read(64 * 1024):
                pass
        except BaseException:
            proc.kill()
            proc.wait()
            raise
        if status := proc.wait():
            raise subprocess.CalledProcessError(status, proc.args)
    if seen != dirs | expected.keys():
        raise ValueError(f"Incomplete early module archive: {sorted((dirs | expected.keys()) - seen)}")


def create_early_archive(workspace, output, paths, verified, release, system_map):
    """Archive trusted relative names, depmod tables, and topological modules.load."""
    if not paths:
        raise ValueError("Missing early module entries")
    expected = {}
    source_files = {}
    ordered_names = []
    for path in paths:
        rel = PurePosixPath(path)
        if (len(rel.parts) != 3 or rel.parts[:2] != ("lib", "modules")
                or rel.as_posix() != path or not rel.name.endswith(".ko")):
            raise ValueError(f"Unexpected early layout entry: {path}")
        name = f"early/{rel}"
        if name in expected or rel.name not in verified:
            raise ValueError(f"Duplicate or unverified early module: {path}")
        source, digest = verified[rel.name]
        if source.is_symlink() or not source.is_file():
            raise ValueError(f"Early input is not a regular verified module: {rel.name}")
        with source.open("rb") as fp:
            if file_digest(fp, "sha256").hexdigest() != digest:
                raise ValueError(f"Early module digest mismatch before depmod: {rel.name}")
        expected[name] = digest
        source_files[name] = source
        ordered_names.append(rel.name)

    meta = compute_depmod(
        workspace, release, system_map,
        [source_files[f"early/lib/modules/{n}"] for n in ordered_names],
        prefix="/lib/modules/",
    )
    early_soft_pre = apply_soft_pre(meta["soft_pre"], EXTRA_SOFT_PRE, ordered_names)
    load_order = topological_load_order(ordered_names, meta["deps_map"], early_soft_pre)
    idx = {name: i for i, name in enumerate(load_order)}
    for before, after in (
        ("oplus_bsp_storage_io_metrics.ko", "oplus_bsp_fmonitor.ko"),
        ("oplus_network_data_module.ko", "oplus_game_first.ko"),
        ("sched-walt.ko", "oplus_bsp_sched_assist.ko"),
        ("sched-walt.ko", "cpufreq_bouncing.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_bsp_frame_boost.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_bsp_game_opt.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_bsp_task_overload.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_bsp_eas_opt.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_bsp_uxmem_opt.ko"),
        ("oplus_bsp_mm_osvelte.ko", "oplus_bsp_uxmem_opt.ko"),
        ("oplus_bsp_mm_osvelte.ko", "oplus_bsp_async_reclaim.ko"),
        ("oplus_bsp_mm_osvelte.ko", "oplus_bsp_memload_opt.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_bsp_memload_opt.ko"),
        ("oplus_bsp_mm_osvelte.ko", "oplus_bsp_boost_pool.ko"),
        ("qcom_dma_heaps.ko", "oplus_bsp_boost_pool.ko"),
        ("sched-walt.ko", "oplus_bsp_uad.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_bsp_uad.ko"),
        ("oplus_bsp_frame_boost.ko", "oplus_bsp_uad.ko"),
        ("sched-walt.ko", "oplus_bsp_freqqos.ko"),
        ("sched-walt.ko", "oplus_bsp_schedinfo.ko"),
        ("sched-walt.ko", "oplus_bsp_geas.ko"),
        ("oplus_bsp_game_opt.ko", "oplus_bsp_geas.ko"),
        ("sched-walt.ko", "oplus_bsp_midas.ko"),
        ("smem.ko", "marble_ddr_devinfo.ko"),
        ("smem.ko", "oplus_bsp_power_monitor.ko"),
        ("oplus_bsp_lz4k.ko", "zram.ko"),
        ("oplus_bsp_zstdn_o.ko", "zram.ko"),
        ("oplus_bsp_mm_osvelte.ko", "oplus_bsp_gloom.ko"),
        ("oplus_bsp_mm_osvelte.ko", "oplus_bsp_dump_tasks_mm.ko"),
        ("oplus_bsp_mm_osvelte.ko", "oplus_bsp_kswapd_opt.ko"),
        ("oplus_bsp_storage_io_metrics.ko", "oplus_bsp_file_record.ko"),
        ("oplus_bsp_storage_io_metrics.ko", "oplus_bsp_ufs_dbg.ko"),
        ("sched-walt.ko", "oplus_locking_strategy.ko"),
        ("sched-walt.ko", "oplus_binder_strategy.ko"),
        ("sched-walt.ko", "oplus_bsp_task_sched_info.ko"),
        ("sched-walt.ko", "oplus_bsp_sched_tune.ko"),
        ("sched-walt.ko", "oplus_bsp_task_overtime.ko"),
        ("sched-walt.ko", "oplus_bsp_oplus_game.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_locking_strategy.ko"),
        ("oplus_bsp_sched_assist.ko", "oplus_binder_strategy.ko"),
        ("oplus_bsp_uad.ko", "oplus_bsp_freq_tune_policy.ko"),
        ("smem.ko", "oplus_bsp_boot_projectinfo.ko"),
        ("smem.ko", "oplus_bsp_dfr_dump_reason.ko"),
        ("smem.ko", "oplus_bsp_dfr_qcom_wdog.ko"),
        ("smem.ko", "oplus_rpmh_statics.ko"),
        ("oplus_bsp_dfr_keyevent_handler.ko", "oplus_bsp_dfr_combkey_monitor.ko"),
        ("oplus_mm_kevent.ko", "oplus_mm_kevent_fb.ko"),
        ("qmi_helpers.ko", "oplus_network_oem_qmi.ko"),
        ("oplus_network_oem_qmi.ko", "oplus_network_sim_detect.ko"),
        ("cfg80211.ko", "oplus_wifi_wonder.ko"),
        ("mac80211.ko", "oplus_wifi_wonder.ko"),
    ):
        if before in idx and after in idx and idx[before] >= idx[after]:
            raise ValueError(f"Invalid early load order: {before} must precede {after}")
    meta_payloads = {
        "modules.dep": meta["modules.dep"],
        "modules.alias": meta["modules.alias"],
        "modules.softdep": merge_softdep_text(meta["modules.softdep"], early_soft_pre, ordered_names),
        "modules.load": "\n".join(load_order) + "\n",
    }

    with TemporaryDirectory(prefix="marble-early-", dir=workspace) as work:
        stage = Path(work)
        mod_dir = stage / "early/lib/modules"
        mod_dir.mkdir(parents=True)
        for name, source in source_files.items():
            shutil.copyfile(source, stage / name)
        for mname in _META_FILES:
            dest_meta = mod_dir / mname
            dest_meta.write_text(meta_payloads[mname], encoding="utf-8", newline="\n")
            with dest_meta.open("rb") as fp:
                expected[f"early/lib/modules/{mname}"] = file_digest(fp, "sha256").hexdigest()
        packed = stage / "early.tar.zst"
        subprocess.run(["tar", "-I", "zstd -T2 -3", "-cf", packed, "--", "early"],
                       cwd=stage, check=True)
        _verify_archive(packed, expected)
        shutil.copyfile(packed, output)
    return len(ordered_names)
