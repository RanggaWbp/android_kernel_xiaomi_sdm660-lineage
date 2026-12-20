/*
 * Cryptographic API.
 *
 * LZ4KDR compression algorithm.
 *
 * LZ4KDR is a speed-tuned derivative of Huawei's LZ4KD.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 as published by
 * the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/crypto.h>
#include <linux/vmalloc.h>
#include <linux/lz4kdr.h>

struct lz4kdr_ctx {
	void *state;
};

static int lz4kdr_init(struct crypto_tfm *tfm)
{
	struct lz4kdr_ctx *ctx = crypto_tfm_ctx(tfm);

	ctx->state = vmalloc(lz4kdr_encode_state_bytes_min());
	if (!ctx->state)
		return -ENOMEM;

	return 0;
}

static void lz4kdr_exit(struct crypto_tfm *tfm)
{
	struct lz4kdr_ctx *ctx = crypto_tfm_ctx(tfm);

	vfree(ctx->state);
}

static int lz4kdr_compress_crypto(struct crypto_tfm *tfm, const u8 *src,
				 unsigned int slen, u8 *dst, unsigned int *dlen)
{
	struct lz4kdr_ctx *ctx = crypto_tfm_ctx(tfm);
	int ret;

	/* zram passes one PAGE_SIZE block; lz4kdr handles 4KB at most. */
	ret = lz4kdr_encode(ctx->state, src, dst, slen, *dlen, 0);
	if (ret < 0)
		return -EINVAL;
	if (ret == 0) {
		/*
		 * Incompressible is not an error: report the full input
		 * length so zram stores the page uncompressed.
		 */
		*dlen = slen;
		return 0;
	}

	*dlen = ret;
	return 0;
}

static int lz4kdr_decompress_crypto(struct crypto_tfm *tfm, const u8 *src,
				   unsigned int slen, u8 *dst,
				   unsigned int *dlen)
{
	int ret;

	ret = lz4kdr_decode(src, dst, slen, *dlen);
	if (ret <= 0)
		return -EINVAL;

	*dlen = ret;
	return 0;
}

static struct crypto_alg alg_lz4kdr = {
	.cra_name		= "lz4kdr",
	.cra_flags		= CRYPTO_ALG_TYPE_COMPRESS,
	.cra_ctxsize		= sizeof(struct lz4kdr_ctx),
	.cra_module		= THIS_MODULE,
	.cra_list		= LIST_HEAD_INIT(alg_lz4kdr.cra_list),
	.cra_init		= lz4kdr_init,
	.cra_exit		= lz4kdr_exit,
	.cra_u			= { .compress = {
	.coa_compress		= lz4kdr_compress_crypto,
	.coa_decompress		= lz4kdr_decompress_crypto } }
};

static int __init lz4kdr_mod_init(void)
{
	return crypto_register_alg(&alg_lz4kdr);
}

static void __exit lz4kdr_mod_fini(void)
{
	crypto_unregister_alg(&alg_lz4kdr);
}

module_init(lz4kdr_mod_init);
module_exit(lz4kdr_mod_fini);

MODULE_LICENSE("Dual BSD/GPL");
MODULE_DESCRIPTION("LZ4KDR Compression Algorithm");
MODULE_ALIAS_CRYPTO("lz4kdr");
