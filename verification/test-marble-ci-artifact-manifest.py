#!/usr/bin/env python3
"""Check downloaded CI artifacts against production SHA256SUMS using fake contents."""
import ast
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tempfile

root = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]
workflow = (root / ".github/workflows/build-marble-66.yml").read_text()
title = "\n      - name: Upload Image, module archive and build metadata\n"
assert workflow.count(title) == 1
step = workflow.split(title, 1)[1].split("\n      - ", 1)[0].splitlines()
assert "          include-hidden-files: true" in step
prefix = "            ${{ runner.temp }}/marble/artifacts/"
paths = []
for row in step[step.index("          path: |") + 1:]:
    if not row.startswith("            "):
        break
    assert row.startswith(prefix), row
    name = row.removeprefix(prefix)
    rel = PurePosixPath(name)
    assert not rel.is_absolute() and rel.as_posix() == name and ".." not in rel.parts
    assert not any(ch in name for ch in "*?[]")
    paths.append(name)
assert len(paths) == len(set(paths))

source = root / "ci/marble-verify.py"
stmt = ast.parse(source.read_text()).body[-1]
assert isinstance(stmt, ast.With) and len(stmt.items) == 1
assert ast.unparse(stmt.items[0].context_expr) == "(dest / 'SHA256SUMS').open('w')"
emit_manifest = compile(ast.Module(body=[stmt], type_ignores=[]), str(source), "exec")
# Public artifact paths only; these fixtures contain no authentic payload or key.
fixture_names = {
    "dtbo.img", "early.tar.zst", "Image", ".config", "System.map", "Module.symvers",
    "modules.tar.zst", "modules.sha256", "certs/signing_key.x509",
    "verified-modules.tsv", "kernel.release", "kernel-build-identity.json",
}
with tempfile.TemporaryDirectory(prefix="marble-ci-manifest-fixture-") as temp:
    staged, received = Path(temp) / "artifacts", Path(temp) / "downloaded"
    for name in sorted(fixture_names):
        f = staged / name
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_bytes(f"Synthetic artifact, not deployable: {name}\n".encode())
    (staged / "modules").mkdir()  # Not a separate upload or checksum target.
    exec(emit_manifest, {"dest": staged})
    lines = (staged / "SHA256SUMS").read_text().splitlines()
    named = {line.split(None, 1)[1] for line in lines}
    assert len(named) == len(lines) and named == fixture_names
    required = named | {"SHA256SUMS"}
    publish_set = set(paths)
    assert publish_set == required, (
        f"missing uploads: {sorted(required - publish_set)}; "
        f"extra uploads: {sorted(publish_set - required)}"
    )
    for name in paths:
        f = received / name
        f.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(staged / name, f)
    cmd = ["sha256sum", "-c", "--strict", "SHA256SUMS"]
    good = subprocess.run(cmd, cwd=received, check=True, capture_output=True, text=True)
    assert good.stdout.count(": OK") == len(fixture_names)
    (received / "kernel.release").write_text("fixture changed\n")
    bad = subprocess.run(cmd, cwd=received, capture_output=True, text=True)
    assert bad.returncode != 0 and "kernel.release: FAILED" in bad.stdout
print(f"{len(fixture_names)} checksummed fixtures, {len(paths)} uploaded paths; changed bytes rejected")
