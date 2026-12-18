"""Archive exactly the already-verified early modules for one build."""
from hashlib import file_digest
import os
from pathlib import Path, PurePosixPath
import subprocess
import tarfile
from tempfile import TemporaryDirectory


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


def create_early_archive(workspace, output, paths, verified):
    """Archive trusted relative names and digests; never reuse a previous staging tree."""
    if not paths:
        raise ValueError("Missing early module entries")
    expected = {}
    source_files = {}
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
        expected[name] = digest
        source_files[name] = source
    with TemporaryDirectory(prefix="marble-early-", dir=workspace) as work:
        stage = Path(work)
        (stage / "early/lib/modules").mkdir(parents=True)
        for name, source in source_files.items():
            os.link(source, stage / name)
        packed = stage / "early.tar.zst"
        subprocess.run(["tar", "--hard-dereference", "-I", "zstd -T2 -3",
                        "-cf", packed, "--", "early"], cwd=stage, check=True)
        _verify_archive(packed, expected)
        os.link(packed, output)
    return len(expected)
