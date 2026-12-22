#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check deterministic release materialization and stale-module rejection offline."""
import json
import os
from pathlib import Path
import re
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))
from marble_release import local_git, provenance, require_module_release


def fails(call, message):
    try:
        call()
    except ValueError as e:
        assert message in str(e), str(e)
    else:
        raise AssertionError(message)


def seed(src, files):
    src.mkdir()
    local_git(src, "init", "-q")
    for name, contents in files.items():
        path = src / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)
    env = os.environ.copy()
    env.update(GIT_AUTHOR_DATE="@1710000000 +0000", GIT_COMMITTER_DATE="@1710000000 +0000",
               GIT_AUTHOR_NAME="Fixture", GIT_COMMITTER_NAME="Fixture",
               GIT_AUTHOR_EMAIL="fixture@example.invalid", GIT_COMMITTER_EMAIL="fixture@example.invalid")
    local_git(src, "add", "-A")
    local_git(src, "-c", "commit.gpgsign=false", "commit", "-qm", "fixture", env=env)
    return local_git(src, "rev-parse", "HEAD")


config = """CONFIG_ARM64=y
CONFIG_ARM64_4K_PAGES=y
CONFIG_LOCALVERSION="-Lazzyy-4k"
# CONFIG_LOCALVERSION_AUTO is not set
"""


def outdir(root, name, conf=config):
    p = root / name
    p.mkdir()
    (p / ".config").write_text(conf)
    return p


with tempfile.TemporaryDirectory(prefix="marble-release-test-") as tmp:
    root = Path(tmp)
    src = root / "src"
    original = seed(src, {
        "Makefile": "VERSION = 6\nPATCHLEVEL = 6\nSUBLEVEL = 164\nEXTRAVERSION =\n",
        "build.config.common": "KMI_GENERATION=8\nBRANCH=android15-6.6\n",
        "kernel/test.c": "/* original */\n",
        ".gitignore": "abi_symbollist.raw\n*.generated\n",
    })
    make = src/"Makefile"
    make.write_text(make.read_text().replace("164","165"))
    (src/"kernel/test.c").write_text("/* patched */\n")
    (src/"kernel/portable.c").write_text("/* added built source */\n")
    (src/"tools.generated").write_text("unrelated build output\n")
    (src/"abi_symbollist.raw").write_text("known_symbol\n")
    kernel_lock = root/"upstream-lock.json"
    rule = {"android_common_branch":"android15-6.6","kmi_generation":8,"arm64_page_size":4096}
    data = {"sources":{"kernel":{"revision":original}},"kernel_release_policy":rule,
            "stable":{"tag":"v6.6.165","commit":"fixture-stable","merged_tree":"fixture-tree"}}
    kernel_lock.write_text(json.dumps(data))
    out = outdir(root,"out")
    original_index = local_git(src,"write-tree")
    actual = provenance(src,out,kernel_lock,prepare=True)
    release, stamp = actual["kernel_release"], actual["prepared_source"]["commit"]
    assert re.fullmatch(r"6\.6\.165-android15-8-g[0-9a-f]{12}-Lazzyy-4k",release)
    assert actual["kbuild_localversion_file"] == f"-android15-8-g{stamp[:12]}"
    assert actual["config_localversion"] == "-Lazzyy-4k"
    assert stamp != original and stamp[:12] in release and actual["official_android_build_number"] is None
    assert local_git(src,"show",f"{stamp}:abi_symbollist.raw") == "known_symbol"
    assert local_git(src,"show",f"{stamp}:kernel/portable.c") == "/* added built source */"
    assert local_git(src,"ls-tree",stamp,"tools.generated") == ""
    assert local_git(src,"write-tree") == original_index and local_git(src,"rev-parse","HEAD") == original
    assert local_git(src,"rev-parse","refs/marble/prepared-source/"+stamp) == stamp
    assert actual == provenance(src,out,kernel_lock)
    assert actual == provenance(src,outdir(root,"repeat"),kernel_lock,prepare=True)

    tail = " SMP preempt mod_unload modversions aarch64"
    require_module_release(release+tail,release,"valid.ko")
    for stale in ("6.6.165-4k-marble-cos"+tail,release+"x"+tail,""):
        fails(lambda: require_module_release(stale,release,"stale.ko"),"does not match")

    (src/"kernel/test.c").write_text("/* different real overlay */\n")
    fails(lambda: provenance(src,out,kernel_lock),"Incorrect or missing prepared")
    later = provenance(src,outdir(root,"later"),kernel_lock,prepare=True)
    assert later["prepared_source"]["commit"] != stamp and later["kernel_release"] != release
    (out/"localversion.other").write_text("-refuse\n")
    fails(lambda: provenance(src,out,kernel_lock),"Unexpected additional kernel localversion")
    fails(lambda: provenance(src,outdir(root,"empty-lv",config.replace('LOCALVERSION="-Lazzyy-4k"','LOCALVERSION=""')),
                             kernel_lock,prepare=True),"CONFIG_LOCALVERSION")
    fails(lambda: provenance(src,outdir(root,"custom",config.replace('LOCALVERSION="-Lazzyy-4k"','LOCALVERSION="-custom"')),
                             kernel_lock,prepare=True),"CONFIG_LOCALVERSION")
    fails(lambda: provenance(src,outdir(root,"wrong-page",config.replace("4K_PAGES=y","16K_PAGES=y")),
                             kernel_lock,prepare=True),"CONFIG_ARM64_4K_PAGES")
    (src/"build.config.common").write_text("KMI_GENERATION=9\nBRANCH=android15-6.6\n")
    fails(lambda: provenance(src,outdir(root,"wrong-kmi"),kernel_lock,prepare=True),"recipe policy")
    (src/"build.config.common").write_text("KMI_GENERATION=8\nBRANCH=android15-6.6\n")

    nova = src/"Nova"
    nova_base = seed(nova,{"kernel/input.c":"/* component stock */\n"})
    (root/"nova-lock.json").write_text(json.dumps({"nova":{"revision":nova_base}}))
    (nova/"kernel/input.c").write_text("/* component prepared */\n")
    composed = provenance(src,outdir(root,"composed"),kernel_lock,prepare=True)
    part = composed["prepared_component_sources"]["Nova"]
    assert part["commit"] != nova_base
    assert local_git(nova,"show",f"{part['commit']}:kernel/input.c") == "/* component prepared */"
    entry = local_git(src,"ls-tree",composed["prepared_source"]["commit"],"Nova")
    assert entry.split() == ["160000","commit",part["commit"],"Nova"]
    assert local_git(nova,"rev-parse","HEAD") == nova_base
    assert composed == provenance(src,outdir(root,"nested-repeat"),kernel_lock,prepare=True)

print("PASS deterministic actual-source release, native and component overlays, and rejection of stale vermagic and conflicting inputs")
