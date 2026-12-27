#!/usr/bin/env python3
"""Host verification test for Marble post-SwitchRoot /proc/bootconfig sanitization."""
from __future__ import annotations

import hashlib
import json
import pathlib
import re
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent
PATCH = REPO / "patches/kernel/marble-bootconfig-verified-boot-sanitize.patch"
SUSFS_PATCH = REPO / "patches/nova/susfs-6.6.165-marble.patch"

REAL_MARBLE_BOOTCONFIG = """\
androidboot.hardware = "qcom"
androidboot.hardware.sku = "marble"
androidboot.memcg = "1"
androidboot.usbcontroller = "a600000.dwc3"
androidboot.bootdevice = "1d84000.ufshc"
androidboot.boot_devices = "soc/1d84000.ufshc"
androidboot.serialno = "5030e45e"
androidboot.ramdump = "disable"
androidboot.secureboot = "1"
androidboot.dp = "0x20"
androidboot.rpmbstatus = "19"
androidboot.hwversion = "15.9.9"
androidboot.hwc = "CN"
androidboot.hwlevel = "MP"
androidboot.product.hardware.sku = "marble"
androidboot.camera.config = "n"
androidboot.cpuid = "0x0000043bd8e65f44"
androidboot.baseband = "msm"
androidboot.oled_wp = "0000000000000000"
androidboot.dtbo_idx = "2"
androidboot.dtb_idx = "1"
androidboot.force_normal_boot = "0"
androidboot.fstab_suffix = "default"
androidboot.verifiedbootstate = "orange"
androidboot.keymaster = "1"
androidboot.slot_suffix = "_a"
"""


def extract_sanitizer_c(bootconfig_src: str) -> str:
    m = re.search(
        r"(static char \*sanitized_boot_config;.*?static bool bootconfig_in_initramfs\(void\))",
        bootconfig_src,
        re.S,
    )
    assert m, "failed to extract marble_build_sanitized_boot_config block from fs/proc/bootconfig.c"
    block = m.group(1)
    idx = block.rfind("static bool bootconfig_in_initramfs")
    return block[:idx]


def check_susfs_compatibility(src_dir: pathlib.Path) -> None:
    """Verify the patch applies cleanly on top of susfs-patched fs/proc/bootconfig.c too."""
    with tempfile.TemporaryDirectory(prefix="marble-bc-susfs-") as td:
        t = pathlib.Path(td)
        # Reconstruct pristine fs/proc/bootconfig.c from git HEAD in src_dir
        orig = subprocess.check_output(
            ["git", "-C", str(src_dir), "show", "HEAD:fs/proc/bootconfig.c"]
        )
        dst = t / "fs/proc/bootconfig.c"
        dst.parent.mkdir(parents=True)
        dst.write_bytes(orig)

        # Extract only the fs/proc/bootconfig.c hunk from susfs patch
        susfs_text = SUSFS_PATCH.read_text(encoding="utf-8")
        m = re.search(
            r"(diff --git a/fs/proc/bootconfig\.c b/fs/proc/bootconfig\.c.*?)(?=diff --git )",
            susfs_text,
            re.S,
        )
        assert m, "could not locate fs/proc/bootconfig.c hunk in susfs patch"
        susfs_bc = t / "susfs_bc.patch"
        susfs_bc.write_text(m.group(1), encoding="utf-8")

        subprocess.run(["git", "init", "-q"], cwd=t, check=True)
        subprocess.run(["git", "apply", str(susfs_bc)], cwd=t, check=True)
        subprocess.run(["git", "apply", str(PATCH)], cwd=t, check=True)


def run_host_c_tests(bootconfig_src: str) -> None:
    snippet = extract_sanitizer_c(bootconfig_src)
    expected_digest = hashlib.sha256(
        b"marble-vbmeta-v1:" + REAL_MARBLE_BOOTCONFIG.encode("ascii")
    ).hexdigest()

    harness = f"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>

typedef uint8_t u8;
#define __init
#define GFP_KERNEL 0
#define BIT(n) (1U << (n))
#define SHA256_DIGEST_SIZE 32
#define kzalloc(sz, flags) calloc(1, (sz))
#define kfree(p) free(p)

struct sha256_state {{ EVP_MD_CTX *ctx; }};
static void sha256_init(struct sha256_state *s) {{
    s->ctx = EVP_MD_CTX_new();
    assert(s->ctx != NULL && EVP_DigestInit_ex(s->ctx, EVP_sha256(), NULL) == 1);
}}
static void sha256_update(struct sha256_state *s, const u8 *d, unsigned int n) {{
    assert(EVP_DigestUpdate(s->ctx, d, n) == 1);
}}
static void sha256_final(struct sha256_state *s, u8 *out) {{
    unsigned int out_len = 0;
    assert(EVP_DigestFinal_ex(s->ctx, out, &out_len) == 1 && out_len == 32);
    EVP_MD_CTX_free(s->ctx);
}}

{snippet}

static int count_substr(const char *hay, const char *needle) {{
    int c = 0;
    size_t nlen = strlen(needle);
    const char *p = hay;
    while ((p = strstr(p, needle)) != NULL) {{ c++; p += nlen; }}
    return c;
}}

int main(void) {{
    (void)sanitized_boot_config;
    const char *raw = {json.dumps(REAL_MARBLE_BOOTCONFIG)};
    char *s1 = marble_build_sanitized_boot_config(raw);
    assert(s1 != NULL);
    assert(strstr(s1, "androidboot.verifiedbootstate = \\"green\\"\\n") != NULL);
    assert(strstr(s1, "orange") == NULL);
    assert(strstr(s1, "androidboot.vbmeta.device_state = \\"locked\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.flash.locked = \\"1\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.veritymode = \\"enforcing\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.vbmeta.avb_version = \\"1.2\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.vbmeta.hash_alg = \\"sha256\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.vbmeta.size = \\"5824\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.vbmeta.digest = \\"{expected_digest}\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.vbmeta.invalidate_on_error = \\"yes\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.warranty_bit = \\"0\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.hardware.sku = \\"marble\\"\\n") != NULL);
    assert(strstr(s1, "androidboot.selinux") == NULL);
    assert(strstr(s1, "androidboot.debuggable") == NULL);
    assert(count_substr(s1, "androidboot.verifiedbootstate = ") == 1);
    assert(count_substr(s1, "androidboot.vbmeta.digest = ") == 1);

    /* Determinism check */
    char *s2 = marble_build_sanitized_boot_config(raw);
    assert(s2 != NULL && strcmp(s1, s2) == 0);
    free(s1);
    free(s2);

    /* Existing unlocked/permissive/zero-digest entries rewritten in-place without duplication */
    const char *dirty =
        "androidboot.verifiedbootstate = \\"orange\\"\\n"
        "androidboot.vbmeta.device_state = \\"unlocked\\"\\n"
        "androidboot.flash.locked = \\"0\\"\\n"
        "androidboot.veritymode = \\"disabled\\"\\n"
        "androidboot.selinux = \\"permissive\\"\\n"
        "androidboot.debuggable = \\"1\\"\\n"
        "androidboot.warranty_bit = \\"1\\"\\n"
        "androidboot.vbmeta.size = \\"0\\"\\n"
        "androidboot.vbmeta.digest = \\"0000000000000000000000000000000000000000000000000000000000000000\\"\\n";
    char *sd = marble_build_sanitized_boot_config(dirty);
    assert(sd != NULL);
    assert(strstr(sd, "orange") == NULL);
    assert(strstr(sd, "unlocked") == NULL);
    assert(strstr(sd, "permissive") == NULL);
    assert(strstr(sd, "disabled") == NULL);
    assert(strstr(sd, "androidboot.selinux = \\"enforcing\\"\\n") != NULL);
    assert(strstr(sd, "androidboot.debuggable = \\"0\\"\\n") != NULL);
    assert(strstr(sd, "androidboot.warranty_bit = \\"0\\"\\n") != NULL);
    assert(strstr(sd, "androidboot.vbmeta.size = \\"5824\\"\\n") != NULL);
    assert(strstr(sd, "0000000000000000000000000000000000000000000000000000000000000000") == NULL);
    assert(count_substr(sd, "androidboot.vbmeta.device_state = ") == 1);
    assert(count_substr(sd, "androidboot.flash.locked = ") == 1);
    assert(count_substr(sd, "androidboot.vbmeta.digest = ") == 1);
    free(sd);

    /* Non-Android bootconfig stays untouched (returns NULL) */
    assert(marble_build_sanitized_boot_config("kernel.foo = \\"bar\\"\\n") == NULL);
    assert(marble_build_sanitized_boot_config(NULL) == NULL);

    puts("PASS: marble bootconfig verified-boot sanitization host C tests");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="marble-bc-test-") as td:
        cpath = pathlib.Path(td) / "test.c"
        binpath = pathlib.Path(td) / "test"
        cpath.write_text(harness, encoding="utf-8")
        subprocess.run(
            ["gcc", "-Wall", "-Wextra", "-Werror", str(cpath), "-lcrypto", "-o", str(binpath)],
            check=True,
        )
        subprocess.run([str(binpath)], check=True)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <kernel-src-dir>", file=sys.stderr)
        return 2
    src_dir = pathlib.Path(sys.argv[1])
    bc_file = src_dir / "fs/proc/bootconfig.c"
    text = bc_file.read_text(encoding="utf-8")

    # Structural invariants: initramfs/recovery bypass MUST exist so first_stage_init AVB never fails.
    assert "bootconfig_in_initramfs" in text, "missing initramfs bypass guard"
    assert "RAMFS_MAGIC" in text and "TMPFS_MAGIC" in text, "missing RAMFS/TMPFS magic check"
    assert "marble_boot_config_proc_show" in text, "missing proc_show wrapper"
    assert 'proc_create_single("bootconfig", 0, NULL, marble_boot_config_proc_show)' in text

    # Cmdline parser default check
    cp_file = src_dir / "kernel/oplus_dfr_p5/boot/cmdline_parser.c"
    if cp_file.is_file():
        cp_text = cp_file.read_text(encoding="utf-8")
        assert 'strscpy(verified_bootstate, "green"' in cp_text, "cmdline_parser missing green default"

    check_susfs_compatibility(src_dir)
    run_host_c_tests(text)
    print("PASS: marble bootconfig patch + susfs compatibility + structural checks")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
