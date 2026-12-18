#!/usr/bin/env python3
"""Run the same tar/zstd path as the build using only synthetic module bytes."""
from hashlib import sha256
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess
import sys
import tarfile

sys.path.insert(0, sys.argv[1])
from marble_early import create_early_archive

def reject(call, error):
    try:
        call()
    except error:
        pass
    else:
        raise AssertionError(f"Expected failure: {error.__name__}")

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
    verified = {}
    for i, relative in enumerate(names):
        name = Path(relative).name
        artifact = artifact_dir / name
        payload = f"synthetic file {i} from current build\n".encode()
        artifact.write_bytes(payload)
        verified[name] = artifact, sha256(payload).hexdigest()
    old = w / "early/lib/modules"
    old.mkdir(parents=True)
    old_files = {Path(names[0]).name: b"ordinary previous build\n", "old-only.ko": b"not in current manifest\n"}
    for name, payload in old_files.items():
        (old / name).write_bytes(payload)
    outputs = []
    for count in (86, 87):
        output = artifact_dir / f"early-{count}.tar.zst"
        assert create_early_archive(w, output, names[:count], verified) == count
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
        assert payloads == {f"early/{rel}": verified[Path(rel).name][0].read_bytes()
                            for rel in names[:count]}
        old_digest = sha256(output.read_bytes()).hexdigest()
        reject(lambda: create_early_archive(w, output, names[:count], verified), FileExistsError)
        assert sha256(output.read_bytes()).hexdigest() == old_digest
        outputs.append(count)
    wrong = artifact_dir / "wrong.tar.zst"
    mismatch = dict(verified)
    first = Path(names[0]).name
    path, _ = mismatch[first]
    mismatch[first] = (path, "0" * 64)
    reject(lambda: create_early_archive(w, wrong, names[:2], mismatch), ValueError)
    assert not wrong.exists()
    reject(lambda: create_early_archive(w, wrong, [names[0], names[0]], verified), ValueError)
    assert not wrong.exists()
    reject(lambda: create_early_archive(w, wrong, ["lib/modules/not-built.ko"], verified), ValueError)
    assert not wrong.exists()
    assert all((old / name).read_bytes() == payload for name, payload in old_files.items())
    assert not list(w.glob("marble-early-*"))
    print("86 and 87 regular members with matching digests; previous staging isolated; no overwrite/missing/mismatch/duplicates")
