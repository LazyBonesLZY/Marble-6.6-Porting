#!/usr/bin/env python3
"""Run the same tar/zstd + depmod + topology path as the build using synthetic ARM64 ELF modules."""
from hashlib import sha256
import json
from pathlib import Path
import struct
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

sys.path.insert(0, sys.argv[1])
from marble_early import create_early_archive, topological_load_order

RELEASE = "6.6.165-android15-8-g000000000000-4k"
META_NAMES = ("modules.dep", "modules.alias", "modules.softdep", "modules.load")


def make_synthetic_ko(stem: str, build_id: int) -> bytes:
    """Construct a minimal valid little-endian ARM64 ET_REL ELF64 .ko with .modinfo."""
    shstrtab = b"\0.shstrtab\0.modinfo\0"
    modinfo = (
        f"name={stem.replace('-', '_')}\0"
        f"vermagic={RELEASE} SMP preempt mod_unload modversions aarch64\0"
        f"description=synthetic-{build_id}\0"
    ).encode("ascii")
    pad1 = (-len(shstrtab)) & 7
    shstr_off = 64
    mod_off = shstr_off + len(shstrtab) + pad1
    pad2 = (-len(modinfo)) & 7
    shdr_off = mod_off + len(modinfo) + pad2

    ehdr = struct.pack(
        "<4sBBBB7xHHIQQQIHHHHHH",
        b"\x7fELF", 2, 1, 1, 0,
        1, 183, 1, 0, 0, shdr_off, 0, 64, 0, 0, 64, 3, 1,
    )
    shdr_null = struct.pack("<IIQQQQIIQQ", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    shdr_str = struct.pack("<IIQQQQIIQQ", 1, 3, 0, 0, shstr_off, len(shstrtab), 0, 0, 1, 0)
    shdr_mod = struct.pack("<IIQQQQIIQQ", 11, 1, 2, 0, mod_off, len(modinfo), 0, 0, 1, 0)
    return ehdr + shstrtab + (b"\0" * pad1) + modinfo + (b"\0" * pad2) + shdr_null + shdr_str + shdr_mod


def reject(call, error):
    try:
        call()
    except error:
        pass
    else:
        raise AssertionError(f"Expected failure: {error.__name__}")


# Verify topological_load_order hard-dep, softdep pre:, and cycle detection
order = topological_load_order(
    ["consumer.ko", "mid_mod.ko", "base_mod.ko"],
    {"consumer.ko": ["mid_mod.ko"], "mid_mod.ko": [], "base_mod.ko": []},
    {"mid-mod": ["base-mod"]},
)
assert order == ["base_mod.ko", "mid_mod.ko", "consumer.ko"]
reject(
    lambda: topological_load_order(
        ["a.ko", "b.ko"],
        {"a.ko": ["b.ko"], "b.ko": ["a.ko"]},
        {},
    ),
    ValueError,
)

manifest = json.loads(Path(sys.argv[2]).read_text())
names = [row["path"] for row in manifest["vendor_boot"]
         if row["path"].endswith(".ko") and row.get("payload_sha256")]
assert len(names) == len(set(names)) == 86
names.append("lib/modules/oplus_bsp_storage_io_metrics.ko")
assert len({Path(name).name for name in names}) == 87

with TemporaryDirectory(prefix="early-archive-fixture-") as work:
    w = Path(work)
    artifact_dir = w / "output"
    artifact_dir.mkdir()
    sysmap = w / "System.map"
    sysmap.write_text("ffffffc080000000 T _text\n", encoding="utf-8")
    verified = {}
    for i, relative in enumerate(names):
        name = Path(relative).name
        artifact = artifact_dir / name
        payload = make_synthetic_ko(Path(relative).stem, i)
        artifact.write_bytes(payload)
        verified[name] = artifact, sha256(payload).hexdigest()
    old = w / "early/lib/modules"
    old.mkdir(parents=True)
    old_files = {Path(names[0]).name: b"ordinary previous build\n", "old-only.ko": b"not in current manifest\n"}
    for name, payload in old_files.items():
        (old / name).write_bytes(payload)
    for count in (86, 87):
        output = artifact_dir / f"early-{count}.tar.zst"
        assert create_early_archive(w, output, names[:count], verified, RELEASE, sysmap) == count
        payloads = {}
        with subprocess.Popen(["zstd", "-qdc", "--", output], stdout=subprocess.PIPE) as proc:
            with tarfile.open(fileobj=proc.stdout, mode="r|") as bundle:
                for item in bundle:
                    if item.isfile():
                        assert item.name not in payloads
                        payloads[item.name] = bundle.extractfile(item).read()
                    else:
                        assert item.isdir()
            while proc.stdout.read(64 * 1024):
                pass
            assert proc.wait() == 0
        expected_kos = {f"early/{rel}": verified[Path(rel).name][0].read_bytes()
                        for rel in names[:count]}
        for mname in META_NAMES:
            assert f"early/lib/modules/{mname}" in payloads
        ko_payloads = {k: v for k, v in payloads.items() if k.endswith(".ko")}
        assert ko_payloads == expected_kos
        load_lines = payloads["early/lib/modules/modules.load"].decode("utf-8").splitlines()
        assert len(load_lines) == count and set(load_lines) == {Path(r).name for r in names[:count]}
    wrong = artifact_dir / "wrong.tar.zst"
    mismatch = dict(verified)
    first = Path(names[0]).name
    path, _ = mismatch[first]
    mismatch[first] = (path, "0" * 64)
    reject(lambda: create_early_archive(w, wrong, names[:2], mismatch, RELEASE, sysmap), ValueError)
    assert not wrong.exists()
    reject(lambda: create_early_archive(w, wrong, [names[0], names[0]], verified, RELEASE, sysmap), ValueError)
    assert not wrong.exists()
    reject(lambda: create_early_archive(w, wrong, ["lib/modules/not-built.ko"], verified, RELEASE, sysmap), ValueError)
    assert not wrong.exists()
    assert all((old / name).read_bytes() == payload for name, payload in old_files.items())
    assert not list(w.glob("marble-early-*"))
    print("86 and 87 regular members + depmod/load/topology checks verified; previous staging isolated; no missing/mismatch/duplicates")
