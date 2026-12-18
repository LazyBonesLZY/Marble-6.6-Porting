#!/usr/bin/env python3
"""Host-check the native provider callbacks using a system libzstd."""
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

kernel = Path(sys.argv[1]).resolve()
def file(name):
    return (kernel / name).read_text()

def function(source, name):
    match = re.search(r"^[^\n]+\b" + name + r"\([^;{}]*?\n\{.*?^\}",
                      source, re.M | re.S)
    if not match:
        raise ValueError(name)
    return match.group()

def array(source, name):
    match = re.search(r"^[^\n]+\b" + name + r"\[\] = \{.*?^\};", source, re.M | re.S)
    if not match:
        raise ValueError(name)
    return match.group()

provider = re.sub(r"(?m)^#include .*\n", "", file("crypto/zstd.c"))
zcomp = file("drivers/block/zram/zcomp.c")
testmgr = file("crypto/testmgr.c")
assert '.alg = "zstdn"' in testmgr and ".test = alg_test_comp" in testmgr
comp = file("lib/zstd/zstd_compress_module.c")
decomp = file("lib/zstd/zstd_decompress_module.c")
wrappers = [
    function(comp, "zstd_cctx_init"),
    function(comp, "zstd_get_params"),
    function(comp, "zstd_cctx_workspace_bound"),
    function(comp, "zstd_init_cctx"),
    function(comp, "zstd_compress_cctx"),
    function(decomp, "zstd_is_error"),
    function(decomp, "zstd_dctx_workspace_bound"),
    function(decomp, "zstd_init_dctx"),
    function(decomp, "zstd_decompress_dctx"),
]
shim = r"""
#define _GNU_SOURCE
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#define CONFIG_CRYPTO_OPLUS_ZSTDN 1
#define CONFIG_CRYPTO_ZSTD 1
#define IS_ENABLED(x) (x)
#define CRYPTO_ALG_TYPE_COMPRESS 2
#define PAGE_SIZE 4096
#define GFP_KERNEL 0
#define __init
#define __exit
#define MODULE_LICENSE(s)
#define MODULE_ALIAS_CRYPTO(s)
#define MODULE_DESCRIPTION(s)
#define THIS_MODULE NULL
#define subsys_initcall(f)
#define module_exit(f)
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define ZSTD_FORWARD_IF_ERR(expr) do { size_t code = (expr); if (ZSTD_isError(code)) return code; } while (0)

typedef uint8_t u8;
typedef ZSTD_CCtx zstd_cctx;
typedef ZSTD_DCtx zstd_dctx;
typedef ZSTD_parameters zstd_parameters;
typedef ZSTD_compressionParameters zstd_compression_parameters;

static int last_level;
static ZSTD_parameters observed_get_params(int level, unsigned long long size, size_t dict_size)
{
    last_level = level;
    return ZSTD_getParams(level, size, dict_size);
}
#define ZSTD_getParams observed_get_params

static int fail_alloc = -1, allocated;
static void *vzalloc(size_t size)
{
    if (fail_alloc == 0)
        return NULL;
    if (fail_alloc > 0)
        fail_alloc--;
    void *p = calloc(1, size);
    assert(p);
    allocated++;
    return p;
}
static void vfree(void *p)
{
    if (p) {
        assert(allocated > 0);
        allocated--;
        free(p);
    }
}
#define kzalloc(size, flags) vzalloc(size)
#define kfree(p) vfree(p)
#define kfree_sensitive(p) vfree(p)

struct crypto_tfm { void *ctx; };
struct crypto_scomp { unsigned int dummy; };
static void *crypto_tfm_ctx(struct crypto_tfm *tfm) { return tfm->ctx; }

struct crypto_alg {
    const char *cra_name, *cra_driver_name;
    int cra_flags;
    size_t cra_ctxsize;
    void *cra_module;
    int (*cra_init)(struct crypto_tfm *);
    void (*cra_exit)(struct crypto_tfm *);
    struct {
        struct {
            int (*coa_compress)(struct crypto_tfm *, const u8 *, unsigned int, u8 *, unsigned int *);
            int (*coa_decompress)(struct crypto_tfm *, const u8 *, unsigned int, u8 *, unsigned int *);
        } compress;
    } cra_u;
};
struct scomp_alg {
    void *(*alloc_ctx)(struct crypto_scomp *);
    void (*free_ctx)(struct crypto_scomp *, void *);
    int (*compress)(struct crypto_scomp *, const u8 *, unsigned int, u8 *, unsigned int *, void *);
    int (*decompress)(struct crypto_scomp *, const u8 *, unsigned int, u8 *, unsigned int *, void *);
    struct { const char *cra_name, *cra_driver_name; void *cra_module; } base;
};
static const char *fail_comp, *fail_scomp;
static struct crypto_alg *registered[2];
static struct scomp_alg *registered_sync[2];
static size_t name_index(const char *name)
{
    if (!strcmp(name, "zstd")) return 0;
    if (!strcmp(name, "zstdn")) return 1;
    abort();
}
static int crypto_register_alg(struct crypto_alg *a)
{
    const size_t index = name_index(a->cra_name);
    if (a->cra_name == fail_comp) return -EEXIST;
    assert(!registered[index]);
    registered[index] = a;
    return 0;
}
static void crypto_unregister_alg(struct crypto_alg *a)
{
    const size_t index = name_index(a->cra_name);
    assert(registered[index] == a);
    registered[index] = NULL;
}
static int crypto_register_scomp(struct scomp_alg *a)
{
    const size_t index = name_index(a->base.cra_name);
    if (a->base.cra_name == fail_scomp) return -EIO;
    assert(!registered_sync[index]);
    registered_sync[index] = a;
    return 0;
}
static void crypto_unregister_scomp(struct scomp_alg *a)
{
    const size_t index = name_index(a->base.cra_name);
    assert(registered_sync[index] == a);
    registered_sync[index] = NULL;
}
static int crypto_has_comp(const char *name, uint32_t unused_type, uint32_t unused_mask)
{
    if (strcmp(name, "zstd") && strcmp(name, "zstdn")) return 0;
    return !!registered[name_index(name)];
}
#define scnprintf snprintf
"""

main = r"""
struct comp_testvec {
    int inlen, outlen;
    const char *input, *output;
};

/* Native testmgr vectors follow here. */
"""

cases = r"""
static void payload(u8 *buf, unsigned int n, unsigned int style)
{
    uint32_t x = 934921u;
    for (unsigned int j = 0; j < n; j++) {
        x = 1664525u * x + 1013904223u;
        switch (style) {
        case 0: buf[j] = 0; break;
        case 1: buf[j] = j; break;
        case 2: buf[j] = x >> 24; break;
        case 3: buf[j] = j % 64 < 8 ? x >> 24 : 7; break;
        case 4: buf[j] = (j * j + 23 * j) & 0xff; break;
        case 5: buf[j] = j % 5 == 0 ? x >> 24 : 255; break;
        case 6: buf[j] = j / 23; break;
        default: buf[j] = ((x >> 23) & 3) + 'A'; break;
        }
    }
}
static void run_provider(size_t n, int level)
{
    unsigned int len;
    struct crypto_alg *a = registered[n];
    struct scomp_alg *s = registered_sync[n];
    struct crypto_tfm tfm = {calloc(1, a->cra_ctxsize)};
    struct crypto_scomp stfm = {0};
    assert(tfm.ctx);
    assert(!a->cra_init(&tfm) && last_level == level);
    void *sc = s->alloc_ctx(&stfm);
    assert(!IS_ERR(sc) && last_level == level);
    const unsigned int sizes[] = {0, 1, 64, 4096, 16384, 65536};
    u8 raw[65536], result[65536], packed[131072];
    for (size_t i = 0; i < ARRAY_SIZE(sizes); i++) {
        for (unsigned int j = 0; j < 8; j++) {
            unsigned int src_len = sizes[i];
            payload(raw, src_len, j);
            for (int sync = 0; sync <= 1; sync++) {
                len = sizeof(packed);
                int ret = sync ? s->compress(&stfm, raw, src_len, packed, &len, sc) :
                                 a->cra_u.compress.coa_compress(&tfm, raw, src_len, packed, &len);
                assert(!ret && last_level == level);
                assert(ZSTD_getFrameContentSize(packed, len) == src_len);
                assert(ZSTD_decompress(result, sizeof(result), packed, len) == src_len);
                assert(!memcmp(raw, result, src_len));
                unsigned int out_len = sizeof(result);
                ret = sync ? a->cra_u.compress.coa_decompress(&tfm, packed, len, result, &out_len) :
                             s->decompress(&stfm, packed, len, result, &out_len, sc);
                assert(!ret && out_len == src_len && !memcmp(raw, result, out_len));

                unsigned int short_len = 1;
                ret = sync ? s->compress(&stfm, raw, src_len, packed, &short_len, sc) :
                             a->cra_u.compress.coa_compress(&tfm, raw, src_len, packed, &short_len);
                assert(ret == -EINVAL && short_len == 1);
            }
        }
    }
    for (size_t i = 0; i < ARRAY_SIZE(zstd_decomp_tv_template); i++) {
        const struct comp_testvec *v = &zstd_decomp_tv_template[i];
        len = sizeof(result);
        assert(!a->cra_u.compress.coa_decompress(&tfm, (const u8 *)v->input, v->inlen, result, &len));
        assert(len == (unsigned int)v->outlen && !memcmp(result, v->output, len));
    }
    s->free_ctx(&stfm, sc);
    a->cra_exit(&tfm);
    free(tfm.ctx);
    assert(!allocated);
}
int main(void)
{
    char choices[PAGE_SIZE];
    assert(!zstd_mod_init());
    fail_comp = zstdn_alg.cra_name;
    assert(zstdn_mod_init() == -EEXIST && !registered[1] && !registered_sync[1]);
    fail_comp = NULL;
    fail_scomp = zstdn_scomp.base.cra_name;
    assert(zstdn_mod_init() == -EIO && !registered[1] && !registered_sync[1]);
    assert(registered[0] == &alg && registered_sync[0] == &scomp);
    fail_scomp = NULL;
    assert(!zstdn_mod_init());
    assert(!strcmp(registered[1]->cra_driver_name, "zstdn-generic"));
    assert(!strcmp(registered_sync[1]->base.cra_driver_name, "zstdn-scomp"));
    assert(zcomp_available_algorithm("zstdn"));
    zcomp_available_show("zstd", choices);
    assert(!strcmp(choices, "[zstd] zstdn \n"));
    zcomp_available_show("zstdn", choices);
    assert(!strcmp(choices, "zstd [zstdn] \n"));
    assert(!zcomp_available_algorithm("zstdn_o"));

    struct crypto_scomp stfm = {0};
    for (int fail = 0; fail < 3; fail++) {
        fail_alloc = fail;
        assert(PTR_ERR(registered_sync[1]->alloc_ctx(&stfm)) == -ENOMEM && !allocated);
    }
    fail_alloc = -1;
    run_provider(0, 3);
    run_provider(1, 1);
    crypto_unregister_scomp(&zstdn_scomp);
    crypto_unregister_alg(&zstdn_alg);
    zstd_mod_fini();
    assert(!registered[0] && !registered[1] && !registered_sync[0] && !registered_sync[1]);
    printf("192 frame round-trips; 192 short output checks; %zu old-frame decodes; "
           "provider registration rollback, allocations and ZRAM selection; host libzstd %s\n",
           2 * ARRAY_SIZE(zstd_decomp_tv_template), ZSTD_versionString());
    return 0;
}
"""

with TemporaryDirectory(prefix="marble-zstdn-") as temp:
    source = Path(temp) / "test.c"
    executable = Path(temp) / "test"
    source.write_text("\n".join([
        shim, *wrappers, provider,
        array(zcomp, "backends"),
        function(zcomp, "zcomp_available_algorithm"),
        function(zcomp, "zcomp_available_show"),
        main,
        array(file("crypto/testmgr.h"), "zstd_decomp_tv_template"),
        cases]))
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                    "-Wno-unused-parameter", "-Wno-sign-compare", "-Werror", "-O2", str(source),
                    "-lzstd", "-o", str(executable)], check=True)
    subprocess.run([executable], check=True)
