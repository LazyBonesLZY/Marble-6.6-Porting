#!/usr/bin/env python3
"""Exercise real ARM64 BTF with two tiny ELF fixtures. No loading or signing."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))
from marble_btf import module_btf_sha256, require_image_btf, require_rootless_btf_config

llvm, pahole = (Path(p).resolve() for p in sys.argv[1:])
present = {"CONFIG_DEBUG_INFO_BTF=y", "CONFIG_DEBUG_INFO_BTF_MODULES=y"}
for policy in (set(), {"# CONFIG_MODULE_ALLOW_BTF_MISMATCH is not set"},
                {"CONFIG_MODULE_ALLOW_BTF_MISMATCH=y"}):
    require_rootless_btf_config(present | policy)


def reject(check, *args):
    try:
        check(*args)
    except ValueError:
        return
    raise AssertionError(f"Expected {check.__name__} to reject")


reject(require_rootless_btf_config, set())
reject(require_rootless_btf_config, {"CONFIG_DEBUG_INFO_BTF=y"})
env = os.environ | {"LLVM_OBJCOPY": str(llvm / "llvm-objcopy")}
link = """
ENTRY(_text)
SECTIONS {
 . = 0x10000;
 .text : { _text = .; *(.text) }
 .BTF : { __start_BTF = .; KEEP(*(.BTF)) __stop_BTF = .; }
 .data : { *(.data*) }
 .bss : { *(.bss*) }
 /DISCARD/ : { *(.comment) *(.eh_frame) *(.note*) }
}
"""
base = "struct fixture_base { unsigned int id; unsigned long stamp; };"
with tempfile.TemporaryDirectory(prefix="marble-btf-elf-") as temp:
    t = Path(temp)

    def run(*args):
        return subprocess.check_output(args, cwd=t, env=env)

    def compile_c(name, text):
        (t / (name + ".c")).write_text(text)
        run(llvm / "clang", "--target=aarch64-linux-gnu", "-ffreestanding", "-gdwarf-5",
            "-O1", "-c", name + ".c", "-o", name + ".o")

    compile_c("base", base + """
        volatile struct fixture_base a = {4, 7};
        unsigned int fixture_entry(void) { return a.id; }
    """)
    (t / "fixture.lds").write_text(link)
    run(llvm / "ld.lld", "--build-id=none", "-T", "fixture.lds", "base.o", "-o", "no-btf")
    run(pahole, "-J", "--btf_encode_detached=base.btf", "no-btf")
    (t / "embed.s").write_text('.section .BTF,"a",%progbits\n.incbin "base.btf"\n')
    run(llvm / "clang", "--target=aarch64-linux-gnu", "-c", "embed.s", "-o", "embed.o")
    run(llvm / "ld.lld", "--build-id=none", "-T", "fixture.lds", "base.o", "embed.o", "-o", "elf")
    run(llvm / "llvm-objcopy", "-O", "binary", "-S", "elf", "raw")
    symbols = run(llvm / "llvm-nm", "-n", "elf")
    (t / "System.map").write_bytes(symbols)
    require_image_btf(t / "elf", t / "raw", t / "System.map")
    # Change a byte in the type data (not the leading fixture text).
    blob = bytearray((t / "raw").read_bytes())
    start = blob.index((t / "base.btf").read_bytes())
    blob[start + 8] ^= 1
    (t / "different").write_bytes(blob)
    reject(require_image_btf, t / "elf", t / "different", t / "System.map")
    reject(require_image_btf, t / "no-btf", t / "raw", t / "System.map")
    compile_c("module", base + """
        struct fixture_module { struct fixture_base prior; unsigned int count; };
        volatile struct fixture_module b = {{4, 7}, 2};
        unsigned int fixture_query(void) { return b.prior.id + b.count; }
    """)
    reject(module_btf_sha256, t / "module.o")
    run(pahole, "-J", "--btf_base", "elf", "module.o")
    assert b"struct fixture_module" in run(pahole, "-F", "btf", "--btf_base", "elf",
                                          "-C", "fixture_module", "module.o")
    run(llvm / "llvm-strip", "--strip-debug", "-o", "strip.o", "module.o")
    assert module_btf_sha256(t / "module.o") == module_btf_sha256(t / "strip.o")
print("ARM64 Image/Base .BTF bytes, split decode and strip checked; no missing or stale type data")
