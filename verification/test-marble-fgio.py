#!/usr/bin/env python3
"""Static/host verification for the bounded Marble foreground-I/O patches."""
from pathlib import Path
import hashlib
import os
import subprocess
import sys

repo = Path(__file__).resolve().parents[1]
env_clean = os.environ.get("MARBLE_CLEAN_KERNEL_SRC")
if len(sys.argv) > 1:
    clean = Path(sys.argv[1]).resolve()
elif env_clean:
    clean = Path(env_clean).resolve()
else:
    raise SystemExit("usage: test-marble-fgio.py <clean_kernel_src> [patched_kernel_src]")
staged = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
patch_dir = repo / "patches/kernel"
patches = sorted(patch_dir.glob("marble-oplus-fgio-*.patch"))
assert len(patches) == 3, patches

subprocess.run(["git", "-C", str(clean), "apply", "--check", *map(str, patches)], check=True)

# Inspect the already patched tree when supplied; apply-check above remains against
# the clean merge source and accepts the three patches only in dependency order.
if staged is None:
    print("PASS: sequential apply-check")
    raise SystemExit(0)
src = staged
bio = (src / "block/oplus_wq_dynamic_priority.c").read_text()
bfq = (src / "block/bfq-iosched.c").read_text()
verity = (src / "drivers/md/dm-verity-target.c").read_text()
loop = (src / "drivers/block/loop.c").read_text()

# The source tree itself is the post-patch checkout when this is run after apply.
for text in (bio, bfq, verity, loop):
    assert "BIO_MARBLE_FG" in text or "kverityd-fg" in text or "loop_pick_read" in text
assert "bio_blkcg_css(bio)" in bio
assert "owner == cset->subsys[io_cgrp_id]" in bio
assert "bio_sectors(bio) > 64" in bio
assert "REQ_RAHEAD | REQ_BACKGROUND | REQ_SWAP" in bio
assert "bfqd->fg_inject_debt" in bfq
assert "same actuator" in bfq
assert "kverityd-fg" in verity and "WQ_MEM_RECLAIM" in verity
assert "if (v->fg_verify_wq)" in verity
assert "LO_FLAGS_READ_ONLY" in loop and "list_is_singular" in loop

# No source patch is allowed to touch Xiaomi/security-control areas.
for patch in patches:
    changed = subprocess.check_output(["git", "-C", str(src), "apply", "--numstat", str(patch)], text=True)
    assert not any(x in changed for x in ("xiaomi", "secureguard", "security/", "drivers/power")), changed

manifest = {}
for patch in patches:
    manifest[patch.name] = hashlib.sha256(patch.read_bytes()).hexdigest()
print("PASS: apply-check, bounded foreground markers, BFQ fairness guards, verity fallback, loop FIFO guard")
for name, digest in manifest.items():
    print(f"{name}: {digest}")
