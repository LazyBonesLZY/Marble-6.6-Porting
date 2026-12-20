// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P5 lz4k crypto provider (crypto_alg + scomp_alg).
 */
#include <linux/crypto.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <crypto/algapi.h>
#include <crypto/internal/scompress.h>

#include "lz4k.h"

struct lz4k_ctx {
	void *comp_mem;
};

static int __lz4k_ctx_init(struct lz4k_ctx *ctx)
{
	ctx->comp_mem = vzalloc(PAGE_SIZE * 2);
	if (!ctx->comp_mem)
		return -ENOMEM;
	return 0;
}

static void __lz4k_ctx_exit(struct lz4k_ctx *ctx)
{
	vfree(ctx->comp_mem);
	ctx->comp_mem = NULL;
}

static int lz4k_init(struct crypto_tfm *tfm)
{
	return __lz4k_ctx_init(crypto_tfm_ctx(tfm));
}

static void lz4k_exit(struct crypto_tfm *tfm)
{
	__lz4k_ctx_exit(crypto_tfm_ctx(tfm));
}

static void *lz4k_alloc_ctx(struct crypto_scomp *tfm)
{
	struct lz4k_ctx *ctx;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	ret = __lz4k_ctx_init(ctx);
	if (ret) {
		kfree(ctx);
		return ERR_PTR(ret);
	}
	return ctx;
}

static void lz4k_free_ctx(struct crypto_scomp *tfm, void *ctx)
{
	struct lz4k_ctx *lctx = ctx;

	if (!lctx)
		return;
	__lz4k_ctx_exit(lctx);
	kfree(lctx);
}

static int __lz4k_compress(struct lz4k_ctx *ctx, const u8 *src,
			   unsigned int slen, u8 *dst, unsigned int *dlen)
{
	int ret;

	if (!ctx || !ctx->comp_mem || !src || !dst || !dlen || !*dlen || slen > 65535U)
		return -EINVAL;
	ret = lz4k_compress(ctx->comp_mem, src, dst, slen, *dlen);
	if (ret <= 0)
		return -EINVAL;
	*dlen = (unsigned int)ret;
	return 0;
}

static int __lz4k_decompress(const u8 *src, unsigned int slen,
			     u8 *dst, unsigned int *dlen)
{
	int ret;

	if (!src || !dst || !dlen || !*dlen)
		return -EINVAL;
	ret = lz4k_decompress(src, dst, slen, *dlen);
	if (ret <= 0)
		return -EINVAL;
	*dlen = (unsigned int)ret;
	return 0;
}

static int lz4k_compress_crypto(struct crypto_tfm *tfm, const u8 *src,
				unsigned int slen, u8 *dst, unsigned int *dlen)
{
	return __lz4k_compress(crypto_tfm_ctx(tfm), src, slen, dst, dlen);
}

static int lz4k_decompress_crypto(struct crypto_tfm *tfm, const u8 *src,
				  unsigned int slen, u8 *dst, unsigned int *dlen)
{
	return __lz4k_decompress(src, slen, dst, dlen);
}

static int lz4k_scompress(struct crypto_scomp *tfm, const u8 *src,
			  unsigned int slen, u8 *dst, unsigned int *dlen,
			  void *ctx)
{
	return __lz4k_compress(ctx, src, slen, dst, dlen);
}

static int lz4k_sdecompress(struct crypto_scomp *tfm, const u8 *src,
			    unsigned int slen, u8 *dst, unsigned int *dlen,
			    void *ctx)
{
	return __lz4k_decompress(src, slen, dst, dlen);
}

static struct crypto_alg alg_lz4k = {
	.cra_name		= "lz4k",
	.cra_driver_name	= "lz4k-generic",
	.cra_flags		= CRYPTO_ALG_TYPE_COMPRESS,
	.cra_ctxsize		= sizeof(struct lz4k_ctx),
	.cra_module		= THIS_MODULE,
	.cra_init		= lz4k_init,
	.cra_exit		= lz4k_exit,
	.cra_u			= {
		.compress = {
			.coa_compress	= lz4k_compress_crypto,
			.coa_decompress	= lz4k_decompress_crypto,
		}
	}
};

static struct scomp_alg scomp_lz4k = {
	.alloc_ctx		= lz4k_alloc_ctx,
	.free_ctx		= lz4k_free_ctx,
	.compress		= lz4k_scompress,
	.decompress		= lz4k_sdecompress,
	.base			= {
		.cra_name		= "lz4k",
		.cra_driver_name	= "lz4k-scomp",
		.cra_module		= THIS_MODULE,
	}
};

static int __init lz4k_mod_init(void)
{
	int ret;

	ret = crypto_register_alg(&alg_lz4k);
	if (ret)
		return ret;
	ret = crypto_register_scomp(&scomp_lz4k);
	if (ret)
		crypto_unregister_alg(&alg_lz4k);
	return ret;
}

static void __exit lz4k_mod_fini(void)
{
	crypto_unregister_scomp(&scomp_lz4k);
	crypto_unregister_alg(&alg_lz4k);
}

module_init(lz4k_mod_init);
module_exit(lz4k_mod_fini);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus LZ4K compression algorithm (crypto_alg + scomp_alg)");
MODULE_ALIAS_CRYPTO("lz4k");
