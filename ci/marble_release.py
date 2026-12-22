# SPDX-License-Identifier: GPL-2.0-only
"""Generate and verify the release consumed by Kbuild, modules and artifacts."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile


def value(text, name, pattern):
    values = re.findall(r"(?m)^" + name + r"[ \t]*=[ \t]*(" + pattern + r")[ \t]*$", text)
    if len(values) != 1:
        raise ValueError(f"Expected one unambiguous {name}")
    return values[0]


def local_git(src, *args, env=None, message=None):
    return subprocess.check_output(
        ["git", "-C", src, *args], env=env, input=message, text=True
    ).strip()


def resolved_git_head(src, expected):
    if not (src / ".git").exists() or Path(local_git(src, "rev-parse", "--show-toplevel")) != src:
        raise ValueError(f"Expected its own Git worktree at {src.name}")
    actual = local_git(src, "rev-parse", "--verify", "HEAD")
    if not re.fullmatch(r"[0-9a-f]{40}", actual) or actual != expected:
        raise ValueError(f"{src.name} differs from its locked Git revision")
    return actual


def snapshot_sources(src, original, overlays=None, whitelist=None):
    """Materialize the exact prepared source as a deterministic, real Git commit.

    Do not check out or stage into the caller's index. Prepared overlay additions
    and the production export whitelist are inputs; output files are out-of-tree.
    """
    overlays = overlays or {}
    with tempfile.TemporaryDirectory(prefix="marble-kbuild-index-") as temp:
        env = os.environ.copy()
        for key in ("GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_OBJECT_DIRECTORY"):
            env.pop(key, None)
        env.update(GIT_INDEX_FILE=str(Path(temp) / "index"), GIT_NO_LAZY_FETCH="1")
        local_git(src, "read-tree", original, env=env)
        excludes = [f":(exclude){part}" for part in overlays]
        local_git(src, "add", "-A", "--", ".", *excludes, env=env)
        if whitelist is not None:
            if not whitelist.is_file() or whitelist.is_symlink():
                raise ValueError("Missing prepared GKI export whitelist")
            local_git(src, "add", "-f", "--", whitelist.name, env=env)
        for part, commit in sorted(overlays.items()):
            local_git(src, "update-index", "--add", "--cacheinfo", f"160000,{commit},{part}", env=env)
        tree = local_git(src, "write-tree", env=env)
        when = local_git(src, "show", "-s", "--format=%ct", original, env=env)
        env.update(GIT_AUTHOR_NAME="Marble kernel source preparation",
                   GIT_COMMITTER_NAME="Marble kernel source preparation",
                   GIT_AUTHOR_EMAIL="kernel-source@marble-build.invalid",
                   GIT_COMMITTER_EMAIL="kernel-source@marble-build.invalid",
                   GIT_AUTHOR_DATE=f"@{when} +0000", GIT_COMMITTER_DATE=f"@{when} +0000")
        commit = local_git(src, "-c", "commit.gpgsign=false", "commit-tree", tree, "-p", original,
                           env=env, message="Materialize the prepared Marble source tree\n")
    if local_git(src, "rev-parse", f"{commit}^{{tree}}") != tree:
        raise ValueError("Prepared Git revision does not resolve to the built tree")
    return {"commit": commit, "tree": tree, "base": original}


def pin_prepared_snapshot(src, snapshot):
    local_git(src, "update-ref", "refs/marble/prepared-source/" + snapshot["commit"],
              snapshot["commit"])


def release_identity(src, out, lock_path, prepare=False):
    lock = json.loads(lock_path.read_text())
    expected_pin = lock["sources"]["kernel"]["revision"]
    actual_pin = resolved_git_head(src, expected_pin)

    makefile = (src / "Makefile").read_text()
    major, minor, patch = (
        value(makefile, key, r"(?:0|[1-9]\d*)") for key in ("VERSION", "PATCHLEVEL", "SUBLEVEL")
    )
    value(makefile, "EXTRAVERSION", "")
    upstream_version = f"{major}.{minor}.{patch}"
    if lock["stable"]["tag"] != f"v{upstream_version}":
        raise ValueError("Current Kbuild version differs from the locked stable version")

    ack = (src / "build.config.common").read_text()
    branch = value(ack, "BRANCH", r"android[1-9]\d*-[0-9]+\.[0-9]+")
    platform, series = branch.split("-", 1)
    if series != f"{major}.{minor}":
        raise ValueError("Android common branch belongs to a different kernel series")
    generation = value(ack, "KMI_GENERATION", r"(?:0|[1-9]\d*)")

    config = (out / ".config").read_text()
    if (value(config, "CONFIG_ARM64_4K_PAGES", "y") != "y" or
            re.search(r"(?m)^CONFIG_ARM64_(?:16K|64K)_PAGES=y$", config)):
        raise ValueError("Expected a 4 KiB ARM64 build")
    localversion = value(config, "CONFIG_LOCALVERSION", r'"-Lazzyy-4k"')[1:-1]
    if re.search(r"(?m)^CONFIG_LOCALVERSION_AUTO=y$", config):
        raise ValueError("Unexpected extra Kbuild SCM suffix")
    policy = {"android_common_branch": branch, "kmi_generation": int(generation),
              "arm64_page_size": 4096}
    if lock["kernel_release_policy"] != policy:
        raise ValueError("Kernel release inputs differ from the recipe policy")

    overlays = {}
    nova = src / "Nova"
    if nova.exists():
        if nova.is_symlink():
            raise ValueError("Unexpected prepared Nova location")
        nova_lock = json.loads((lock_path.parent / "nova-lock.json").read_text())["nova"]
        overlays["Nova"] = snapshot_sources(nova, resolved_git_head(nova, nova_lock["revision"]))
    snapshot = snapshot_sources(src, actual_pin,
                                {name: part["commit"] for name, part in overlays.items()},
                                whitelist=src / "abi_symbollist.raw")
    if prepare:
        for name, part in overlays.items():
            pin_prepared_snapshot(src / name, part)
        pin_prepared_snapshot(src, snapshot)
    # Use the real reconstructed source revision, not the unpatched base
    # called the build tip and not an official Android Build number.
    suffix = f"-{platform}-{generation}-g{snapshot['commit'][:12]}"
    release = upstream_version + suffix + localversion
    if len(release) > 64:
        raise ValueError("Resolved KERNELRELEASE exceeds the UTS release limit")
    return {
        "kernel_release": release,
        "kbuild_localversion_file": suffix,
        "config_localversion": localversion,
        "kernel_version_after_stable_overlay": upstream_version,
        "android_common_branch": branch,
        "kmi_generation": int(generation),
        "prepared_source": snapshot,
        "prepared_component_sources": overlays,
        "stable_overlay_commit": lock["stable"]["commit"],
        "stable_overlay_tree": lock["stable"]["merged_tree"],
        "arm64_page_size": 4096,
        "official_android_build_number": None,
    }


def provenance(src, out, lock_path, prepare=False):
    info = release_identity(src, out, lock_path, prepare=prepare)
    suffix_file = out / "localversion.gki"
    stamp = out / "kernel-build-identity.json"
    for folder in (src, out):
        for entry in folder.glob("localversion*"):
            if not entry.name.endswith("~") and entry != suffix_file:
                raise ValueError(f"Unexpected additional kernel localversion: {entry.name}")
    expected = ((suffix_file, info["kbuild_localversion_file"] + "\n"),
                (stamp, json.dumps(info, indent=2, sort_keys=True) + "\n"))
    for path, body in expected:
        if path.is_symlink() or (path.exists() and not path.is_file()):
            raise ValueError(f"Unexpected path for {path.name}")
        if not path.exists() and prepare:
            with path.open("x") as target:
                target.write(body)
        if not path.is_file() or path.read_text() != body:
            raise ValueError(f"Incorrect or missing prepared {path.name}")
    return info


def require_module_release(vermagic, release, label):
    fields = vermagic.split()
    if not fields or fields[0] != release:
        raise ValueError(f"{label}: module release does not match Image release {release}: {vermagic!r}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare", action="store_true")
    parser.add_argument("src", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("lock", type=Path)
    args = parser.parse_args()
    print(provenance(args.src.resolve(), args.out.resolve(), args.lock.resolve(),
                     prepare=args.prepare)["kernel_release"])
