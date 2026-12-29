// SPDX-License-Identifier: GPL-2.0-only
/*
 * Driver for the EIP97 of the Intel xRX500 SoCs: SHA-2 and HMAC.
 *
 * The way the engine is driven - its token, the control words, one ring
 * with a queue in front - is that of the MediaTek driver for the same
 * engine, drivers/crypto/mediatek/mtk-sha.c as it was in Linux 5.11:
 *
 * Copyright (c) 2016 Ryder Lee <ryder.lee@mediatek.com>
 * Copyright (C) 2026 Marc Torlo <github@torlo.de>
 *
 * What sits on top of it is new. The engine only ever continues a hash:
 * it takes the state from the context, runs whole blocks through it and
 * puts the state back. The start values, the padding and both halves of
 * HMAC are done here, and partial blocks are left to the hash interface
 * of the kernel, so that the state of a request is the state of the hash
 * and nothing else.
 */

#include <crypto/sha2.h>
#include "eip97-platform.h"

#define SHA_QUEUE_SIZE		512
#define SHA_BUF_ORDER		2
#define SHA_BUF_SIZE		(PAGE_SIZE << SHA_BUF_ORDER)

#define SHA_DATA_LEN_MSK	mtk_w32(GENMASK(16, 0))
#define SHA_MAX_STATE_WORDS	16

/* SHA command token */
#define SHA_CT_SIZE		5
/* Without bit 21, see AES_CT_CTRL_HDR */
#define SHA_CT_CTRL_HDR		mtk_w32(0x02020000)
#define SHA_CMD0		mtk_w32(0x03020000)
#define SHA_CMD1		mtk_w32(0x21060000)
#define SHA_CMD2		mtk_w32(0xe0e63802)

/* SHA transform information */
#define SHA_TFM_HASH		mtk_w32(0x2 << 0)
#define SHA_TFM_SIZE(x)		mtk_w32((x) << 8)
#define SHA_TFM_CONTINUE	mtk_w32(0x1 << 5)
#define SHA_TFM_HASH_STORE	mtk_w32(0x1 << 19)
/*
 * Take the state of the hash from the context. Without it the engine starts
 * from what it has, which is the state of the packet before only as long as
 * it is told to keep the context, and that this driver does not do.
 */
#define SHA_TFM_PRECOMPUTED	mtk_w32(0x1 << 21)
#define SHA_TFM_SHA256		mtk_w32(0x3 << 23)
#define SHA_TFM_SHA512		mtk_w32(0x5 << 23)
#define SHA_TFM_DIGEST(x)	mtk_w32(((x) & GENMASK(3, 0)) << 24)

#define SHA_FLAGS_BUSY		BIT(0)

enum mtk_sha_alg { MTK_SHA224, MTK_SHA256, MTK_SHA384, MTK_SHA512 };

/**
 * struct mtk_sha_info - what the engine reads for one piece
 * @ctrl:	control words of the context, as part of the token
 * @cmd:	command token
 * @tfm:	the context: control words ...
 * @digest:	... and the state of the hash, which the engine writes back
 */
struct mtk_sha_info {
	u32 ctrl[2];
	u32 cmd[3];
	u32 tfm[2];
	u32 digest[SHA_MAX_STATE_WORDS];
};

/**
 * struct mtk_sha_state - the state of a hash, also what export hands out
 * @digest:	the state as the engine keeps it: the bytes of the big-endian
 *		state words, read as little-endian numbers
 * @count:	bytes hashed so far
 */
struct mtk_sha_state {
	u32 digest[SHA_MAX_STATE_WORDS];
	u64 count;
};

struct mtk_sha_reqctx {
	struct mtk_sha_state state;

	bool final;
	bool padded;
	unsigned int total;	/* bytes of this request to hash */
	unsigned int offset;	/* of them done */
};

struct mtk_sha_ctx {
	struct mtk_cryp *cryp;
	enum mtk_sha_alg alg;
	bool hmac;
	/* HMAC: the states behind the inner and the outer pad */
	u32 istate[SHA_MAX_STATE_WORDS];
	union {
		struct sha256_block_state s256;
		struct sha512_block_state s512;
	} ostate;
};

struct mtk_sha_drv {
	struct list_head dev_list;
	/* Device list lock */
	spinlock_t lock;
};

static struct mtk_sha_drv mtk_sha = {
	.dev_list = LIST_HEAD_INIT(mtk_sha.dev_list),
	.lock = __SPIN_LOCK_UNLOCKED(mtk_sha.lock),
};

static const u32 sha224_iv[8] = {
	SHA224_H0, SHA224_H1, SHA224_H2, SHA224_H3,
	SHA224_H4, SHA224_H5, SHA224_H6, SHA224_H7,
};

static const u32 sha256_iv[8] = {
	SHA256_H0, SHA256_H1, SHA256_H2, SHA256_H3,
	SHA256_H4, SHA256_H5, SHA256_H6, SHA256_H7,
};

static const u64 sha384_iv[8] = {
	SHA384_H0, SHA384_H1, SHA384_H2, SHA384_H3,
	SHA384_H4, SHA384_H5, SHA384_H6, SHA384_H7,
};

static const u64 sha512_iv[8] = {
	SHA512_H0, SHA512_H1, SHA512_H2, SHA512_H3,
	SHA512_H4, SHA512_H5, SHA512_H6, SHA512_H7,
};

static inline bool mtk_sha_is512(enum mtk_sha_alg alg)
{
	return alg == MTK_SHA384 || alg == MTK_SHA512;
}

static inline unsigned int mtk_sha_words(enum mtk_sha_alg alg)
{
	return mtk_sha_is512(alg) ? 16 : 8;
}

static inline unsigned int mtk_sha_bs(enum mtk_sha_alg alg)
{
	return mtk_sha_is512(alg) ? SHA512_BLOCK_SIZE : SHA256_BLOCK_SIZE;
}

/* State words of the hash to the form the engine keeps them in. */
static void mtk_sha_state32(u32 *digest, const u32 *h)
{
	int i;

	for (i = 0; i < 8; i++)
		digest[i] = swab32(h[i]);
}

static void mtk_sha_state64(u32 *digest, const u64 *h)
{
	int i;

	for (i = 0; i < 8; i++) {
		digest[2 * i] = swab32(upper_32_bits(h[i]));
		digest[2 * i + 1] = swab32(lower_32_bits(h[i]));
	}
}

static inline u32 mtk_sha_read(struct mtk_cryp *cryp, u32 offset)
{
	return readl_relaxed(cryp->base + offset);
}

static inline void mtk_sha_write(struct mtk_cryp *cryp,
				 u32 offset, u32 value)
{
	writel_relaxed(value, cryp->base + offset);
}

static struct mtk_cryp *mtk_sha_find_dev(struct mtk_sha_ctx *tctx)
{
	struct mtk_cryp *cryp = NULL;
	struct mtk_cryp *tmp;

	spin_lock_bh(&mtk_sha.lock);
	if (!tctx->cryp) {
		list_for_each_entry(tmp, &mtk_sha.dev_list, sha_list) {
			cryp = tmp;
			break;
		}
		tctx->cryp = cryp;
	} else {
		cryp = tctx->cryp;
	}
	spin_unlock_bh(&mtk_sha.lock);

	return cryp;
}

static bool mtk_sha_take_result(struct mtk_sha_rec *sha);

/* Hand one piece in sha->buf to the engine. */
static int mtk_sha_xmit(struct mtk_cryp *cryp, struct mtk_sha_rec *sha,
			size_t len)
{
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(crypto_ahash_reqtfm(sha->req));
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(sha->req);
	unsigned int words = mtk_sha_words(tctx->alg);
	struct mtk_ring *ring = cryp->ring[sha->id];
	struct mtk_sha_info *info = sha->info;
	struct mtk_desc *cmd, *res;
	unsigned long flags;
	bool poll;

	info->tfm[0] = SHA_TFM_HASH | SHA_TFM_SIZE(words) |
		       SHA_TFM_PRECOMPUTED |
		       (mtk_sha_is512(tctx->alg) ? SHA_TFM_SHA512 :
						   SHA_TFM_SHA256);
	info->tfm[1] = SHA_TFM_HASH_STORE;
	info->ctrl[0] = info->tfm[0] | SHA_TFM_CONTINUE;
	info->ctrl[1] = info->tfm[1];
	info->cmd[0] = SHA_CMD0 | mtk_w32(len);
	info->cmd[1] = SHA_CMD1;
	info->cmd[2] = SHA_CMD2 | SHA_TFM_DIGEST(words);
	memcpy(info->digest, ctx->state.digest, words * sizeof(u32));

	sha->info_dma = dma_map_single(cryp->dev, info, sizeof(*info),
				       DMA_BIDIRECTIONAL);
	if (unlikely(dma_mapping_error(cryp->dev, sha->info_dma)))
		return -EINVAL;

	sha->buf_len = len;
	sha->buf_dma = dma_map_single(cryp->dev, sha->buf, len, DMA_TO_DEVICE);
	if (unlikely(dma_mapping_error(cryp->dev, sha->buf_dma))) {
		dma_unmap_single(cryp->dev, sha->info_dma, sizeof(*info),
				 DMA_BIDIRECTIONAL);
		return -EINVAL;
	}

	cmd = ring->cmd_next;
	res = ring->res_next;
	sha->res = res;
	if (++ring->cmd_next == ring->cmd_base + MTK_DESC_NUM) {
		ring->cmd_next = ring->cmd_base;
		ring->res_next = ring->res_base;
	} else {
		ring->res_next++;
	}

	res->hdr = MTK_DESC_FIRST | MTK_DESC_LAST | MTK_DESC_BUF_LEN(len);
	res->buf = mtk_w32(sha->buf_dma);
	cmd->hdr = MTK_DESC_FIRST | MTK_DESC_LAST | MTK_DESC_BUF_LEN(len) |
		   MTK_DESC_CT_LEN(SHA_CT_SIZE);
	cmd->buf = mtk_w32(sha->buf_dma);
	cmd->ct = mtk_w32(sha->info_dma);
	cmd->ct_hdr = SHA_CT_CTRL_HDR | mtk_w32(len);
	cmd->tfm = mtk_w32(sha->info_dma + offsetof(struct mtk_sha_info, tfm));

	/*
	 * Make sure that all changes to the DMA ring are done before we
	 * start engine.
	 */
	wmb();
	spin_lock_irqsave(&sha->lock, flags);
	sha->sent = true;
	sha->deadline = jiffies + MTK_REQ_TIMEOUT;
	spin_unlock_irqrestore(&sha->lock, flags);
	mtk_cryp_watch(cryp);
	/*
	 * Start DMA transfer. A small packet is waited for here, see
	 * MTK_POLL_BYTES; its interrupt is kept back for that long.
	 */
	poll = len <= MTK_POLL_BYTES;
	if (poll)
		mtk_sha_write(cryp, AIC_ENABLE_CLR(MTK_RING_SHA), MTK_IRQ_RDR1);
	mtk_sha_write(cryp, RDR_PREP_COUNT(sha->id), MTK_DESC_CNT(1));
	mtk_sha_write(cryp, CDR_PREP_COUNT(sha->id), MTK_DESC_CNT(1));
	if (poll) {
		bool taken = false;

		if (mtk_poll_result(cryp, sha->id, len)) {
			spin_lock_irqsave(&sha->lock, flags);
			taken = mtk_sha_take_result(sha);
			spin_unlock_irqrestore(&sha->lock, flags);
		}
		mtk_stat_inc(cryp, taken ? MTK_STAT_POLLED :
					   MTK_STAT_POLL_MISSED);
		/* a packet that was not there in time comes by its interrupt */
		mtk_sha_write(cryp, AIC_ENABLE_SET(MTK_RING_SHA), MTK_IRQ_RDR1);
	}

	return -EINPROGRESS;
}

/*
 * Add padding: 1 bit, zeroes up to the length field, the length in bits as
 * a big-endian number of 64 or 128 bits. Returns the bytes added.
 */
static unsigned int mtk_sha_pad(u8 *buf, unsigned int len, u64 count,
				bool is512)
{
	unsigned int bs = is512 ? SHA512_BLOCK_SIZE : SHA256_BLOCK_SIZE;
	unsigned int lenlen = is512 ? 16 : 8;
	unsigned int index = count & (bs - 1);
	unsigned int padlen = (index < bs - lenlen) ? (bs - lenlen - index) :
						      (2 * bs - lenlen - index);

	buf[len] = 0x80;
	memset(buf + len + 1, 0, padlen - 1 + lenlen - 8);
	put_unaligned_be64(count << 3, buf + len + padlen + lenlen - 8);
	if (is512)
		buf[len + padlen + 7] = count >> 61;

	return padlen + lenlen;
}

/* The hash is done: the digest, and for HMAC the outer hash over it. */
static void mtk_sha_result(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(tfm);
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);
	unsigned int ds = crypto_ahash_digestsize(tfm);
	u8 inner[SHA512_DIGEST_SIZE];
	int i;

	for (i = 0; i < mtk_sha_words(tctx->alg); i++)
		put_unaligned_le32(ctx->state.digest[i], inner + 4 * i);

	if (!tctx->hmac) {
		memcpy(req->result, inner, ds);
		return;
	}

	if (mtk_sha_is512(tctx->alg)) {
		struct __sha512_ctx c = {
			.state = tctx->ostate.s512,
			.bytecount_lo = SHA512_BLOCK_SIZE,
		};
		u8 out[SHA512_DIGEST_SIZE];

		__sha512_update(&c, inner, ds);
		if (tctx->alg == MTK_SHA384)
			sha384_final(container_of(&c, struct sha384_ctx, ctx), out);
		else
			sha512_final(container_of(&c, struct sha512_ctx, ctx), out);
		memcpy(req->result, out, ds);
	} else {
		struct __sha256_ctx c = {
			.state = tctx->ostate.s256,
			.bytecount = SHA256_BLOCK_SIZE,
		};
		u8 out[SHA256_DIGEST_SIZE];

		__sha256_update(&c, inner, ds);
		if (tctx->alg == MTK_SHA224)
			sha224_final(container_of(&c, struct sha224_ctx, ctx), out);
		else
			sha256_final(container_of(&c, struct sha256_ctx, ctx), out);
		memcpy(req->result, out, ds);
	}
	memzero_explicit(inner, sizeof(inner));
}

static int mtk_sha_handle_queue(struct mtk_cryp *cryp, struct ahash_request *req);

static void mtk_sha_finish_req(struct mtk_cryp *cryp, struct mtk_sha_rec *sha,
			       int err)
{
	struct ahash_request *req = sha->req;
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);
	unsigned long flags;

	if (!err) {
		if (ctx->final)
			mtk_sha_result(req);
		else
			/* what is left of the last block goes back to the caller */
			err = req->nbytes - ctx->total;
	}

	spin_lock_irqsave(&sha->lock, flags);
	sha->flags &= ~SHA_FLAGS_BUSY;
	spin_unlock_irqrestore(&sha->lock, flags);
	mtk_stat_inc(cryp, MTK_STAT_SHA_REQUESTS);

	/* without the lock, see mtk_aes_complete() */
	ahash_request_complete(req, err);

	/* Handle new request */
	tasklet_schedule(&sha->queue_task);
}

/* Send the next piece of the request, or finish it. */
static int mtk_sha_step(struct mtk_cryp *cryp, struct mtk_sha_rec *sha)
{
	struct ahash_request *req = sha->req;
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);
	bool is512 = mtk_sha_is512(tctx->alg);
	unsigned int bs = mtk_sha_bs(tctx->alg);
	unsigned int left = ctx->total - ctx->offset;
	/* room for the padding in the piece that ends the hash */
	unsigned int len = min_t(unsigned int, left, SHA_BUF_SIZE - 2 * bs);
	int err;

	if (!left && (!ctx->final || ctx->padded)) {
		mtk_sha_finish_req(cryp, sha, 0);
		return 0;
	}

	if (len < left)
		len = round_down(len, bs);
	if (len) {
		sg_pcopy_to_buffer(req->src, sg_nents(req->src), sha->buf,
				   len, ctx->offset);
		mtk_stat_add(cryp, MTK_STAT_SHA_BYTES, len);
		mtk_stat_inc(cryp, MTK_STAT_BOUNCE_SRC);
		mtk_stat_add(cryp, MTK_STAT_BOUNCE_BYTES, len);
	}
	ctx->offset += len;
	ctx->state.count += len;

	if (ctx->final && ctx->offset == ctx->total) {
		len += mtk_sha_pad(sha->buf, len, ctx->state.count, is512);
		ctx->padded = true;
	}

	err = mtk_sha_xmit(cryp, sha, len);
	if (err != -EINPROGRESS)
		mtk_sha_finish_req(cryp, sha, err);

	return -EINPROGRESS;
}

static int mtk_sha_handle_queue(struct mtk_cryp *cryp, struct ahash_request *req)
{
	struct mtk_sha_rec *sha = cryp->sha[0];
	struct crypto_async_request *async_req, *backlog;
	unsigned long flags;
	bool ended;
	int ret = 0;

	spin_lock_irqsave(&sha->lock, flags);
	if (req) {
		if (sha->dead) {
			spin_unlock_irqrestore(&sha->lock, flags);
			return -EIO;
		}
		ret = ahash_enqueue_request(&sha->queue, req);
	}

	/* starting: one request is set up at a time, see mtk_aes_handle_queue() */
	if ((SHA_FLAGS_BUSY & sha->flags) || sha->hold || sha->starting) {
		mtk_stat_max(cryp, sha->queue.qlen);
		spin_unlock_irqrestore(&sha->lock, flags);
		return ret;
	}

	backlog = crypto_get_backlog(&sha->queue);
	async_req = crypto_dequeue_request(&sha->queue);
	if (async_req) {
		sha->flags |= SHA_FLAGS_BUSY;
		sha->starting = true;
	}
	spin_unlock_irqrestore(&sha->lock, flags);

	if (!async_req)
		return ret;

	/* A callback is called as from a softirq, whoever calls this. */
	local_bh_disable();
	if (backlog)
		crypto_request_complete(backlog, -EINPROGRESS);

	sha->req = ahash_request_cast(async_req);
	mtk_sha_step(cryp, sha);
	spin_lock_irqsave(&sha->lock, flags);
	sha->starting = false;
	ended = !(sha->flags & SHA_FLAGS_BUSY);
	spin_unlock_irqrestore(&sha->lock, flags);
	local_bh_enable();

	/* ended already: look at the queue again, see mtk_aes_handle_queue() */
	if (ended)
		tasklet_schedule(&sha->queue_task);

	return ret;
}

static int mtk_sha_enqueue(struct ahash_request *req)
{
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);
	struct mtk_cryp *cryp = mtk_sha_find_dev(tctx);

	if (!cryp)
		return -ENODEV;

	ctx->offset = 0;
	ctx->padded = false;

	return mtk_sha_handle_queue(cryp, req);
}

static int mtk_sha_init(struct ahash_request *req)
{
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);

	/*
	 * All of it, not only the words this hash uses: export hands the
	 * whole state out, and the memory of a request is not ours to show.
	 */
	memset(&ctx->state, 0, sizeof(ctx->state));

	if (tctx->hmac) {
		memcpy(ctx->state.digest, tctx->istate, sizeof(tctx->istate));
		ctx->state.count = mtk_sha_bs(tctx->alg);
		return 0;
	}

	switch (tctx->alg) {
	case MTK_SHA224:
		mtk_sha_state32(ctx->state.digest, sha224_iv);
		break;
	case MTK_SHA256:
		mtk_sha_state32(ctx->state.digest, sha256_iv);
		break;
	case MTK_SHA384:
		mtk_sha_state64(ctx->state.digest, sha384_iv);
		break;
	case MTK_SHA512:
		mtk_sha_state64(ctx->state.digest, sha512_iv);
		break;
	}
	ctx->state.count = 0;

	return 0;
}

/*
 * The hash interface hands in whole blocks plus what does not fill one.
 * The blocks go through the engine; the rest is counted back to it.
 */
static int mtk_sha_update(struct ahash_request *req)
{
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);

	ctx->final = false;
	ctx->total = round_down(req->nbytes, mtk_sha_bs(tctx->alg));
	if (!ctx->total)
		return req->nbytes;

	return mtk_sha_enqueue(req);
}

static int mtk_sha_finup(struct ahash_request *req)
{
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);

	ctx->final = true;
	ctx->total = req->nbytes;

	return mtk_sha_enqueue(req);
}

static int mtk_sha_digest(struct ahash_request *req)
{
	return mtk_sha_init(req) ?: mtk_sha_finup(req);
}

static int mtk_sha_export(struct ahash_request *req, void *out)
{
	const struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);

	memcpy(out, &ctx->state, sizeof(ctx->state));
	return 0;
}

static int mtk_sha_import(struct ahash_request *req, const void *in)
{
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(req);

	memcpy(&ctx->state, in, sizeof(ctx->state));
	return 0;
}

static int mtk_sha_setkey(struct crypto_ahash *tfm, const u8 *key,
			  u32 keylen)
{
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(tfm);

	switch (tctx->alg) {
	case MTK_SHA224: {
		struct hmac_sha224_key k;

		hmac_sha224_preparekey(&k, key, keylen);
		mtk_sha_state32(tctx->istate, k.key.istate.h);
		tctx->ostate.s256 = k.key.ostate;
		memzero_explicit(&k, sizeof(k));
		break;
	}
	case MTK_SHA256: {
		struct hmac_sha256_key k;

		hmac_sha256_preparekey(&k, key, keylen);
		mtk_sha_state32(tctx->istate, k.key.istate.h);
		tctx->ostate.s256 = k.key.ostate;
		memzero_explicit(&k, sizeof(k));
		break;
	}
	case MTK_SHA384: {
		struct hmac_sha384_key k;

		hmac_sha384_preparekey(&k, key, keylen);
		mtk_sha_state64(tctx->istate, k.key.istate.h);
		tctx->ostate.s512 = k.key.ostate;
		memzero_explicit(&k, sizeof(k));
		break;
	}
	case MTK_SHA512: {
		struct hmac_sha512_key k;

		hmac_sha512_preparekey(&k, key, keylen);
		mtk_sha_state64(tctx->istate, k.key.istate.h);
		tctx->ostate.s512 = k.key.ostate;
		memzero_explicit(&k, sizeof(k));
		break;
	}
	}

	return 0;
}

static int mtk_sha_init_tfm(struct crypto_ahash *tfm, enum mtk_sha_alg alg,
			    bool hmac)
{
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(tfm);

	memset(tctx, 0, sizeof(*tctx));
	tctx->alg = alg;
	tctx->hmac = hmac;

	return mtk_sha_find_dev(tctx) ? 0 : -ENODEV;
}

#define MTK_SHA_INIT(name, alg, hmac)					\
static int name(struct crypto_ahash *tfm)				\
{									\
	return mtk_sha_init_tfm(tfm, alg, hmac);			\
}

MTK_SHA_INIT(mtk_sha224_init_tfm, MTK_SHA224, false)
MTK_SHA_INIT(mtk_sha256_init_tfm, MTK_SHA256, false)
MTK_SHA_INIT(mtk_sha384_init_tfm, MTK_SHA384, false)
MTK_SHA_INIT(mtk_sha512_init_tfm, MTK_SHA512, false)
MTK_SHA_INIT(mtk_hmac_sha224_init_tfm, MTK_SHA224, true)
MTK_SHA_INIT(mtk_hmac_sha256_init_tfm, MTK_SHA256, true)
MTK_SHA_INIT(mtk_hmac_sha384_init_tfm, MTK_SHA384, true)
MTK_SHA_INIT(mtk_hmac_sha512_init_tfm, MTK_SHA512, true)

/*
 * No fallback: the state is the engine's, not that of the generic code, and
 * the driver should not need the generic hashes to be there.
 */
#define MTK_SHA_ALG(xname, xdriver, xds, xbs, xinit, xsetkey)		\
{									\
	.init		= mtk_sha_init,					\
	.update		= mtk_sha_update,				\
	.finup		= mtk_sha_finup,				\
	.digest		= mtk_sha_digest,				\
	.export		= mtk_sha_export,				\
	.import		= mtk_sha_import,				\
	.setkey		= xsetkey,					\
	.init_tfm	= xinit,					\
	.halg.digestsize = xds,						\
	.halg.statesize	= sizeof(struct mtk_sha_state),			\
	.halg.base	= {						\
		.cra_name		= xname,			\
		.cra_driver_name	= xdriver,			\
		.cra_priority		= 400,				\
		.cra_flags		= CRYPTO_ALG_ASYNC |		\
					  CRYPTO_ALG_NO_FALLBACK |	\
					  CRYPTO_ALG_KERN_DRIVER_ONLY |	\
					  CRYPTO_AHASH_ALG_BLOCK_ONLY |	\
					  CRYPTO_AHASH_ALG_FINUP_MAX,	\
		.cra_blocksize		= xbs,				\
		.cra_ctxsize		= sizeof(struct mtk_sha_ctx),	\
		.cra_reqsize		= sizeof(struct mtk_sha_reqctx),\
		.cra_module		= THIS_MODULE,			\
	}								\
}

static struct ahash_alg mtk_sha_algs[] = {
	MTK_SHA_ALG("sha224", "sha224-eip97", SHA224_DIGEST_SIZE,
		    SHA224_BLOCK_SIZE, mtk_sha224_init_tfm, NULL),
	MTK_SHA_ALG("sha256", "sha256-eip97", SHA256_DIGEST_SIZE,
		    SHA256_BLOCK_SIZE, mtk_sha256_init_tfm, NULL),
	MTK_SHA_ALG("sha384", "sha384-eip97", SHA384_DIGEST_SIZE,
		    SHA384_BLOCK_SIZE, mtk_sha384_init_tfm, NULL),
	MTK_SHA_ALG("sha512", "sha512-eip97", SHA512_DIGEST_SIZE,
		    SHA512_BLOCK_SIZE, mtk_sha512_init_tfm, NULL),
	MTK_SHA_ALG("hmac(sha224)", "hmac-sha224-eip97", SHA224_DIGEST_SIZE,
		    SHA224_BLOCK_SIZE, mtk_hmac_sha224_init_tfm, mtk_sha_setkey),
	MTK_SHA_ALG("hmac(sha256)", "hmac-sha256-eip97", SHA256_DIGEST_SIZE,
		    SHA256_BLOCK_SIZE, mtk_hmac_sha256_init_tfm, mtk_sha_setkey),
	MTK_SHA_ALG("hmac(sha384)", "hmac-sha384-eip97", SHA384_DIGEST_SIZE,
		    SHA384_BLOCK_SIZE, mtk_hmac_sha384_init_tfm, mtk_sha_setkey),
	MTK_SHA_ALG("hmac(sha512)", "hmac-sha512-eip97", SHA512_DIGEST_SIZE,
		    SHA512_BLOCK_SIZE, mtk_hmac_sha512_init_tfm, mtk_sha_setkey),
};

static void mtk_sha_queue_task(unsigned long data)
{
	struct mtk_sha_rec *sha = (struct mtk_sha_rec *)data;

	mtk_sha_handle_queue(sha->cryp, NULL);
}

static void mtk_sha_done_task(unsigned long data)
{
	struct mtk_sha_rec *sha = (struct mtk_sha_rec *)data;
	struct mtk_sha_ctx *tctx = crypto_ahash_ctx(crypto_ahash_reqtfm(sha->req));
	struct mtk_sha_reqctx *ctx = ahash_request_ctx(sha->req);
	struct mtk_cryp *cryp = sha->cryp;

	int err = mtk_res_error(sha->res, sha->stat);

	dma_unmap_single(cryp->dev, sha->buf_dma, sha->buf_len, DMA_TO_DEVICE);
	dma_unmap_single(cryp->dev, sha->info_dma, sizeof(*sha->info),
			 DMA_BIDIRECTIONAL);
	if (err) {
		dev_err_ratelimited(cryp->dev,
				    "SHA packet failed: status %08x, descriptor %08x, token %08x\n",
				    sha->stat, sha->res->hdr, sha->res->ct);
		/* a hash has no tag to be wrong: all of it is an I/O error */
		mtk_sha_finish_req(cryp, sha, -EIO);
		return;
	}
	/*
	 * Only the words of this hash. The rest of the buffer may still hold
	 * the state of somebody else's SHA-512.
	 */
	memcpy(ctx->state.digest, sha->info->digest,
	       mtk_sha_words(tctx->alg) * sizeof(u32));

	mtk_sha_step(cryp, sha);
}

/* With sha->lock held, see mtk_aes_take_result(). */
static bool mtk_sha_take_result(struct mtk_sha_rec *sha)
{
	struct mtk_cryp *cryp = sha->cryp;
	u32 val = mtk_sha_read(cryp, RDR_STAT(sha->id));

	mtk_sha_write(cryp, RDR_STAT(sha->id), val);
	if (!sha->sent)
		return false;

	sha->sent = false;
	sha->stat = val;
	mtk_sha_write(cryp, RDR_PROC_COUNT(sha->id), MTK_CNT_RST);
	mtk_sha_write(cryp, RDR_THRESH(sha->id),
		      MTK_RDR_PROC_THRESH | MTK_RDR_PROC_MODE);
	tasklet_schedule(&sha->done_task);
	return true;
}

static irqreturn_t mtk_sha_irq(int irq, void *dev_id)
{
	struct mtk_sha_rec *sha = (struct mtk_sha_rec *)dev_id;
	struct mtk_cryp *cryp = sha->cryp;
	unsigned long flags;
	bool taken;

	mtk_stat_inc(cryp, MTK_STAT_INTERRUPTS);
	spin_lock_irqsave(&sha->lock, flags);
	taken = mtk_sha_take_result(sha);
	spin_unlock_irqrestore(&sha->lock, flags);

	if (!taken) {
		/* see mtk_aes_irq() */
		dev_warn_ratelimited(cryp->dev,
				     "SHA interrupt when no active requests.\n");
		return IRQ_NONE;
	}
	return IRQ_HANDLED;
}

/* The watchdog's view of the ring, see eip97-platform.h and eip97-aes.c. */
bool mtk_sha_busy(struct mtk_cryp *cryp)
{
	struct mtk_sha_rec *sha = cryp->sha[0];
	unsigned long flags;
	bool busy;

	spin_lock_irqsave(&sha->lock, flags);
	busy = sha->flags & SHA_FLAGS_BUSY;
	spin_unlock_irqrestore(&sha->lock, flags);
	return busy;
}

bool mtk_sha_late(struct mtk_cryp *cryp)
{
	struct mtk_sha_rec *sha = cryp->sha[0];
	bool late = false, found = false;
	unsigned long flags;

	/* see mtk_aes_late() */
	spin_lock_irqsave(&sha->lock, flags);
	if (sha->sent && !time_before(jiffies, sha->deadline)) {
		if (mtk_sha_read(cryp, RDR_PROC_COUNT(sha->id)) & MTK_PROC_PKT_MSK)
			found = mtk_sha_take_result(sha);
		else
			late = true;
	}
	spin_unlock_irqrestore(&sha->lock, flags);

	if (found)
		dev_warn(cryp->dev, "SHA result was there without its interrupt\n");
	return late;
}

void mtk_sha_freeze(struct mtk_cryp *cryp)
{
	struct mtk_sha_rec *sha = cryp->sha[0];
	unsigned long flags;
	bool starting;

	spin_lock_irqsave(&sha->lock, flags);
	sha->hold = true;
	spin_unlock_irqrestore(&sha->lock, flags);
	do {
		spin_lock_irqsave(&sha->lock, flags);
		starting = sha->starting;
		spin_unlock_irqrestore(&sha->lock, flags);
		if (starting)
			usleep_range(100, 200);
	} while (starting);
	disable_irq(cryp->irq[MTK_RING_SHA]);
	tasklet_kill(&sha->done_task);
}

void mtk_sha_thaw(struct mtk_cryp *cryp, bool restarted)
{
	struct mtk_sha_rec *sha = cryp->sha[0];
	unsigned long flags;
	bool busy;

	enable_irq(cryp->irq[MTK_RING_SHA]);
	spin_lock_irqsave(&sha->lock, flags);
	busy = sha->flags & SHA_FLAGS_BUSY;
	sha->hold = false;
	sha->dead = false;
	if (restarted)
		sha->sent = false;
	spin_unlock_irqrestore(&sha->lock, flags);
	if (busy && restarted) {
		/* The engine has been reset: it is done with this memory. */
		dma_unmap_single(cryp->dev, sha->buf_dma, sha->buf_len,
				 DMA_TO_DEVICE);
		dma_unmap_single(cryp->dev, sha->info_dma, sizeof(*sha->info),
				 DMA_BIDIRECTIONAL);
		mtk_stat_inc(cryp, MTK_STAT_TIMEOUTS);
		local_bh_disable();
		mtk_sha_finish_req(cryp, sha, -ETIMEDOUT);
		local_bh_enable();
	} else {
		tasklet_schedule(&sha->queue_task);
	}
}

void mtk_sha_fail(struct mtk_cryp *cryp)
{
	struct mtk_sha_rec *sha = cryp->sha[0];
	struct crypto_async_request *areq, *backlog;
	unsigned long flags;

	/* see mtk_aes_fail() */
	for (;;) {
		spin_lock_irqsave(&sha->lock, flags);
		sha->dead = true;
		backlog = crypto_get_backlog(&sha->queue);
		areq = crypto_dequeue_request(&sha->queue);
		spin_unlock_irqrestore(&sha->lock, flags);
		if (!areq)
			break;

		local_bh_disable();
		if (backlog)
			crypto_request_complete(backlog, -EINPROGRESS);
		crypto_request_complete(areq, -EIO);
		local_bh_enable();
	}
}

static int mtk_sha_record_init(struct mtk_cryp *cryp)
{
	struct mtk_sha_rec *sha;

	sha = kzalloc(sizeof(*sha), GFP_KERNEL);
	if (!sha)
		return -ENOMEM;

	sha->info = kzalloc(sizeof(*sha->info), GFP_KERNEL);
	sha->buf = (void *)__get_free_pages(GFP_KERNEL, SHA_BUF_ORDER);
	if (!sha->info || !sha->buf) {
		free_pages((unsigned long)sha->buf, SHA_BUF_ORDER);
		kfree(sha->info);
		kfree(sha);
		return -ENOMEM;
	}

	sha->cryp = cryp;
	sha->id = MTK_RING_SHA;
	spin_lock_init(&sha->lock);
	crypto_init_queue(&sha->queue, SHA_QUEUE_SIZE);
	tasklet_init(&sha->queue_task, mtk_sha_queue_task, (unsigned long)sha);
	tasklet_init(&sha->done_task, mtk_sha_done_task, (unsigned long)sha);
	cryp->sha[0] = sha;

	return 0;
}

static void mtk_sha_record_free(struct mtk_cryp *cryp, bool quiet)
{
	struct mtk_sha_rec *sha = cryp->sha[0];

	tasklet_kill(&sha->done_task);
	tasklet_kill(&sha->queue_task);
	if (!quiet)
		return;

	free_pages((unsigned long)sha->buf, SHA_BUF_ORDER);
	kfree(sha->info);
	kfree(sha);
	cryp->sha[0] = NULL;
}

int mtk_sha_rec_init(struct mtk_cryp *cryp)
{
	int err;

	err = mtk_sha_record_init(cryp);
	if (err)
		return err;

	err = devm_request_irq(cryp->dev, cryp->irq[MTK_RING_SHA], mtk_sha_irq,
			       0, "eip97-sha", cryp->sha[0]);
	if (err) {
		dev_err(cryp->dev, "unable to request sha irq.\n");
		mtk_sha_record_free(cryp, true);
		return err;
	}

	/* The result ring of SHA raises the line of its own controller */
	mtk_sha_write(cryp, AIC_ENABLE_SET(MTK_RING_SHA), MTK_IRQ_RDR1);
	return 0;
}

void mtk_sha_rec_free(struct mtk_cryp *cryp, bool quiet)
{
	/* see mtk_aes_rec_free() */
	mtk_sha_write(cryp, AIC_ENABLE_CLR(MTK_RING_SHA), MTK_IRQ_RDR1);
	devm_free_irq(cryp->dev, cryp->irq[MTK_RING_SHA], cryp->sha[0]);
	mtk_sha_record_free(cryp, quiet);
}

int mtk_hash_alg_register(struct mtk_cryp *cryp)
{
	int err;

	INIT_LIST_HEAD(&cryp->sha_list);
	spin_lock(&mtk_sha.lock);
	list_add_tail(&cryp->sha_list, &mtk_sha.dev_list);
	spin_unlock(&mtk_sha.lock);

	err = crypto_register_ahashes(mtk_sha_algs, ARRAY_SIZE(mtk_sha_algs));
	if (err) {
		spin_lock(&mtk_sha.lock);
		list_del(&cryp->sha_list);
		spin_unlock(&mtk_sha.lock);
		dev_err(cryp->dev, "SHA initialization failed.\n");
	}
	return err;
}

void mtk_hash_alg_unregister(struct mtk_cryp *cryp)
{
	spin_lock(&mtk_sha.lock);
	list_del(&cryp->sha_list);
	spin_unlock(&mtk_sha.lock);

	crypto_unregister_ahashes(mtk_sha_algs, ARRAY_SIZE(mtk_sha_algs));
}
