// SPDX-License-Identifier: GPL-2.0-only
/*
 * sha1-ce-glue.c - SHA-1 secure hash using ARMv8 Crypto Extensions
 *
 * Copyright (C) 2014 - 2017 Linaro Ltd <[REDACTED]>
 *
 * VXTux port notes (6.18):
 *   Upstream removed arch/arm64/crypto/sha1-ce-* and crypto/sha1_base.h
 *   (SHA-1 is deprecated upstream). This driver is kept because the vendor
 *   blob sha1-ce.ko ships on the ADVAN Tab VX Lite and registers priority
 *   200 over the generic sha1. The 5.4 glue used the sha1_base block API;
 *   here the same block interface is implemented directly on top of
 *   struct sha1_state (identical layout to struct sha1_ctx, see the
 *   static_asserts in lib/crypto/sha1.c).
 */

#include <asm/neon.h>
#include <asm/simd.h>
/* 6.18 tidak lagi punya asm/unaligned.h — aksesor unaligned tinggal di
 * include/linux/unaligned.h (konsolidasi arch header). */
#include <linux/unaligned.h>
#include <crypto/internal/hash.h>
#include <crypto/internal/simd.h>
#include <crypto/sha1.h>
#include <linux/cpufeature.h>
#include <linux/crypto.h>
#include <linux/minmax.h>
#include <linux/module.h>

MODULE_DESCRIPTION("SHA1 secure hash using ARMv8 Crypto Extensions");
MODULE_AUTHOR("Ard Biesheuvel <[REDACTED]>");
MODULE_LICENSE("GPL v2");
MODULE_ALIAS_CRYPTO("sha1");

struct sha1_ce_state {
	struct sha1_state	sst;
	u32			finalize;
};

asmlinkage void sha1_ce_transform(struct sha1_ce_state *sst, u8 const *src,
				  int blocks);

const u32 sha1_ce_offsetof_count = offsetof(struct sha1_ce_state, sst.count);
const u32 sha1_ce_offsetof_finalize = offsetof(struct sha1_ce_state, finalize);

static void sha1_ce_blocks(struct sha1_ce_state *sst, const u8 *data, int blocks)
{
	kernel_neon_begin();
	sst->finalize = 0;
	sha1_ce_transform(sst, data, blocks);
	kernel_neon_end();
}

static int sha1_ce_init(struct shash_desc *desc)
{
	sha1_init((struct sha1_ctx *)shash_desc_ctx(desc));
	return 0;
}

static void sha1_ce_absorb(struct sha1_ce_state *sst, const u8 *data,
			   unsigned int len)
{
	unsigned int partial = sst->sst.count % SHA1_BLOCK_SIZE;
	unsigned int done = 0;

	if (partial) {
		unsigned int n = min(len, SHA1_BLOCK_SIZE - partial);

		memcpy(sst->sst.buffer + partial, data, n);
		partial += n;
		done = n;
		if (partial < SHA1_BLOCK_SIZE)
			goto out;
		sha1_ce_blocks(sst, sst->sst.buffer, 1);
	}

	if (len - done >= SHA1_BLOCK_SIZE) {
		unsigned int blocks = (len - done) / SHA1_BLOCK_SIZE;

		sha1_ce_blocks(sst, data + done, blocks);
		done += blocks * SHA1_BLOCK_SIZE;
	}

	if (len - done)
		memcpy(sst->sst.buffer, data + done, len - done);

out:
	sst->sst.count += len;
}

static int sha1_ce_update(struct shash_desc *desc, const u8 *data,
			  unsigned int len)
{
	struct sha1_ce_state *sctx = shash_desc_ctx(desc);

	if (!crypto_simd_usable()) {
		sha1_update((struct sha1_ctx *)sctx, data, len);
		return 0;
	}

	sha1_ce_absorb(sctx, data, len);
	return 0;
}

/*
 * Build the final block(s) in sctx->sst.buffer and run the compression
 * function. The asm's own finalize path is not used: we always construct
 * the padding here and call sha1_ce_transform() with finalize == 0.
 */
static void sha1_ce_finish(struct sha1_ce_state *sctx)
{
	unsigned int partial = sctx->sst.count % SHA1_BLOCK_SIZE;
	__be64 bits = cpu_to_be64(sctx->sst.count << 3);
	unsigned int offset = offsetof(struct sha1_state, buffer);
	u8 *buf = (u8 *)&sctx->sst + offset;

	memset(buf + partial, 0, SHA1_BLOCK_SIZE - partial);
	buf[partial] = 0x80;

	if (partial >= SHA1_BLOCK_SIZE - 8) {
		/* length does not fit: flush this block, pad a second one */
		sha1_ce_blocks(sctx, buf, 1);
		memset(buf, 0, SHA1_BLOCK_SIZE);
	}

	memcpy(buf + SHA1_BLOCK_SIZE - 8, &bits, sizeof(bits));
	sha1_ce_blocks(sctx, buf, 1);
}

static int sha1_ce_finup(struct shash_desc *desc, const u8 *data,
			 unsigned int len, u8 *out)
{
	struct sha1_ce_state *sctx = shash_desc_ctx(desc);

	if (!crypto_simd_usable()) {
		sha1_final((struct sha1_ctx *)sctx, out);
		return 0;
	}

	sha1_ce_absorb(sctx, data, len);
	sha1_ce_finish(sctx);

	for (int i = 0; i < SHA1_DIGEST_WORDS; i++)
		put_unaligned_be32(sctx->sst.state[i], out + i * sizeof(u32));

	return 0;
}

static int sha1_ce_final(struct shash_desc *desc, u8 *out)
{
	return sha1_ce_finup(desc, NULL, 0, out);
}

static struct shash_alg alg = {
	.init		= sha1_ce_init,
	.update		= sha1_ce_update,
	.final		= sha1_ce_final,
	.finup		= sha1_ce_finup,
	.descsize	= sizeof(struct sha1_ce_state),
	.digestsize	= SHA1_DIGEST_SIZE,
	.base		= {
		.cra_name		= "sha1",
		.cra_driver_name	= "sha1-ce",
		.cra_priority		= 200,
		.cra_blocksize		= SHA1_BLOCK_SIZE,
		.cra_module		= THIS_MODULE,
	}
};

static int __init sha1_ce_mod_init(void)
{
	return crypto_register_shash(&alg);
}

static void __exit sha1_ce_mod_fini(void)
{
	crypto_unregister_shash(&alg);
}

module_cpu_feature_match(SHA1, sha1_ce_mod_init);
module_exit(sha1_ce_mod_fini);