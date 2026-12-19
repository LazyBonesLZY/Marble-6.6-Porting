// SPDX-License-Identifier: GPL-2.0-only
/*
 * Marble ColorOS P5 zstdn_o crypto provider (crypto_alg + scomp_alg).
 * Wraps the in-kernel lib/zstd/ exports at level 1 matching donor zstd_o
 * crypto_zstd.c tuning without colliding with built-in "zstdn" or lib/zstd/.
 */
#include <linux/crypto.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/zstd.h>
#include <crypto/internal/scompress.h>

#define ZSTDN_O_DEF_LEVEL	1

struct zstdn_o_ctx {
	zstd_cctx *cctx;
	zstd_dctx *dctx;
	void *cwksp;
	void *dwksp;
};

static zstd_parameters zstdn_o_params(void)
{
	return zstd_get_params(ZSTDN_O_DEF_LEVEL, 0);
}

static int zstdn_o_comp_init(struct zstdn_o_ctx *ctx)
{
	const zstd_parameters params = zstdn_o_params();
	const size_t wksp_size = zstd_cctx_workspace_bound(&params.cParams);

	ctx->cwksp = vzalloc(wksp_size);
	if (!ctx->cwksp)
		return -ENOMEM;

	ctx->cctx = zstd_init_cctx(ctx->cwksp, wksp_size);
	if (!ctx->cctx) {
		vfree(ctx->cwksp);
		ctx->cwksp = NULL;
		return -EINVAL;
	}
	return 0;
}

static int zstdn_o_decomp_init(struct zstdn_o_ctx *ctx)
{
	const size_t wksp_size = zstd_dctx_workspace_bound();

	ctx->dwksp = vzalloc(wksp_size);
	if (!ctx->dwksp)
		return -ENOMEM;

	ctx->dctx = zstd_init_dctx(ctx->dwksp, wksp_size);
	if (!ctx->dctx) {
		vfree(ctx->dwksp);
		ctx->dwksp = NULL;
		return -EINVAL;
	}
	return 0;
}

static void zstdn_o_comp_exit(struct zstdn_o_ctx *ctx)
{
	vfree(ctx->cwksp);
	ctx->cwksp = NULL;
	ctx->cctx = NULL;
}

static void zstdn_o_decomp_exit(struct zstdn_o_ctx *ctx)
{
	vfree(ctx->dwksp);
	ctx->dwksp = NULL;
	ctx->dctx = NULL;
}

static int __zstdn_o_init(struct zstdn_o_ctx *ctx)
{
	int ret;

	ret = zstdn_o_comp_init(ctx);
	if (ret)
		return ret;
	ret = zstdn_o_decomp_init(ctx);
	if (ret)
		zstdn_o_comp_exit(ctx);
	return ret;
}

static void __zstdn_o_exit(struct zstdn_o_ctx *ctx)
{
	zstdn_o_comp_exit(ctx);
	zstdn_o_decomp_exit(ctx);
}

static void *zstdn_o_alloc_ctx(struct crypto_scomp *tfm)
{
	struct zstdn_o_ctx *ctx;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	ret = __zstdn_o_init(ctx);
	if (ret) {
		kfree(ctx);
		return ERR_PTR(ret);
	}
	return ctx;
}

static void zstdn_o_free_ctx(struct crypto_scomp *tfm, void *ctx)
{
	struct zstdn_o_ctx *zctx = ctx;

	if (!zctx)
		return;
	__zstdn_o_exit(zctx);
	kfree(zctx);
}

static int zstdn_o_init(struct crypto_tfm *tfm)
{
	return __zstdn_o_init(crypto_tfm_ctx(tfm));
}

static void zstdn_o_exit(struct crypto_tfm *tfm)
{
	__zstdn_o_exit(crypto_tfm_ctx(tfm));
}

static int __zstdn_o_compress(const u8 *src, unsigned int slen,
			      u8 *dst, unsigned int *dlen,
			      struct zstdn_o_ctx *zctx)
{
	const zstd_parameters params = zstdn_o_params();
	size_t out_len;

	out_len = zstd_compress_cctx(zctx->cctx, dst, *dlen, src, slen, &params);
	if (zstd_is_error(out_len))
		return -EINVAL;
	*dlen = (unsigned int)out_len;
	return 0;
}

static int __zstdn_o_decompress(const u8 *src, unsigned int slen,
				u8 *dst, unsigned int *dlen,
				struct zstdn_o_ctx *zctx)
{
	size_t out_len;

	out_len = zstd_decompress_dctx(zctx->dctx, dst, *dlen, src, slen);
	if (zstd_is_error(out_len))
		return -EINVAL;
	*dlen = (unsigned int)out_len;
	return 0;
}

static int zstdn_o_compress(struct crypto_tfm *tfm, const u8 *src,
			    unsigned int slen, u8 *dst, unsigned int *dlen)
{
	return __zstdn_o_compress(src, slen, dst, dlen, crypto_tfm_ctx(tfm));
}

static int zstdn_o_scompress(struct crypto_scomp *tfm, const u8 *src,
			     unsigned int slen, u8 *dst, unsigned int *dlen,
			     void *ctx)
{
	return __zstdn_o_compress(src, slen, dst, dlen, ctx);
}

static int zstdn_o_decompress(struct crypto_tfm *tfm, const u8 *src,
			      unsigned int slen, u8 *dst, unsigned int *dlen)
{
	return __zstdn_o_decompress(src, slen, dst, dlen, crypto_tfm_ctx(tfm));
}

static int zstdn_o_sdecompress(struct crypto_scomp *tfm, const u8 *src,
			       unsigned int slen, u8 *dst, unsigned int *dlen,
			       void *ctx)
{
	return __zstdn_o_decompress(src, slen, dst, dlen, ctx);
}

static struct crypto_alg zstdn_o_alg = {
	.cra_name		= "zstdn_o",
	.cra_driver_name	= "zstdn_o-generic",
	.cra_flags		= CRYPTO_ALG_TYPE_COMPRESS,
	.cra_ctxsize		= sizeof(struct zstdn_o_ctx),
	.cra_module		= THIS_MODULE,
	.cra_init		= zstdn_o_init,
	.cra_exit		= zstdn_o_exit,
	.cra_u			= {
		.compress = {
			.coa_compress	= zstdn_o_compress,
			.coa_decompress	= zstdn_o_decompress,
		}
	}
};

static struct scomp_alg zstdn_o_scomp = {
	.alloc_ctx		= zstdn_o_alloc_ctx,
	.free_ctx		= zstdn_o_free_ctx,
	.compress		= zstdn_o_scompress,
	.decompress		= zstdn_o_sdecompress,
	.base			= {
		.cra_name		= "zstdn_o",
		.cra_driver_name	= "zstdn_o-scomp",
		.cra_module		= THIS_MODULE,
	}
};

static int __init zstdn_o_mod_init(void)
{
	int ret;

	ret = crypto_register_alg(&zstdn_o_alg);
	if (ret)
		return ret;
	ret = crypto_register_scomp(&zstdn_o_scomp);
	if (ret) {
		crypto_unregister_alg(&zstdn_o_alg);
		return ret;
	}
	pr_info("zstdn_o: registered zstdn_o (level %d via in-kernel lib/zstd)\n",
		ZSTDN_O_DEF_LEVEL);
	return 0;
}

static void __exit zstdn_o_mod_fini(void)
{
	crypto_unregister_scomp(&zstdn_o_scomp);
	crypto_unregister_alg(&zstdn_o_alg);
}

module_init(zstdn_o_mod_init);
module_exit(zstdn_o_mod_fini);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPlus zstdn_o level-1 compression algorithm (lib/zstd wrapper)");
MODULE_ALIAS_CRYPTO("zstdn_o");
