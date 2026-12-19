"""Build KernelPatch for the Nova variant and patch the kernel Image.

The image patch runs on the built Image before the certificate check, so the
certificate extracted from the patched Image is what the later module
signature verification uses. Rootless never runs this script.
"""
from hashlib import sha256
from pathlib import Path
import json
import os
import shutil
import subprocess
import sys
import time

repo = Path(__file__).resolve().parents[1]
lock = json.loads((repo / "config/nova-lock.json").read_text())["kernelpatch"]
root = Path(os.environ["RUNNER_TEMP"]) / "marble"
work = root / "kernelpatch"
image = root / "out" / "arch/arm64/boot/Image"


def run(*args, **kwargs):
    print("+", " ".join(str(a) for a in args), flush=True)
    subprocess.run(list(args), check=True, **kwargs)


def fetch(url, rev, dest):
    if dest.exists():
        shutil.rmtree(dest)
    run("git", "init", "-q", str(dest))
    for delay in (2, 8, 16):
        if subprocess.run(["git", "-C", str(dest), "fetch", "-q", "--depth=1",
                           "--no-tags", url, rev]).returncode == 0:
            break
        time.sleep(delay)
    else:
        raise RuntimeError(f"cannot fetch {url} {rev}")
    run("git", "-C", str(dest), "checkout", "-q", "--detach", rev)
    got = subprocess.check_output(["git", "-C", str(dest), "rev-parse", "HEAD"], text=True).strip()
    if got != rev:
        raise ValueError(f"{url}: {got} != {rev}")


def patch_kpimg_paging_trampoline(src: Path):
    """Make _paging_init's stack frame compiler-independent (fixed 96B asm).

    Upstream KernelPatch base/start.c hardcodes `add sp, x10, #0x280` and
    `ldp x25, x26, [x10, #64]` assuming GCC 13's 0x290 frame for _paging_init().
    GCC 15 compiles _paging_init() with a 0x2a0 frame and deferred x25/x26
    spills, corrupting SP by 16 bytes on return to setup_arch() and hanging at
    the bootloader logo. Wrapping _paging_init in a fixed 96-byte assembly
    trampoline in base/map1.S makes the tail-return exact across all compilers.
    """
    map1_s = src / "kernel/base/map1.S"
    map_c = src / "kernel/base/map.c"
    start_c = src / "kernel/base/start.c"

    map1_s.write_text(
        '/* SPDX-License-Identifier: GPL-2.0-or-later */\n'
        '.section .text\n'
        '.align 2\n'
        '.global _paging_init\n'
        '.type _paging_init, %function\n'
        '_paging_init:\n'
        '    hint #34 /* bti c */\n'
        '    stp x29, x30, [sp, #-96]!\n'
        '    mov x29, sp\n'
        '    stp x19, x20, [sp, #16]\n'
        '    stp x21, x22, [sp, #32]\n'
        '    stp x23, x24, [sp, #48]\n'
        '    stp x25, x26, [sp, #64]\n'
        '    stp x27, x28, [sp, #80]\n'
        '    sub sp, sp, #32\n'
        '    mov x0, sp\n'
        '    bl _paging_init_c\n'
        '    ldp x0, x1, [sp]\n'
        '    ldr x2, [sp, #16]\n'
        '    add sp, sp, #32\n'
        '    blr x2\n'
        '    brk #0\n'
    )

    mc = map_c.read_text()
    old_sig = "void __noinline _paging_init()"
    new_sig = "void __noinline _paging_init_c(uint64_t out[3])"
    old_call = "((start_f)start_va)(data->kimage_voffset, data->linear_voffset);"
    new_call = (
        "out[0] = data->kimage_voffset;\n"
        "    out[1] = data->linear_voffset;\n"
        "    out[2] = start_va;"
    )
    if old_sig not in mc or old_call not in mc:
        raise ValueError("Unexpected base/map.c layout for _paging_init trampoline")
    map_c.write_text(mc.replace(old_sig, new_sig, 1).replace(old_call, new_call, 1))

    sc = start_c.read_text()
    old_sp = '"add sp, x10, #0x280\\n"'
    new_sp = '"add sp, x10, #0x60\\n"'
    if old_sp not in sc:
        raise ValueError("Unexpected base/start.c tail-return sp offset")
    start_c.write_text(sc.replace(old_sp, new_sp, 1))


def main():
    src = work / "src"
    fetch(lock["url"], lock["revision"], src)
    patch_kpimg_paging_trampoline(src)
    kpimg = src / "kernel/kpimg"
    # Cross-build kpimg with the distro AArch64 toolchain. The plain gcc driver
    # emits a PIE/GOT object that the kernel image loader cannot patch in.
    run("make", "-C", str(src / "kernel"), "clean", "TARGET_COMPILE=aarch64-linux-gnu-",
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    run("make", "-C", str(src / "kernel"), "-j4", "kpimg",
        "TARGET_COMPILE=aarch64-linux-gnu-",
        "CC=aarch64-linux-gnu-gcc -fno-pic -fno-pie -fno-stack-protector",
        env={**os.environ, "SOURCE_DATE_EPOCH": os.environ.get("SOURCE_DATE_EPOCH", "1795089600")})
    if not kpimg.is_file():
        raise ValueError("kpimg build produced no output")
    disasm = subprocess.check_output(
        ["aarch64-linux-gnu-objdump", "-d", "--disassemble=_paging_init",
         str(src / "kernel/kpimg.elf")],
        text=True,
    )
    if "stp\tx29, x30, [sp, #-96]!" not in disasm or "blr\tx2" not in disasm:
        raise ValueError(f"Unexpected _paging_init trampoline disassembly:\n{disasm}")

    tools = work / "kptools"
    run("cmake", "-S", str(src / "tools"), "-B", str(tools), "-DCMAKE_BUILD_TYPE=Release")
    run("cmake", "--build", str(tools), "-j4")
    kptools = tools / "kptools"
    if not kptools.is_file():
        raise ValueError("kptools build produced no output")

    before = sha256(image.read_bytes()).hexdigest()
    patched = work / "Image.patched"
    if patched.exists():
        patched.unlink()
    # No superkey: predata_init() generates a random one at boot. The SukiSU
    # KPM channel authenticates only on the magic tags and EL1h pstate, so a
    # preset key would add a static secret without any benefit.
    run(kptools, "-p", "-i", image, "-k", kpimg, "-o", patched)
    report = subprocess.check_output([str(kptools), "-l", "-i", str(patched)], text=True)
    if "patched=true" not in report:
        raise ValueError(report)
    if "version=0xe00" not in report or "arch=arm64" not in report:
        raise ValueError(report)
    os.replace(patched, image)
    after = sha256(image.read_bytes()).hexdigest()
    if before == after:
        raise ValueError("Image unchanged by KernelPatch")
    for line in report.splitlines():
        if line.startswith(("banner=", "patched=", "version=", "config=", "arch=")):
            print(line)
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
        print("## KernelPatch\n", file=summary)
        print(f"- kpimg {lock['version']} ({lock['image_version']}) from `{lock['revision'][:12]}`",
              file=summary)
        print(f"- Image sha256 before: `{before}`", file=summary)
        print(f"- Image sha256 after: `{after}`", file=summary)
    print("Image sha256 before:", before)
    print("Image sha256 after:", after)
    return 0


if __name__ == "__main__":
    if sys.argv[1:]:
        raise SystemExit("unexpected arguments")
    raise SystemExit(main())
