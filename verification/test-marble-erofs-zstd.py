#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise real EROFS Zstd decode/page streaming with valid host-made frames."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def region(text: str, marker: str) -> str:
    start = text.index(marker)
    stop = re.search(r"(?m)^\}(?: __packed)?;", text[start:])
    assert stop
    return text[start:start + stop.end()]


def function(text: str, name: str) -> str:
    start = re.search(rf"(?m)^[^\n]*\b{name}\(", text)
    if not start:
        raise ValueError(f"missing production {name}")
    return text[start.start():text.index("\n}", start.end()) + 2]


def main(path: Path) -> None:
    path = path / "fs/erofs"
    fmt, head, decode, shared, mount = (
        (path / f).read_text() for f in ("erofs_fs.h", "compress.h", "decompressor_zstd.c",
                                        "decompressor.c", "super.c")
    )
    intro = """#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef unsigned gfp_t;
typedef ZSTD_DStream zstd_dstream;
typedef ZSTD_inBuffer zstd_in_buffer;
typedef ZSTD_outBuffer zstd_out_buffer;
#define PAGE_SHIFT 12
#define PAGE_SIZE (1U << PAGE_SHIFT)
#define PAGE_ALIGN(x) (((x)+PAGE_SIZE-1)&~(PAGE_SIZE-1))
#define min(a,b) ((a)<(b)?(a):(b))
#define min_t(t,a,b) min((t)(a),(t)(b))
#ifndef EFSCORRUPTED
#define EFSCORRUPTED EUCLEAN
#endif
#define GFP_KERNEL 0
#define Z_EROFS_PCLUSTER_MAX_SIZE (1024U * 1024)
#define Z_EROFS_SHORTLIVED_PAGE 0xffffffffU
#define __packed __attribute__((packed))
#define __init
#define DEFINE_MUTEX(x) int x
#define DEFINE_SPINLOCK(x) int x
#define DECLARE_WAIT_QUEUE_HEAD(x) int x
#define module_param_named(a,b,c,d)
#define READ_ONCE(x) (x)
#define spin_lock(p) ((void)(p))
#define spin_unlock(p) ((void)(p))
#define mutex_lock(p) ((void)(p))
#define mutex_unlock(p) ((void)(p))
#define wait_event(q,c) do { (void)(q); assert(c); } while (0)
#define wake_up(q) ((void)(q))
#define wake_up_all(q) ((void)(q))
#define erofs_err(sb,...) ((void)(sb))
#define DBG_BUGON(c) assert(!(c))
#define ilog2(v) (31U - __builtin_clz((unsigned)(v)))
#define kzalloc(n,g) calloc(1,(n))
#define kvmalloc(n,g) malloc(n)
#define kvfree(p) free(p)
#define kfree(p) free(p)
#define num_possible_cpus() 2
#define zstd_dstream_workspace_bound ZSTD_estimateDStreamSize
#define zstd_decompress_stream ZSTD_decompressStream
#define zstd_is_error ZSTD_isError
#define zstd_get_error_name ZSTD_getErrorName
static zstd_dstream *zstd_init_dstream(size_t window, void *ws, size_t size)
{ (void)window; return ws ? ZSTD_initStaticDStream(ws, size) : NULL; }
struct super_block { unsigned int s_blocksize; };
struct erofs_super_block { int unused; };
struct page { unsigned long private; u8 bytes[PAGE_SIZE]; };
static struct page *allocated[96];
static unsigned int allocation_count, maps;
static void *mapped[8];
static void *kmap_local_page(struct page *p)
{
	assert(p && maps < 8);
	return mapped[maps++] = p->bytes;
}
static void kunmap_local(const void *p)
{ assert(maps && p == mapped[--maps]); }
static struct page *erofs_allocpage(struct page **pool, gfp_t gfp)
{
	(void)pool; (void)gfp;
	assert(allocation_count < 96);
	struct page *p = calloc(1, sizeof(*p));
	assert(p);
	return allocated[allocation_count++] = p;
}
static void set_page_private(struct page *p, unsigned long v) { p->private = v; }
static void copy_highpage(struct page *out, struct page *in)
{ memcpy(out->bytes, in->bytes, PAGE_SIZE); }
static const void *memchr_inv(const void *data, int byte, size_t length)
{
	const u8 *p = data;
	for (size_t i = 0; i < length; ++i)
		if (p[i] != (u8)byte)
			return p + i;
	return NULL;
}
"""
    code = "\n".join((
        re.search(r"#define Z_EROFS_ZSTD_MAX_DICT_SIZE[^\n]*", fmt)[0],
        region(fmt, "struct z_erofs_zstd_cfgs"),
        region(head, "struct z_erofs_decompress_req"),
        region(head, "struct z_erofs_stream_dctx"),
        function(shared, "z_erofs_fixup_insize"),
        function(shared, "z_erofs_stream_switch_bufs"),
        "\n".join(line for line in decode.splitlines() if not line.startswith("#include ")),
    ))
    test = r"""
static unsigned runs, multi_input, overlaps, gaps, partials;
static size_t encode(u8 *compressed, size_t capacity,
		     const u8 *clear, size_t length)
{
	ZSTD_CCtx *ctx = ZSTD_createCCtx();
	size_t encoded;

	assert(ctx);
	assert(!ZSTD_isError(ZSTD_CCtx_setParameter(ctx, ZSTD_c_windowLog, 16)));
	encoded = ZSTD_compress2(ctx, compressed, capacity, clear, length);
	assert(!ZSTD_isError(encoded));
	assert(encoded && encoded < capacity);
	ZSTD_freeCCtx(ctx);
	return encoded;
}

static void exercise(size_t len, unsigned int left_padding, unsigned int in_offset,
		     unsigned int out_offset, size_t output_len, unsigned int alias, bool gap)
{
	struct super_block sb = { .s_blocksize = PAGE_SIZE };
	struct page *in[16] = {0}, *out[16] = {0}, *pool = NULL;
	unsigned int prng = 0x12345678U;
	u8 *original = malloc(len), *compressed = malloc(ZSTD_compressBound(len));
	size_t encoded, input_size, last, in_count, out_count;

	assert(original && compressed);
	assert(!allocation_count && !maps);
	for (size_t i = 0; i < len; ++i) {
		prng ^= prng << 13;
		prng ^= prng >> 17;
		prng ^= prng << 5;
		original[i] = (i % 512 < 240) ? (u8)prng : (u8)(i % 7);
	}
	encoded = encode(compressed, ZSTD_compressBound(len), original, len);
	assert(compressed[0] != 0);
	input_size = encoded + left_padding;
	last = input_size + in_offset;
	if (in_offset) /* Valid inline input remains within the metadata page. */
		assert(last <= PAGE_SIZE);
	in_count = PAGE_ALIGN(last) / PAGE_SIZE;
	out_count = PAGE_ALIGN(output_len + out_offset) / PAGE_SIZE;
	assert(in_count < 16 && out_count < 16 && output_len <= len);
	for (size_t i = 0; i < in_count; i++)
		in[i] = erofs_allocpage(&pool, 0);
	for (size_t i = 0; i < encoded; i++) {
		size_t pos = in_offset + left_padding + i;
		in[pos / PAGE_SIZE]->bytes[pos % PAGE_SIZE] = compressed[i];
	}
	for (size_t i = 0; i < out_count; i++) {
		if (gap && i == 1)
			continue;
		if (alias && !i) {
			assert(alias <= in_count);
			out[0] = in[alias - 1];
		} else {
			out[i] = erofs_allocpage(&pool, 0);
		}
	}
	struct z_erofs_decompress_req rq = {
		.sb = &sb, .in = in, .out = out, .inputsize = input_size,
		.pageofs_in = in_offset, .pageofs_out = out_offset,
		.outputsize = output_len, .partial_decoding = output_len < len,
		.inplace_io = alias != 0,
	};
	assert(z_erofs_zstd_decompress(&rq, &pool) == 0);
	assert(rq.fillgaps && !rq.outputsize && !maps);
	for (size_t i = 0; i < output_len; ++i) {
		size_t pos = out_offset + i;
		assert(out[pos / PAGE_SIZE]);
		assert(out[pos / PAGE_SIZE]->bytes[pos % PAGE_SIZE] == original[i]);
	}
	if (gap)
		assert(out[1] && out[1]->private == Z_EROFS_SHORTLIVED_PAGE);
	for (unsigned int i = 0; i < allocation_count; i++)
		free(allocated[i]);
	allocation_count = 0;
	free(compressed);
	free(original);
	runs++;
	multi_input += in_count > 1;
	overlaps += alias != 0;
	gaps += gap;
	partials += output_len < len;
}

int main(void)
{
	struct super_block sb = { .s_blocksize = PAGE_SIZE };
	struct z_erofs_zstd_cfgs cfg = { .format = 0, .windowlog = 6 };

	_Static_assert(sizeof(struct z_erofs_zstd_cfgs) == 6, "on-disk config");
	assert(z_erofs_zstd_init() == 0);
	assert(z_erofs_load_zstd_config(&sb, NULL, &cfg, sizeof(cfg)) == 0);
	assert(z_erofs_load_zstd_config(&sb, NULL, &cfg, sizeof(cfg)) == 0);
	for (unsigned int pad = 0; pad < 2; ++pad) {
		for (unsigned int offset = 0; offset < 2; ++offset) {
			exercise(1777, 31 * pad, offset * 73, offset * 17, 1777, 0, false);
			exercise(1777, 31 * pad, offset * 73, offset * 17, 777, 0, false);
		}
		exercise(20031, 513 * pad, 0, 23, 20031, 0, false);
		exercise(20031, 513 * pad, 0, 23, 20031, 0, true);
		exercise(20031, 513 * pad, 0, 0, 20031, 1, false);
		exercise(20031, 513 * pad, 0, 0, 20031, 2, false);
		exercise(20031, 513 * pad, 0, 91, 7864, 0, false);
	}
	assert(multi_input == 10 && overlaps == 4 && gaps == 2 && partials == 6);
	z_erofs_zstd_exit();
	assert(!z_erofs_zstd_head && !z_erofs_zstd_avail_strms);
	printf("PASS EROFS Zstd: %u valid streams, %u multi-input, %u overlap, %u output gaps, %u partial\n",
	       runs, multi_input, overlaps, gaps, partials);
	return 0;
}
"""
    assert re.search(r"Z_EROFS_COMPRESSION_ZSTD\s*=\s*3,", fmt)
    assert re.search(
        r"\[Z_EROFS_COMPRESSION_ZSTD\] = \{\s*\.config = z_erofs_load_zstd_config,"
        r"\s*\.decompress = z_erofs_zstd_decompress,", shared
    )
    assert "err = z_erofs_zstd_init();" in mount and "z_erofs_zstd_exit();" in mount
    flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "libzstd"],
                                    text=True).split()
    with tempfile.TemporaryDirectory(prefix="marble-erofs-zstd-") as folder:
        source = Path(folder) / "model.c"
        target = Path(folder) / "model"
        source.write_text(intro + code + test)
        subprocess.run([os.environ.get("HOSTCC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                        "-Werror", "-Wno-unused-parameter", "-Wno-sign-compare", "-Wno-pointer-sign",
                        "-O1", "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
                        str(source), "-o", str(target), *flags], check=True)
        # The managed host launches subprocesses under tracing. Keep ASan and
        # UBSan enabled; only LeakSanitizer cannot enumerate threads there.
        env = dict(os.environ)
        env["ASAN_OPTIONS"] = env.get("ASAN_OPTIONS", "") + ":detect_leaks=0"
        subprocess.run([str(target)], check=True, env=env)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
