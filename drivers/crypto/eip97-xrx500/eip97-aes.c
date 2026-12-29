// SPDX-License-Identifier: GPL-2.0-only
/*
 * Cryptographic API.
 *
 * Driver for EIP97 AES acceleration.
 *
 * Copyright (c) 2016 Ryder Lee <ryder.lee@mediatek.com>
 * Copyright (C) 2026 Marc Torlo <github@torlo.de>
 *
 * Some ideas are from atmel-aes.c drivers.
 */

#include <crypto/aes.h>
#include <crypto/gcm.h>
#include <crypto/internal/skcipher.h>
#include "eip97-platform.h"

#define AES_QUEUE_SIZE		512
/*
 * The bounce buffer for requests that the engine cannot take from where
 * they are: pieces that are not whole blocks or not aligned. 64 KiB is the
 * largest packet IPsec hands in, and well above a TLS record, which with
 * its header and tag is 22 bytes more than 16 KiB.
 */
#define AES_BUF_SIZE		SZ_64K
#define AES_BUF_ORDER		get_order(AES_BUF_SIZE)
#define AES_MAX_STATE_BUF_SIZE	SIZE_IN_WORDS(AES_KEYSIZE_256 + \
				AES_BLOCK_SIZE * 2)
#define AES_MAX_CT_SIZE		6

/*
 * Bit 21 would tell the engine to keep the context it has when the next
 * packet names the same address. The context of a transform stays where it
 * is while its key and IV change, so it has to be fetched every time.
 */
#define AES_CT_CTRL_HDR		mtk_w32(0x00020000)

/* AES-CBC/ECB/CTR/OFB/CFB command token */
#define AES_CMD0		mtk_w32(0x05000000)
#define AES_CMD1		mtk_w32(0x2d060000)
#define AES_CMD2		mtk_w32(0xe4a63806)
/* AES-GCM command token */
#define AES_GCM_CMD0		mtk_w32(0x0b000000)
/* in CMD0: the associated data are the last the hash gets, no text follows */
#define AES_GCM_CMD0_LAST	mtk_w32(0x00020000)
#define AES_GCM_CMD1		mtk_w32(0xa0800000)
#define AES_GCM_CMD2		mtk_w32(0x25000010)
#define AES_GCM_CMD3		mtk_w32(0x0f020000)
#define AES_GCM_CMD4		mtk_w32(0x21e60000)
#define AES_GCM_CMD5		mtk_w32(0x40e60000)
#define AES_GCM_CMD6		mtk_w32(0xd0070000)

/* AES transform information word 0 fields */
#define AES_TFM_BASIC_OUT	mtk_w32(0x4 << 0)
#define AES_TFM_BASIC_IN	mtk_w32(0x5 << 0)
#define AES_TFM_GCM_OUT		mtk_w32(0x6 << 0)
#define AES_TFM_GCM_IN		mtk_w32(0xf << 0)
#define AES_TFM_SIZE(x)		mtk_w32((x) << 8)
#define AES_TFM_128BITS		mtk_w32(0xb << 16)
#define AES_TFM_192BITS		mtk_w32(0xd << 16)
#define AES_TFM_256BITS		mtk_w32(0xf << 16)
#define AES_TFM_GHASH_DIGEST	mtk_w32(0x2 << 21)
#define AES_TFM_GHASH		mtk_w32(0x4 << 23)
/* AES transform information word 1 fields */
#define AES_TFM_ECB		mtk_w32(0x0 << 0)
#define AES_TFM_CBC		mtk_w32(0x1 << 0)
#define AES_TFM_OFB		mtk_w32(0x4 << 0)
#define AES_TFM_CFB128		mtk_w32(0x5 << 0)
#define AES_TFM_CTR_INIT	mtk_w32(0x2 << 0)	/* init counter to 1 */
#define AES_TFM_CTR_LOAD	mtk_w32(0x6 << 0)	/* load/reuse counter */
#define AES_TFM_3IV		mtk_w32(0x7 << 5)	/* using IV 0-2 */
#define AES_TFM_FULL_IV		mtk_w32(0xf << 5)	/* using IV 0-3 */
#define AES_TFM_IV_CTR_MODE	mtk_w32(0x1 << 10)
#define AES_TFM_ENC_HASH	mtk_w32(0x1 << 17)

/* AES flags */
#define AES_FLAGS_CIPHER_MSK	GENMASK(4, 0)
#define AES_FLAGS_ECB		BIT(0)
#define AES_FLAGS_CBC		BIT(1)
#define AES_FLAGS_CTR		BIT(2)
#define AES_FLAGS_OFB		BIT(3)
#define AES_FLAGS_CFB128	BIT(4)
#define AES_FLAGS_GCM		BIT(5)
#define AES_FLAGS_ENCRYPT	BIT(6)
#define AES_FLAGS_BUSY		BIT(7)

/**
 * mtk_aes_info - hardware information of AES
 * @cmd:	command token, hardware instruction
 * @tfm:	transform state of cipher algorithm.
 * @state:	contains keys and initial vectors.
 *
 * Memory layout of GCM buffer:
 * /-----------\
 * |  AES KEY  | 128/196/256 bits
 * |-----------|
 * |  HASH KEY | a string 128 zero bits encrypted using the block cipher
 * |-----------|
 * |    IVs    | 4 * 4 bytes
 * \-----------/
 *
 * The engine requires all these info to do:
 * - Commands decoding and control of the engine's data path.
 * - Coordinating hardware data fetch and store operations.
 * - Result token construction and output.
 */
struct mtk_aes_info {
	u32 cmd[AES_MAX_CT_SIZE];
	u32 tfm[2];
	u32 state[AES_MAX_STATE_BUF_SIZE];
};

/*
 * Everything that belongs to one request is here and not in the context of
 * the transform: requests of one transform are in the queue side by side,
 * and what one of them needs must not be where the next one writes.
 */
struct mtk_aes_reqctx {
	u64 mode;
	/* CBC decryption: the last block of ciphertext, the IV to hand back */
	u8 iv_out[AES_BLOCK_SIZE];

	/* what the engine reads for this request, and where it is mapped */
	struct mtk_aes_info info;
	dma_addr_t ct_dma;
	dma_addr_t tfm_dma;
	u32 ct_hdr;
	u32 ct_size;

	/* CTR: the counter block and how far the request has got */
	__be32 iv[AES_BLOCK_SIZE / sizeof(u32)];
	size_t offset;
	struct scatterlist src[2];
	struct scatterlist dst[2];

	/* GCM: length of the text without the tag */
	u32 textlen;
};

struct mtk_aes_base_ctx {
	struct mtk_cryp *cryp;
	u32 keylen;
	u32 key[12];
	u32 keymode;

	mtk_aes_fn start;
};

struct mtk_aes_ctx {
	struct mtk_aes_base_ctx	base;
};

struct mtk_aes_gcm_ctx {
	struct mtk_aes_base_ctx base;
};

struct mtk_aes_drv {
	struct list_head dev_list;
	/* Device list lock */
	spinlock_t lock;
};

static struct mtk_aes_drv mtk_aes = {
	.dev_list = LIST_HEAD_INIT(mtk_aes.dev_list),
	.lock = __SPIN_LOCK_UNLOCKED(mtk_aes.lock),
};

static inline u32 mtk_aes_read(struct mtk_cryp *cryp, u32 offset)
{
	return readl_relaxed(cryp->base + offset);
}

static inline void mtk_aes_write(struct mtk_cryp *cryp,
				 u32 offset, u32 value)
{
	writel_relaxed(value, cryp->base + offset);
}

static struct mtk_cryp *mtk_aes_find_dev(struct mtk_aes_base_ctx *ctx)
{
	struct mtk_cryp *cryp = NULL;
	struct mtk_cryp *tmp;

	spin_lock_bh(&mtk_aes.lock);
	if (!ctx->cryp) {
		list_for_each_entry(tmp, &mtk_aes.dev_list, aes_list) {
			cryp = tmp;
			break;
		}
		ctx->cryp = cryp;
	} else {
		cryp = ctx->cryp;
	}
	spin_unlock_bh(&mtk_aes.lock);

	return cryp;
}

static inline size_t mtk_aes_padlen(size_t len)
{
	len &= AES_BLOCK_SIZE - 1;
	return len ? AES_BLOCK_SIZE - len : 0;
}

/*
 * Can the engine work on the list as it is? It reads and writes pieces of
 * any length, wherever they begin. But it writes whole words, and when the
 * last one does not fit into the destination it gives the packet up with
 * "buffer overflow". With words set, a total that is not a number of words
 * goes through the bounce buffer; without it the rest of the last word is
 * given room in the buffer, see mtk_aes_dst_plan().
 */
static bool mtk_aes_check_aligned(struct scatterlist *sg, size_t len,
				  struct mtk_aes_dma *dma, bool words,
				  bool *limit)
{
	int nents;

	if (words && !IS_ALIGNED(len, sizeof(u32)))
		return false;

	for (nents = 0; sg; sg = sg_next(sg), ++nents) {
		/* more pieces than a request may put into the ring */
		if (nents >= MTK_DESC_SG_MAX) {
			*limit = true;
			return false;
		}

		if (len <= sg->length) {
			/*
			 * The one place where the list of the caller is
			 * changed, and it is noted which entry and by how
			 * much, so that it is put back whatever happens.
			 */
			dma->nents = nents + 1;
			dma->remainder = sg->length - len;
			dma->trimmed = dma->remainder ? sg : NULL;
			sg->length = len;
			return true;
		}

		len -= sg->length;
	}

	return false;
}

static inline void mtk_aes_set_mode(struct mtk_aes_rec *aes,
				    struct mtk_aes_reqctx *rctx)
{
	unsigned long flags;

	/* Clear all but persistent flags and set request flags. */
	spin_lock_irqsave(&aes->lock, flags);
	aes->flags = (aes->flags & AES_FLAGS_BUSY) | rctx->mode;
	spin_unlock_irqrestore(&aes->lock, flags);
	aes->rctx = rctx;
	/* Write key into state buffer */
	memcpy(rctx->info.state, aes->ctx->key, sizeof(aes->ctx->key));
}

/* Gives the entry that was shortened its length back, once. */
static inline void mtk_aes_restore_sg(struct mtk_aes_dma *dma)
{
	if (dma->trimmed)
		dma->trimmed->length += dma->remainder;
	dma->trimmed = NULL;
	dma->remainder = 0;
}

/*
 * The lists of the caller as they were handed in. This is on every way out
 * of a request once mtk_aes_check_aligned() has been at them: when the
 * request is done, when it cannot be mapped, when it does not fit.
 */
static void mtk_aes_restore(struct mtk_aes_rec *aes)
{
	mtk_aes_restore_sg(&aes->src);
	mtk_aes_restore_sg(&aes->dst);
}

static inline void mtk_aes_dma_init(struct mtk_aes_rec *aes,
				    struct scatterlist *src,
				    struct scatterlist *dst)
{
	aes->src.sg = src;
	aes->src.trimmed = NULL;
	aes->src.remainder = 0;
	aes->dst.sg = dst;
	aes->dst.trimmed = NULL;
	aes->dst.remainder = 0;
	aes->real_dst = dst;
	aes->src_extra = 0;
	aes->edge_len = 0;
}

static inline int mtk_aes_complete(struct mtk_cryp *cryp,
				   struct mtk_aes_rec *aes,
				   int err)
{
	struct crypto_async_request *areq;
	unsigned long flags;

	spin_lock_irqsave(&aes->lock, flags);
	areq = aes->areq;
	aes->flags &= ~AES_FLAGS_BUSY;
	spin_unlock_irqrestore(&aes->lock, flags);
	mtk_stat_inc(cryp, MTK_STAT_AES_REQUESTS);

	/*
	 * Without the lock: the callback may hand in the next request. From
	 * here on the record may belong to that one.
	 */
	crypto_request_complete(areq, err);
	/* Handle new request */
	tasklet_schedule(&aes->queue_task);
	return err;
}

static bool mtk_aes_take_result(struct mtk_aes_rec *aes);

/*
 * Write descriptors for processing. This will configure the engine, load
 * the transform information and then start the packet processing.
 */
/*
 * A CPU whose DMA is not coherent may have a cache line of the destination
 * in its cache while the engine writes to the memory behind it, and then
 * the caller reads what was there before, or the old bytes are written back
 * over the new ones. Mapping the destination empties the cache, but only
 * until somebody touches the line again. Nobody has a reason to touch the
 * destination of a request that is under way, but the line at either end of
 * a piece also holds what lies beside the piece, and that is not ours: kTLS
 * writes the header of the next record there while this one is encrypted.
 *
 * So the engine writes into the memory of the caller only the cache lines
 * that a piece fills completely. What a piece has before its first whole
 * line (head) and after its last (tail) the engine writes into the buffer
 * of the driver, and mtk_aes_edges_back() copies it when the packet is done.
 *
 * The line is that of the caches of this CPU, 32 bytes in the xRX500.
 * dma_get_cache_alignment() would be on the safe side with the 128 bytes it
 * has for any MIPS, and four times the bytes would be copied.
 */
static inline u32 mtk_aes_line(void)
{
	return max(cpu_dcache_line_size(), cpu_scache_line_size());
}

static inline void mtk_aes_cut(u32 start, u32 len, u32 *head, u32 *tail)
{
	u32 line = mtk_aes_line();

	*head = min(len, -start & (line - 1));
	*tail = (len - *head) & (line - 1);
}

/*
 * The result descriptors that the out bytes of the result take in the list,
 * and in *edge how many bytes of them go through the buffer. Edges that
 * follow each other, the tail of one piece and the head of the next, share
 * a descriptor. The engine writes whole words: when the result does not end
 * on one, the rest of the word is written into the buffer as well. And it
 * wants a descriptor for its verdict also when it writes nothing.
 */
static inline u32 mtk_aes_pad(size_t out)
{
	return out ? -out & (sizeof(u32) - 1) : sizeof(u32);
}

static u32 mtk_aes_dst_plan(struct scatterlist *sg, size_t out, u32 *edge)
{
	u32 pad = mtk_aes_pad(out), cnt = 0, e = 0, head, tail;
	bool at_edge = false;

	for (; sg && out; sg = sg_next(sg)) {
		u32 l = min_t(size_t, sg->length, out);

		mtk_aes_cut(sg->offset, l, &head, &tail);
		if (head) {
			cnt += !at_edge;
			at_edge = true;
		}
		if (l - head - tail) {
			cnt++;
			at_edge = false;
		}
		if (tail) {
			cnt += !at_edge;
			at_edge = true;
		}
		e += head + tail;
		out -= l;
	}
	if (pad)
		cnt += !at_edge;
	*edge = e + pad;

	return cnt;
}

/*
 * Can the engine write the result into the list of the caller? src_buf is
 * what the buffer holds of the source when that goes through it.
 */
static bool mtk_aes_dst_direct(struct mtk_aes_rec *aes, struct scatterlist *sg,
			       size_t src_buf)
{
	u32 off = ALIGN(src_buf, mtk_aes_line()), edge, pad;

	if (mtk_aes_dst_plan(sg, aes->out_len, &edge) > MTK_DESC_SG_MAX ||
	    off + edge > AES_BUF_SIZE)
		return false;

	aes->edge_off = off;
	aes->edge_len = edge;
	if (edge) {
		pad = mtk_aes_pad(aes->out_len);
		mtk_stat_add(aes->cryp, MTK_STAT_EDGE_COPY_BYTES, edge - pad);
		mtk_stat_add(aes->cryp, MTK_STAT_EDGE_PAD_BYTES, pad);
	}

	return true;
}

/*
 * The edges of the result, from the buffer to where they belong. An edge
 * lies within a cache line and so within a page.
 */
static inline void mtk_aes_edge_back(struct scatterlist *sg, u32 at,
				     const u8 *from, u32 n)
{
	u32 off = sg->offset + at;

	memcpy_to_page(sg_page(sg) + (off >> PAGE_SHIFT), offset_in_page(off),
		       from, n);
}

static void mtk_aes_edges_back(struct mtk_aes_rec *aes)
{
	const u8 *from = aes->buf + aes->edge_off;
	struct scatterlist *sg = aes->real_dst;
	size_t out = aes->out_len;
	u32 head, tail;

	if (!aes->edge_len)
		return;

	for (; sg && out; sg = sg_next(sg)) {
		u32 l = min_t(size_t, sg->length, out);

		mtk_aes_cut(sg->offset, l, &head, &tail);
		if (head)
			mtk_aes_edge_back(sg, 0, from, head);
		from += head;
		if (tail)
			mtk_aes_edge_back(sg, l - tail, from, tail);
		from += tail;
		out -= l;
	}
}

static int mtk_aes_xmit(struct mtk_cryp *cryp, struct mtk_aes_rec *aes)
{
	struct mtk_ring *ring = cryp->ring[aes->id];
	struct mtk_desc *cmd = NULL, *res = NULL;
	struct scatterlist *ssg = aes->src.sg, *dsg = aes->dst.sg;
	u32 slen = aes->src.sg_len, dlen = aes->dst.sg_len;
	size_t out = aes->out_len;
	unsigned long flags;
	bool poll;
	int nents;

	/* Write command descriptors */
	for (nents = 0; nents < slen; ++nents, ssg = sg_next(ssg)) {
		cmd = ring->cmd_next;
		cmd->hdr = MTK_DESC_BUF_LEN(sg_dma_len(ssg));
		cmd->buf = mtk_w32(sg_dma_address(ssg));

		if (nents == 0) {
			cmd->hdr |= MTK_DESC_FIRST |
				    MTK_DESC_CT_LEN(aes->rctx->ct_size);
			cmd->ct = mtk_w32(aes->rctx->ct_dma);
			cmd->ct_hdr = aes->rctx->ct_hdr;
			cmd->tfm = mtk_w32(aes->rctx->tfm_dma);
		}

		/* Shift ring buffer and check boundary */
		if (++ring->cmd_next == ring->cmd_base + MTK_DESC_NUM)
			ring->cmd_next = ring->cmd_base;
	}
	/*
	 * The last piece may be mapped with more than the input, see
	 * mtk_aes_gcm_dma(). The engine must not read that: it takes the
	 * difference to the length in the token for an error.
	 */
	if (aes->src_extra)
		cmd->hdr -= MTK_DESC_BUF_LEN(aes->src_extra);
	cmd->hdr |= MTK_DESC_LAST;

	/*
	 * Prepare result descriptors, and no more of them than the engine
	 * writes to. It puts what it has to say about the packet, a tag
	 * that does not match among it, into the last descriptor it used.
	 * That has to be the last one it was given, which is where
	 * mtk_aes_done_task() looks. A list that is decrypted in place is
	 * mapped with the tag, and the tag is not written: pieces that hold
	 * nothing but the tag are left out here.
	 */
	if (aes->dst.sg == &aes->aligned_sg) {
		res = ring->res_next;
		res->hdr = MTK_DESC_FIRST | MTK_DESC_BUF_LEN(sg_dma_len(dsg));
		res->buf = mtk_w32(sg_dma_address(dsg));
		if (++ring->res_next == ring->res_base + MTK_DESC_NUM)
			ring->res_next = ring->res_base;
		dlen = 1;
	} else {
		dma_addr_t edge = aes->edge_dma;
		u32 part[3], head, tail, i;
		bool at_edge = false;

		/*
		 * The same walk as mtk_aes_dst_plan(), over the pieces as
		 * the caller made them: nothing in front of this engine
		 * joins them when they are mapped.
		 */
		for (dlen = 0; out; dsg = sg_next(dsg)) {
			u32 l = min_t(size_t, dsg->length, out);

			mtk_aes_cut(dsg->offset, l, &head, &tail);
			part[0] = head;
			part[1] = l - head - tail;
			part[2] = tail;
			out -= l;
			for (i = 0; i < 3; i++) {
				if (!part[i])
					continue;
				if (i != 1 && at_edge) {
					/* goes on behind the edge before it */
					res->hdr += MTK_DESC_BUF_LEN(part[i]);
					edge += part[i];
					continue;
				}
				res = ring->res_next;
				res->hdr = MTK_DESC_BUF_LEN(part[i]);
				if (i == 1) {
					res->buf = mtk_w32(sg_dma_address(dsg) + head);
				} else {
					res->buf = mtk_w32(edge);
					edge += part[i];
				}
				at_edge = i != 1;
				if (!dlen++)
					res->hdr |= MTK_DESC_FIRST;
				if (++ring->res_next == ring->res_base + MTK_DESC_NUM)
					ring->res_next = ring->res_base;
			}
		}
		/* room for the rest of the last word */
		head = mtk_aes_pad(aes->out_len);
		if (head && at_edge) {
			res->hdr += MTK_DESC_BUF_LEN(head);
		} else if (head) {
			res = ring->res_next;
			res->hdr = MTK_DESC_BUF_LEN(head);
			res->buf = mtk_w32(edge);
			if (!dlen++)
				res->hdr |= MTK_DESC_FIRST;
			if (++ring->res_next == ring->res_base + MTK_DESC_NUM)
				ring->res_next = ring->res_base;
		}
	}
	res->hdr |= MTK_DESC_LAST;

	/* Pointer to current result descriptor */
	ring->res_prev = res;

	/*
	 * Make sure that all changes to the DMA ring are done before we
	 * start engine.
	 */
	wmb();
	spin_lock_irqsave(&aes->lock, flags);
	aes->sent = true;
	aes->deadline = jiffies + MTK_REQ_TIMEOUT;
	spin_unlock_irqrestore(&aes->lock, flags);
	mtk_cryp_watch(cryp);
	/* Start DMA transfer */
	/*
	 * A small packet is waited for here, see MTK_POLL_BYTES; its
	 * interrupt is kept back for that long.
	 */
	poll = aes->total <= MTK_POLL_BYTES;
	if (poll)
		mtk_aes_write(cryp, AIC_ENABLE_CLR(MTK_RING_AES), MTK_IRQ_RDR0);
	mtk_aes_write(cryp, RDR_PREP_COUNT(aes->id), MTK_DESC_CNT(dlen));
	mtk_aes_write(cryp, CDR_PREP_COUNT(aes->id), MTK_DESC_CNT(slen));
	if (poll) {
		bool taken = false;

		if (mtk_poll_result(cryp, aes->id, aes->total)) {
			spin_lock_irqsave(&aes->lock, flags);
			taken = mtk_aes_take_result(aes);
			spin_unlock_irqrestore(&aes->lock, flags);
		}
		mtk_stat_inc(cryp, taken ? MTK_STAT_POLLED :
					   MTK_STAT_POLL_MISSED);
		/* a packet that was not there in time comes by its interrupt */
		mtk_aes_write(cryp, AIC_ENABLE_SET(MTK_RING_AES), MTK_IRQ_RDR0);
	}

	return -EINPROGRESS;
}

static void mtk_aes_unmap_sg(struct mtk_cryp *cryp, struct mtk_aes_rec *aes)
{
	if (aes->src.sg == aes->dst.sg) {
		dma_unmap_sg(cryp->dev, aes->src.sg, aes->src.nents,
			     DMA_BIDIRECTIONAL);
	} else {
		dma_unmap_sg(cryp->dev, aes->dst.sg, aes->dst.nents,
			     DMA_BIDIRECTIONAL);
		dma_unmap_sg(cryp->dev, aes->src.sg, aes->src.nents,
			     DMA_TO_DEVICE);
	}
}

static void mtk_aes_unmap(struct mtk_cryp *cryp, struct mtk_aes_rec *aes,
			  int err)
{
	dma_unmap_single(cryp->dev, aes->rctx->ct_dma, sizeof(aes->rctx->info),
			 DMA_TO_DEVICE);

	mtk_aes_unmap_sg(cryp, aes);
	if (aes->edge_len)
		dma_unmap_single(cryp->dev, aes->edge_dma, aes->edge_len,
				 DMA_FROM_DEVICE);
	mtk_aes_restore(aes);

	/*
	 * Back from the bounce buffer goes what the engine has written as its
	 * result, no byte more, and only when the engine calls it good: the
	 * text of a GCM packet whose tag is wrong is not for the caller. The
	 * associated data stay as they are in the destination, as with the
	 * GCM of the kernel.
	 */
	if (aes->dst.sg == &aes->aligned_sg) {
		if (!err)
			sg_pcopy_from_buffer(aes->real_dst,
					     sg_nents(aes->real_dst),
					     aes->buf + aes->out_skip,
					     aes->out_len - aes->out_skip,
					     aes->out_skip);
		return;
	}

	/*
	 * Without the buffer the engine has written most of it there
	 * already, and the edges follow when it has written them: not after
	 * a packet that it did not finish, they would be what an earlier
	 * request left in the buffer.
	 */
	if (!err || err == -EBADMSG)
		mtk_aes_edges_back(aes);
	if (err && (aes->flags & AES_FLAGS_GCM) &&
	    !(aes->flags & AES_FLAGS_ENCRYPT))
		sg_zero_buffer(aes->real_dst, sg_nents(aes->real_dst),
			       aes->out_len - aes->out_skip, aes->out_skip);
}

/* A request that does not get as far as the engine. */
static int mtk_aes_abort(struct mtk_cryp *cryp, struct mtk_aes_rec *aes,
			 int err)
{
	mtk_aes_restore(aes);
	return mtk_aes_complete(cryp, aes, err);
}

static int mtk_aes_map(struct mtk_cryp *cryp, struct mtk_aes_rec *aes)
{
	struct mtk_aes_info *info = &aes->rctx->info;

	aes->rctx->ct_dma = dma_map_single(cryp->dev, info, sizeof(*info),
				     DMA_TO_DEVICE);
	if (unlikely(dma_mapping_error(cryp->dev, aes->rctx->ct_dma)))
		goto exit;

	aes->rctx->tfm_dma = aes->rctx->ct_dma + sizeof(info->cmd);

	if (aes->src.sg == aes->dst.sg) {
		aes->src.sg_len = dma_map_sg(cryp->dev, aes->src.sg,
					     aes->src.nents,
					     DMA_BIDIRECTIONAL);
		aes->dst.sg_len = aes->src.sg_len;
		if (unlikely(!aes->src.sg_len))
			goto sg_map_err;
	} else {
		aes->src.sg_len = dma_map_sg(cryp->dev, aes->src.sg,
					     aes->src.nents, DMA_TO_DEVICE);
		if (unlikely(!aes->src.sg_len))
			goto sg_map_err;

		/*
		 * Not DMA_FROM_DEVICE, although the engine only writes there:
		 * for that a CPU whose DMA is not coherent throws away the
		 * whole cache lines of the range, and with them what the
		 * caller has just written next to a destination that does
		 * not begin and end on a cache line.
		 */
		aes->dst.sg_len = dma_map_sg(cryp->dev, aes->dst.sg,
					     aes->dst.nents, DMA_BIDIRECTIONAL);
		if (unlikely(!aes->dst.sg_len)) {
			dma_unmap_sg(cryp->dev, aes->src.sg, aes->src.nents,
				     DMA_TO_DEVICE);
			goto sg_map_err;
		}
	}

	if (aes->edge_len) {
		aes->edge_dma = dma_map_single(cryp->dev,
					       aes->buf + aes->edge_off,
					       aes->edge_len, DMA_FROM_DEVICE);
		if (unlikely(dma_mapping_error(cryp->dev, aes->edge_dma))) {
			mtk_aes_unmap_sg(cryp, aes);
			goto sg_map_err;
		}
	}

	return mtk_aes_xmit(cryp, aes);

sg_map_err:
	dma_unmap_single(cryp->dev, aes->rctx->ct_dma, sizeof(*info), DMA_TO_DEVICE);
exit:
	return mtk_aes_abort(cryp, aes, -EINVAL);
}

/* Initialize transform information of CBC/ECB/CTR/OFB/CFB mode */
static void mtk_aes_info_init(struct mtk_cryp *cryp, struct mtk_aes_rec *aes,
			      size_t len)
{
	struct skcipher_request *req = skcipher_request_cast(aes->areq);
	struct mtk_aes_base_ctx *ctx = aes->ctx;
	struct mtk_aes_info *info = &aes->rctx->info;
	u32 cnt = 0;

	aes->rctx->ct_hdr = AES_CT_CTRL_HDR | mtk_w32(len);
	info->cmd[cnt++] = AES_CMD0 | mtk_w32(len);
	info->cmd[cnt++] = AES_CMD1;

	info->tfm[0] = AES_TFM_SIZE(ctx->keylen) | ctx->keymode;
	if (aes->flags & AES_FLAGS_ENCRYPT)
		info->tfm[0] |= AES_TFM_BASIC_OUT;
	else
		info->tfm[0] |= AES_TFM_BASIC_IN;

	switch (aes->flags & AES_FLAGS_CIPHER_MSK) {
	case AES_FLAGS_CBC:
		info->tfm[1] = AES_TFM_CBC;
		break;
	case AES_FLAGS_ECB:
		info->tfm[1] = AES_TFM_ECB;
		goto ecb;
	case AES_FLAGS_CTR:
		info->tfm[1] = AES_TFM_CTR_LOAD;
		goto ctr;
	case AES_FLAGS_OFB:
		info->tfm[1] = AES_TFM_OFB;
		break;
	case AES_FLAGS_CFB128:
		info->tfm[1] = AES_TFM_CFB128;
		break;
	default:
		/* Should not happen... */
		return;
	}

	mtk_state_copy(info->state + ctx->keylen, req->iv, AES_BLOCK_SIZE);
ctr:
	info->tfm[0] += AES_TFM_SIZE(SIZE_IN_WORDS(AES_BLOCK_SIZE));
	info->tfm[1] |= AES_TFM_FULL_IV;
	info->cmd[cnt++] = AES_CMD2;
ecb:
	aes->rctx->ct_size = cnt;
}

/* One packet for the engine: what it reads and what is copied for it. */
static void mtk_aes_count(struct mtk_cryp *cryp, size_t len, size_t in,
			  size_t out, bool src_direct, bool dst_direct)
{
	mtk_stat_add(cryp, MTK_STAT_AES_BYTES, len);
	if (src_direct && dst_direct)
		mtk_stat_inc(cryp, MTK_STAT_DMA_DIRECT);
	if (!src_direct)
		mtk_stat_inc(cryp, MTK_STAT_BOUNCE_SRC);
	if (!dst_direct)
		mtk_stat_inc(cryp, MTK_STAT_BOUNCE_DST);
	if (in + out)
		mtk_stat_add(cryp, MTK_STAT_BOUNCE_BYTES, in + out);
}

static int mtk_aes_dma(struct mtk_cryp *cryp, struct mtk_aes_rec *aes,
		       struct scatterlist *src, struct scatterlist *dst,
		       size_t len)
{
	size_t padlen = 0;
	bool src_aligned, dst_aligned, limit = false;

	aes->total = len;
	aes->out_len = len;
	aes->out_skip = 0;
	mtk_aes_dma_init(aes, src, dst);

	src_aligned = mtk_aes_check_aligned(src, len, &aes->src, true, &limit);
	if (src == dst)
		dst_aligned = src_aligned;
	else
		dst_aligned = mtk_aes_check_aligned(dst, len, &aes->dst, true,
						    &limit);

	if (dst_aligned &&
	    !mtk_aes_dst_direct(aes, dst, src_aligned ? 0 : len)) {
		mtk_aes_restore_sg(src == dst ? &aes->src : &aes->dst);
		if (src == dst)
			src_aligned = false;
		dst_aligned = false;
		limit = true;
	}
	if (limit)
		mtk_stat_inc(cryp, MTK_STAT_BOUNCE_SG_LIMIT);

	if (!src_aligned || !dst_aligned) {
		/*
		 * Padded is what the engine could not write as it is, a
		 * total that is not a number of words; then both lists go
		 * through the buffer. When only one of them does, for the
		 * number of its pieces, the other gives or takes len bytes
		 * and the packet must not be longer than that.
		 */
		if (!IS_ALIGNED(len, sizeof(u32)))
			padlen = mtk_aes_padlen(len);

		if (len + padlen > AES_BUF_SIZE)
			return mtk_aes_abort(cryp, aes, -ENOMEM);

		if (!src_aligned) {
			sg_copy_to_buffer(src, sg_nents(src), aes->buf, len);
			aes->src.sg = &aes->aligned_sg;
			aes->src.nents = 1;
		}

		if (!dst_aligned) {
			aes->dst.sg = &aes->aligned_sg;
			aes->dst.nents = 1;
		}

		sg_init_table(&aes->aligned_sg, 1);
		sg_set_buf(&aes->aligned_sg, aes->buf, len + padlen);
	}
	mtk_aes_count(cryp, len, src_aligned ? 0 : len, dst_aligned ? 0 : len,
		      src_aligned, dst_aligned);

	mtk_aes_info_init(cryp, aes, len + padlen);

	return mtk_aes_map(cryp, aes);
}

static int mtk_aes_handle_queue(struct mtk_cryp *cryp, u8 id,
				struct crypto_async_request *new_areq)
{
	struct mtk_aes_rec *aes = cryp->aes[id];
	struct crypto_async_request *areq, *backlog;
	struct mtk_aes_base_ctx *ctx;
	unsigned long flags;
	bool ended;
	int ret = 0;

	spin_lock_irqsave(&aes->lock, flags);
	if (new_areq) {
		if (aes->dead) {
			spin_unlock_irqrestore(&aes->lock, flags);
			return -EIO;
		}
		ret = crypto_enqueue_request(&aes->queue, new_areq);
	}
	/*
	 * starting: a request that failed while it was set up, or that the
	 * engine has answered already, is no longer BUSY while the call that
	 * set it up has not come back. Were the next one set up in that time,
	 * that call would clear starting under it, and the watchdog, which
	 * waits for starting, could stop the engine in the middle of a
	 * set-up. So one at a time.
	 */
	if ((aes->flags & AES_FLAGS_BUSY) || aes->hold || aes->starting) {
		mtk_stat_max(cryp, aes->queue.qlen);
		spin_unlock_irqrestore(&aes->lock, flags);
		return ret;
	}
	backlog = crypto_get_backlog(&aes->queue);
	areq = crypto_dequeue_request(&aes->queue);
	if (areq) {
		aes->flags |= AES_FLAGS_BUSY;
		aes->starting = true;
	}
	spin_unlock_irqrestore(&aes->lock, flags);

	if (!areq)
		return ret;

	/* A callback is called as from a softirq, whoever calls this. */
	local_bh_disable();
	if (backlog)
		crypto_request_complete(backlog, -EINPROGRESS);

	ctx = crypto_tfm_ctx(areq->tfm);

	aes->areq = areq;
	aes->ctx = ctx;

	ctx->start(cryp, aes);
	spin_lock_irqsave(&aes->lock, flags);
	aes->starting = false;
	ended = !(aes->flags & AES_FLAGS_BUSY);
	spin_unlock_irqrestore(&aes->lock, flags);
	local_bh_enable();

	/*
	 * The request has ended already. Who looked at the queue since then,
	 * on another CPU, found starting and left; look again.
	 */
	if (ended)
		tasklet_schedule(&aes->queue_task);

	/*
	 * What the queue said when it took the request, as in
	 * mtk_sha_handle_queue(). How a request that was taken ends, its
	 * callback says and nothing else: what start() returns is the end of
	 * the request that was started, which need not be the new one, and
	 * if it failed its callback has been called already.
	 */
	return ret;
}

/*
 * The watchdog's view of the ring, see eip97-platform.h. A packet that is
 * overdue may be done with only its interrupt missing; then it is taken as
 * if the interrupt had come.
 */

bool mtk_aes_busy(struct mtk_cryp *cryp)
{
	struct mtk_aes_rec *aes = cryp->aes[0];
	unsigned long flags;
	bool busy;

	spin_lock_irqsave(&aes->lock, flags);
	busy = aes->flags & AES_FLAGS_BUSY;
	spin_unlock_irqrestore(&aes->lock, flags);
	return busy;
}

bool mtk_aes_late(struct mtk_cryp *cryp)
{
	struct mtk_aes_rec *aes = cryp->aes[0];
	bool late = false, found = false;
	unsigned long flags;

	spin_lock_irqsave(&aes->lock, flags);
	if (aes->sent && !time_before(jiffies, aes->deadline)) {
		/*
		 * The result may be there and only its interrupt missing.
		 * It is taken as the handler takes it and under the lock the
		 * handler takes, so that of the two, on whatever CPU, one
		 * gets it and the other finds nothing.
		 */
		if (mtk_aes_read(cryp, RDR_PROC_COUNT(aes->id)) & MTK_PROC_PKT_MSK)
			found = mtk_aes_take_result(aes);
		else
			late = true;
	}
	spin_unlock_irqrestore(&aes->lock, flags);

	if (found)
		dev_warn(cryp->dev, "AES result was there without its interrupt\n");
	return late;
}

void mtk_aes_freeze(struct mtk_cryp *cryp)
{
	struct mtk_aes_rec *aes = cryp->aes[0];
	unsigned long flags;
	bool starting;

	spin_lock_irqsave(&aes->lock, flags);
	aes->hold = true;
	spin_unlock_irqrestore(&aes->lock, flags);
	do {
		spin_lock_irqsave(&aes->lock, flags);
		starting = aes->starting;
		spin_unlock_irqrestore(&aes->lock, flags);
		if (starting)
			usleep_range(100, 200);
	} while (starting);
	disable_irq(cryp->irq[MTK_RING_AES]);
	tasklet_kill(&aes->done_task);
}

void mtk_aes_thaw(struct mtk_cryp *cryp, bool restarted)
{
	struct mtk_aes_rec *aes = cryp->aes[0];
	unsigned long flags;
	bool busy;

	enable_irq(cryp->irq[MTK_RING_AES]);
	spin_lock_irqsave(&aes->lock, flags);
	busy = aes->flags & AES_FLAGS_BUSY;
	aes->hold = false;
	aes->dead = false;
	if (restarted)
		aes->sent = false;
	spin_unlock_irqrestore(&aes->lock, flags);
	if (busy && restarted) {
		/* The engine has been reset: it is done with this memory. */
		mtk_stat_inc(cryp, MTK_STAT_TIMEOUTS);
		mtk_aes_unmap(cryp, aes, -ETIMEDOUT);
		local_bh_disable();
		mtk_aes_complete(cryp, aes, -ETIMEDOUT);
		local_bh_enable();
	} else {
		tasklet_schedule(&aes->queue_task);
	}
}

void mtk_aes_fail(struct mtk_cryp *cryp)
{
	struct mtk_aes_rec *aes = cryp->aes[0];
	struct crypto_async_request *areq, *backlog;
	unsigned long flags;

	/*
	 * The request in work is not touched: it stays mapped and unanswered
	 * until the engine is known to be quiet, see mtk_aes_thaw().
	 */
	for (;;) {
		spin_lock_irqsave(&aes->lock, flags);
		aes->dead = true;
		backlog = crypto_get_backlog(&aes->queue);
		areq = crypto_dequeue_request(&aes->queue);
		spin_unlock_irqrestore(&aes->lock, flags);
		if (!areq)
			break;

		local_bh_disable();
		if (backlog)
			crypto_request_complete(backlog, -EINPROGRESS);
		crypto_request_complete(areq, -EIO);
		local_bh_enable();
	}
}

/*
 * A cipher hands back the IV for what would follow: the last block of
 * ciphertext for CBC, the next counter for CTR.
 */
static void mtk_aes_iv_out(struct mtk_aes_rec *aes)
{
	struct skcipher_request *req = skcipher_request_cast(aes->areq);
	struct mtk_aes_reqctx *rctx = skcipher_request_ctx(req);
	u64 hi, lo, n;

	switch (aes->flags & AES_FLAGS_CIPHER_MSK) {
	case AES_FLAGS_CBC:
		if (req->cryptlen < AES_BLOCK_SIZE)
			break;
		if (aes->flags & AES_FLAGS_ENCRYPT)
			scatterwalk_map_and_copy(req->iv, req->dst,
						 req->cryptlen - AES_BLOCK_SIZE,
						 AES_BLOCK_SIZE, 0);
		else
			memcpy(req->iv, rctx->iv_out, AES_BLOCK_SIZE);
		break;
	case AES_FLAGS_CTR:
		n = DIV_ROUND_UP(req->cryptlen, AES_BLOCK_SIZE);
		hi = get_unaligned_be64(req->iv);
		lo = get_unaligned_be64(req->iv + 8);
		if (lo + n < lo)
			hi++;
		put_unaligned_be64(hi, req->iv);
		put_unaligned_be64(lo + n, req->iv + 8);
		break;
	}
}

static int mtk_aes_transfer_complete(struct mtk_cryp *cryp,
				     struct mtk_aes_rec *aes)
{
	if (!(aes->flags & AES_FLAGS_GCM))
		mtk_aes_iv_out(aes);

	return mtk_aes_complete(cryp, aes, 0);
}

static int mtk_aes_start(struct mtk_cryp *cryp, struct mtk_aes_rec *aes)
{
	struct skcipher_request *req = skcipher_request_cast(aes->areq);
	struct mtk_aes_reqctx *rctx = skcipher_request_ctx(req);

	mtk_aes_set_mode(aes, rctx);
	aes->resume = mtk_aes_transfer_complete;

	return mtk_aes_dma(cryp, aes, req->src, req->dst, req->cryptlen);
}

static int mtk_aes_ctr_transfer(struct mtk_cryp *cryp, struct mtk_aes_rec *aes)
{
	struct mtk_aes_base_ctx *ctx = aes->ctx;
	struct mtk_aes_reqctx *rctx = aes->rctx;
	struct skcipher_request *req = skcipher_request_cast(aes->areq);
	struct scatterlist *src, *dst;
	u32 start, end, ctr, blocks;
	size_t datalen;
	bool fragmented = false;

	/* Check for transfer completion. */
	rctx->offset += aes->total;
	if (rctx->offset >= req->cryptlen)
		return mtk_aes_transfer_complete(cryp, aes);

	/* Compute data length. */
	datalen = req->cryptlen - rctx->offset;
	blocks = DIV_ROUND_UP(datalen, AES_BLOCK_SIZE);
	ctr = be32_to_cpu(rctx->iv[3]);

	/* Check 32bit counter overflow. */
	start = ctr;
	end = start + blocks - 1;
	if (end < start) {
		ctr = 0xffffffff;
		datalen = AES_BLOCK_SIZE * -start;
		fragmented = true;
	}

	/* Jump to offset. */
	src = scatterwalk_ffwd(rctx->src, req->src, rctx->offset);
	dst = ((req->src == req->dst) ? src :
	       scatterwalk_ffwd(rctx->dst, req->dst, rctx->offset));

	/* Write IVs into transform state buffer. */
	mtk_state_copy(rctx->info.state + ctx->keylen, rctx->iv, AES_BLOCK_SIZE);

	if (unlikely(fragmented)) {
	/*
	 * Increment the counter manually to cope with the hardware
	 * counter overflow.
	 */
		rctx->iv[3] = cpu_to_be32(ctr);
		crypto_inc((u8 *)rctx->iv, AES_BLOCK_SIZE);
	}

	return mtk_aes_dma(cryp, aes, src, dst, datalen);
}

static int mtk_aes_ctr_start(struct mtk_cryp *cryp, struct mtk_aes_rec *aes)
{
	struct skcipher_request *req = skcipher_request_cast(aes->areq);
	struct mtk_aes_reqctx *rctx = skcipher_request_ctx(req);

	mtk_aes_set_mode(aes, rctx);

	memcpy(rctx->iv, req->iv, AES_BLOCK_SIZE);
	rctx->offset = 0;
	aes->total = 0;
	aes->resume = mtk_aes_ctr_transfer;

	return mtk_aes_ctr_transfer(cryp, aes);
}

/* Check and set the AES key to transform state buffer */
static int mtk_aes_setkey(struct crypto_skcipher *tfm,
			  const u8 *key, u32 keylen)
{
	struct mtk_aes_base_ctx *ctx = crypto_skcipher_ctx(tfm);

	switch (keylen) {
	case AES_KEYSIZE_128:
		ctx->keymode = AES_TFM_128BITS;
		break;
	case AES_KEYSIZE_192:
		ctx->keymode = AES_TFM_192BITS;
		break;
	case AES_KEYSIZE_256:
		ctx->keymode = AES_TFM_256BITS;
		break;

	default:
		return -EINVAL;
	}

	ctx->keylen = SIZE_IN_WORDS(keylen);
	mtk_state_copy(ctx->key, key, keylen);

	return 0;
}

static int mtk_aes_crypt(struct skcipher_request *req, u64 mode)
{
	struct crypto_skcipher *skcipher = crypto_skcipher_reqtfm(req);
	struct mtk_aes_base_ctx *ctx = crypto_skcipher_ctx(skcipher);
	struct mtk_aes_reqctx *rctx;
	struct mtk_cryp *cryp;

	cryp = mtk_aes_find_dev(ctx);
	if (!cryp)
		return -ENODEV;

	/* A packet of the engine has its length in 17 bits. */
	if (req->cryptlen > MTK_PKT_MAX - AES_BLOCK_SIZE)
		return -EINVAL;
	/*
	 * ECB and CBC work on whole blocks. What mtk_aes_dma() pads is the
	 * last block of a CTR request, nothing else.
	 */
	if (!(mode & AES_FLAGS_CTR) && !IS_ALIGNED(req->cryptlen, AES_BLOCK_SIZE))
		return -EINVAL;
	if (!req->cryptlen)
		return 0;

	rctx = skcipher_request_ctx(req);
	rctx->mode = mode;

	/* Decrypting in place overwrites the block that is the IV to return. */
	if ((mode & AES_FLAGS_CBC) && !(mode & AES_FLAGS_ENCRYPT) &&
	    req->cryptlen >= AES_BLOCK_SIZE)
		scatterwalk_map_and_copy(rctx->iv_out, req->src,
					 req->cryptlen - AES_BLOCK_SIZE,
					 AES_BLOCK_SIZE, 0);

	return mtk_aes_handle_queue(cryp, 0, &req->base);
}

static int mtk_aes_ecb_encrypt(struct skcipher_request *req)
{
	return mtk_aes_crypt(req, AES_FLAGS_ENCRYPT | AES_FLAGS_ECB);
}

static int mtk_aes_ecb_decrypt(struct skcipher_request *req)
{
	return mtk_aes_crypt(req, AES_FLAGS_ECB);
}

static int mtk_aes_cbc_encrypt(struct skcipher_request *req)
{
	return mtk_aes_crypt(req, AES_FLAGS_ENCRYPT | AES_FLAGS_CBC);
}

static int mtk_aes_cbc_decrypt(struct skcipher_request *req)
{
	return mtk_aes_crypt(req, AES_FLAGS_CBC);
}

static int mtk_aes_ctr_encrypt(struct skcipher_request *req)
{
	return mtk_aes_crypt(req, AES_FLAGS_ENCRYPT | AES_FLAGS_CTR);
}

static int mtk_aes_ctr_decrypt(struct skcipher_request *req)
{
	return mtk_aes_crypt(req, AES_FLAGS_CTR);
}

static int mtk_aes_init_tfm(struct crypto_skcipher *tfm)
{
	struct mtk_aes_ctx *ctx = crypto_skcipher_ctx(tfm);

	crypto_skcipher_set_reqsize(tfm, sizeof(struct mtk_aes_reqctx));
	ctx->base.start = mtk_aes_start;
	return 0;
}

static int mtk_aes_ctr_init_tfm(struct crypto_skcipher *tfm)
{
	struct mtk_aes_ctx *ctx = crypto_skcipher_ctx(tfm);

	crypto_skcipher_set_reqsize(tfm, sizeof(struct mtk_aes_reqctx));
	ctx->base.start = mtk_aes_ctr_start;
	return 0;
}

static struct skcipher_alg aes_algs[] = {
{
	.base.cra_name		= "cbc(aes)",
	.base.cra_driver_name	= "cbc-aes-eip97",
	.base.cra_priority	= 400,
	.base.cra_flags		= CRYPTO_ALG_ASYNC,
	.base.cra_blocksize	= AES_BLOCK_SIZE,
	.base.cra_ctxsize	= sizeof(struct mtk_aes_ctx),
	.base.cra_alignmask	= 0xf,
	.base.cra_module	= THIS_MODULE,

	.min_keysize		= AES_MIN_KEY_SIZE,
	.max_keysize		= AES_MAX_KEY_SIZE,
	.setkey			= mtk_aes_setkey,
	.encrypt		= mtk_aes_cbc_encrypt,
	.decrypt		= mtk_aes_cbc_decrypt,
	.ivsize			= AES_BLOCK_SIZE,
	.init			= mtk_aes_init_tfm,
},
{
	.base.cra_name		= "ecb(aes)",
	.base.cra_driver_name	= "ecb-aes-eip97",
	.base.cra_priority	= 400,
	.base.cra_flags		= CRYPTO_ALG_ASYNC,
	.base.cra_blocksize	= AES_BLOCK_SIZE,
	.base.cra_ctxsize	= sizeof(struct mtk_aes_ctx),
	.base.cra_alignmask	= 0xf,
	.base.cra_module	= THIS_MODULE,

	.min_keysize		= AES_MIN_KEY_SIZE,
	.max_keysize		= AES_MAX_KEY_SIZE,
	.setkey			= mtk_aes_setkey,
	.encrypt		= mtk_aes_ecb_encrypt,
	.decrypt		= mtk_aes_ecb_decrypt,
	.init			= mtk_aes_init_tfm,
},
{
	.base.cra_name		= "ctr(aes)",
	.base.cra_driver_name	= "ctr-aes-eip97",
	.base.cra_priority	= 400,
	.base.cra_flags		= CRYPTO_ALG_ASYNC,
	.base.cra_blocksize	= 1,
	.base.cra_ctxsize	= sizeof(struct mtk_aes_ctx),
	.base.cra_alignmask	= 0xf,
	.base.cra_module	= THIS_MODULE,

	.min_keysize		= AES_MIN_KEY_SIZE,
	.max_keysize		= AES_MAX_KEY_SIZE,
	.ivsize			= AES_BLOCK_SIZE,
	.setkey			= mtk_aes_setkey,
	.encrypt		= mtk_aes_ctr_encrypt,
	.decrypt		= mtk_aes_ctr_decrypt,
	.init			= mtk_aes_ctr_init_tfm,
},
};

/*
 * Engine will verify and compare tag automatically, so we just need
 * to check returned status which stored in the result descriptor.
 */
static void mtk_aes_gcm_info_init(struct mtk_cryp *cryp,
				  struct mtk_aes_rec *aes,
				  size_t len)
{
	struct aead_request *req = aead_request_cast(aes->areq);
	struct mtk_aes_base_ctx *ctx = aes->ctx;
	struct mtk_aes_info *info = &aes->rctx->info;
	u32 ivsize = crypto_aead_ivsize(crypto_aead_reqtfm(req));
	u32 authsize = crypto_aead_authsize(crypto_aead_reqtfm(req));
	u32 cnt = 0;

	aes->rctx->ct_hdr = AES_CT_CTRL_HDR | mtk_w32(len);

	/*
	 * Without text there is no instruction for text: one of no bytes is
	 * an error to the engine when the associated data end on a word.
	 */
	info->cmd[cnt++] = AES_GCM_CMD0 | mtk_w32(req->assoclen) |
			   (aes->rctx->textlen ? 0 : AES_GCM_CMD0_LAST);
	info->cmd[cnt++] = AES_GCM_CMD1 | mtk_w32(req->assoclen);
	info->cmd[cnt++] = AES_GCM_CMD2;
	if (aes->rctx->textlen)
		info->cmd[cnt++] = AES_GCM_CMD3 | mtk_w32(aes->rctx->textlen);

	if (aes->flags & AES_FLAGS_ENCRYPT) {
		info->cmd[cnt++] = AES_GCM_CMD4 | mtk_w32(authsize);
		info->tfm[0] = AES_TFM_GCM_OUT;
	} else {
		info->cmd[cnt++] = AES_GCM_CMD5 | mtk_w32(authsize);
		info->cmd[cnt++] = AES_GCM_CMD6 | mtk_w32(authsize);
		info->tfm[0] = AES_TFM_GCM_IN;
	}
	aes->rctx->ct_size = cnt;

	info->tfm[0] |= AES_TFM_GHASH_DIGEST | AES_TFM_GHASH | AES_TFM_SIZE(
			ctx->keylen + SIZE_IN_WORDS(AES_BLOCK_SIZE + ivsize)) |
			ctx->keymode;
	info->tfm[1] = AES_TFM_CTR_INIT | AES_TFM_IV_CTR_MODE | AES_TFM_3IV |
		       AES_TFM_ENC_HASH;

	mtk_state_copy(info->state + ctx->keylen + SIZE_IN_WORDS(AES_BLOCK_SIZE),
		       req->iv, ivsize);
}

static int mtk_aes_gcm_dma(struct mtk_cryp *cryp, struct mtk_aes_rec *aes,
			   struct scatterlist *src, struct scatterlist *dst,
			   size_t len)
{
	struct aead_request *req = aead_request_cast(aes->areq);
	u32 authsize = crypto_aead_authsize(crypto_aead_reqtfm(req));
	bool src_aligned = false, dst_aligned = false, limit = false;

	mtk_aes_dma_init(aes, src, dst);

	/*
	 * Three lengths, each with the associated data in front: the engine
	 * reads len bytes, with the tag when it decrypts; it writes
	 * aes->out_len bytes, with the tag when it encrypts; and aes->total
	 * is the larger of the two, which the bounce buffer has to hold.
	 * A destination of its own need not have room for more than is
	 * written into it.
	 *
	 * The engine writes whole words. With a tag that is not a number of
	 * words it would write past the result, so such a request does not
	 * get at the memory of the caller directly.
	 */
	if (IS_ALIGNED(authsize, sizeof(u32))) {
		src_aligned = mtk_aes_check_aligned(src, len, &aes->src, false,
						    &limit);
		if (src == dst)
			dst_aligned = src_aligned;
		else
			dst_aligned = mtk_aes_check_aligned(dst,
							    min(len, aes->out_len),
							    &aes->dst, false,
							    &limit);
	}

	/*
	 * When it encrypts, the engine writes the tag behind the text. The
	 * destination has to be mapped as far as that, or the tag does not
	 * get past the cache of a CPU whose DMA is not coherent. So the last
	 * piece grows by the tag if it has the room, and the request goes
	 * through the bounce buffer if it has not.
	 */
	if ((aes->flags & AES_FLAGS_ENCRYPT) && dst_aligned) {
		struct mtk_aes_dma *dma = src == dst ? &aes->src : &aes->dst;
		u32 tagsz = aes->total - len;

		if (dma->remainder >= tagsz) {
			/* the entry that was shortened is the last one */
			dma->trimmed->length += tagsz;
			dma->remainder -= tagsz;
			if (!dma->remainder)
				dma->trimmed = NULL;
			if (src == dst)
				aes->src_extra = tagsz;
		} else {
			mtk_stat_inc(cryp, MTK_STAT_BOUNCE_TAG_SPLIT);
			mtk_aes_restore_sg(dma);
			if (src == dst)
				src_aligned = false;
			dst_aligned = false;
		}
	}

	if (dst_aligned &&
	    !mtk_aes_dst_direct(aes, dst, src_aligned ? 0 :
				ALIGN(aes->total, AES_BLOCK_SIZE))) {
		mtk_aes_restore_sg(src == dst ? &aes->src : &aes->dst);
		if (src == dst) {
			src_aligned = false;
			aes->src_extra = 0;
		}
		dst_aligned = false;
		limit = true;
	}
	if (limit)
		mtk_stat_inc(cryp, MTK_STAT_BOUNCE_SG_LIMIT);

	if (!src_aligned || !dst_aligned) {
		/*
		 * The engine writes whole words and says "buffer overflow"
		 * when the last one does not fit, so the buffer is given to
		 * it in whole blocks.
		 */
		size_t buflen = ALIGN(aes->total, AES_BLOCK_SIZE);

		if (buflen > AES_BUF_SIZE)
			return mtk_aes_abort(cryp, aes, -ENOMEM);

		if (!src_aligned) {
			sg_copy_to_buffer(src, sg_nents(src), aes->buf, len);
			aes->src.sg = &aes->aligned_sg;
			aes->src.nents = 1;
		}

		if (!dst_aligned) {
			aes->dst.sg = &aes->aligned_sg;
			aes->dst.nents = 1;
		}

		sg_init_table(&aes->aligned_sg, 1);
		sg_set_buf(&aes->aligned_sg, aes->buf, buflen);
		if (aes->src.sg == &aes->aligned_sg)
			aes->src_extra = buflen - len;
	}
	mtk_aes_count(cryp, len, src_aligned ? 0 : len,
		      dst_aligned ? 0 : aes->out_len - aes->out_skip,
		      src_aligned, dst_aligned);

	mtk_aes_gcm_info_init(cryp, aes, len);

	return mtk_aes_map(cryp, aes);
}

static int mtk_aes_gcm_start(struct mtk_cryp *cryp, struct mtk_aes_rec *aes)
{
	struct aead_request *req = aead_request_cast(aes->areq);
	struct mtk_aes_reqctx *rctx = aead_request_ctx(req);
	u32 authsize = crypto_aead_authsize(crypto_aead_reqtfm(req));
	u32 len = req->assoclen + req->cryptlen;

	mtk_aes_set_mode(aes, rctx);

	/* a wrong tag comes back as an error of the packet */
	aes->resume = mtk_aes_transfer_complete;
	aes->out_skip = req->assoclen;
	if (aes->flags & AES_FLAGS_ENCRYPT) {
		/* The engine appends the tag to what it writes. */
		aes->out_len = len + authsize;
		aes->total = aes->out_len;
	} else {
		/* and takes it off what it has read */
		aes->out_len = len - authsize;
		aes->total = len;
	}

	return mtk_aes_gcm_dma(cryp, aes, req->src, req->dst, len);
}

/*
 * Neither text nor associated data. The engine cannot be handed a packet of
 * no bytes, and there is little to compute: GHASH of nothing is zero, so
 * the tag is the first counter block, encrypted.
 */
static int mtk_aes_gcm_empty(struct aead_request *req,
			     struct mtk_aes_base_ctx *ctx, bool enc,
			     u32 authsize)
{
	u8 key[AES_MAX_KEY_SIZE], j0[AES_BLOCK_SIZE], tag[AES_BLOCK_SIZE];
	u8 got[AES_BLOCK_SIZE];
	struct crypto_aes_ctx aes_ctx;
	int i, err;

	/* the key is kept as the engine wants it, see mtk_state_copy() */
	for (i = 0; i < ctx->keylen; i++)
		put_unaligned_le32(ctx->key[i], key + 4 * i);
	err = aes_expandkey(&aes_ctx, key, 4 * ctx->keylen);
	memzero_explicit(key, sizeof(key));
	if (err)
		return err;

	memcpy(j0, req->iv, GCM_AES_IV_SIZE);
	put_unaligned_be32(1, j0 + GCM_AES_IV_SIZE);
	aes_encrypt(&aes_ctx, tag, j0);
	memzero_explicit(&aes_ctx, sizeof(aes_ctx));

	if (enc) {
		scatterwalk_map_and_copy(tag, req->dst, 0, authsize, 1);
	} else {
		scatterwalk_map_and_copy(got, req->src, 0, authsize, 0);
		if (crypto_memneq(got, tag, authsize))
			err = -EBADMSG;
	}
	memzero_explicit(tag, sizeof(tag));
	return err;
}

static int mtk_aes_gcm_crypt(struct aead_request *req, u64 mode)
{
	struct mtk_aes_base_ctx *ctx = crypto_aead_ctx(crypto_aead_reqtfm(req));
	u32 authsize = crypto_aead_authsize(crypto_aead_reqtfm(req));
	struct mtk_aes_reqctx *rctx = aead_request_ctx(req);
	struct mtk_cryp *cryp;
	bool enc = !!(mode & AES_FLAGS_ENCRYPT);

	cryp = mtk_aes_find_dev(ctx);
	if (!cryp)
		return -ENODEV;

	/* Compute text length. */
	if (!enc && req->cryptlen < authsize)
		return -EINVAL;
	rctx->textlen = req->cryptlen - (enc ? 0 : authsize);

	if (req->assoclen + req->cryptlen + AES_BLOCK_SIZE > MTK_PKT_MAX)
		return -EINVAL;

	if (!rctx->textlen && !req->assoclen)
		return mtk_aes_gcm_empty(req, ctx, enc, authsize);

	rctx->mode = AES_FLAGS_GCM | mode;

	return mtk_aes_handle_queue(cryp, 0, &req->base);
}

/*
 * Because of the hardware limitation, we need to pre-calculate key(H)
 * for the GHASH operation. The result of the encryption operation
 * need to be stored in the transform state buffer.
 */
static int mtk_aes_gcm_setkey(struct crypto_aead *aead, const u8 *key,
			      u32 keylen)
{
	struct mtk_aes_base_ctx *ctx = crypto_aead_ctx(aead);
	union {
		u32 x32[SIZE_IN_WORDS(AES_BLOCK_SIZE)];
		u8 x8[AES_BLOCK_SIZE];
	} hash = {};
	struct crypto_aes_ctx aes_ctx;
	int err;
	int i;

	switch (keylen) {
	case AES_KEYSIZE_128:
		ctx->keymode = AES_TFM_128BITS;
		break;
	case AES_KEYSIZE_192:
		ctx->keymode = AES_TFM_192BITS;
		break;
	case AES_KEYSIZE_256:
		ctx->keymode = AES_TFM_256BITS;
		break;

	default:
		return -EINVAL;
	}

	ctx->keylen = SIZE_IN_WORDS(keylen);

	err = aes_expandkey(&aes_ctx, key, keylen);
	if (err)
		return err;

	aes_encrypt(&aes_ctx, hash.x8, hash.x8);
	memzero_explicit(&aes_ctx, sizeof(aes_ctx));

	mtk_state_copy(ctx->key, key, keylen);

	/* The hash key is a big-endian number to the engine, unlike the rest. */
	for (i = 0; i < SIZE_IN_WORDS(AES_BLOCK_SIZE); i++)
		ctx->key[ctx->keylen + i] = get_unaligned_be32(hash.x8 + 4 * i);

	return 0;
}

/*
 * The length of the tag is the one the crypto API keeps for the transform,
 * read when a request comes; a copy here would be wrong for everyone who
 * never sets it and takes the default. Allowed is what the kernel allows
 * for GCM.
 */
static int mtk_aes_gcm_setauthsize(struct crypto_aead *aead,
				   u32 authsize)
{
	return crypto_gcm_check_authsize(authsize);
}

static int mtk_aes_gcm_encrypt(struct aead_request *req)
{
	return mtk_aes_gcm_crypt(req, AES_FLAGS_ENCRYPT);
}

static int mtk_aes_gcm_decrypt(struct aead_request *req)
{
	return mtk_aes_gcm_crypt(req, 0);
}

static int mtk_aes_gcm_init(struct crypto_aead *aead)
{
	struct mtk_aes_gcm_ctx *ctx = crypto_aead_ctx(aead);

	crypto_aead_set_reqsize(aead, sizeof(struct mtk_aes_reqctx));
	ctx->base.start = mtk_aes_gcm_start;
	return 0;
}

static struct aead_alg aes_gcm_alg = {
	.setkey		= mtk_aes_gcm_setkey,
	.setauthsize	= mtk_aes_gcm_setauthsize,
	.encrypt	= mtk_aes_gcm_encrypt,
	.decrypt	= mtk_aes_gcm_decrypt,
	.init		= mtk_aes_gcm_init,
	.ivsize		= GCM_AES_IV_SIZE,
	.maxauthsize	= AES_BLOCK_SIZE,

	.base = {
		.cra_name		= "gcm(aes)",
		.cra_driver_name	= "gcm-aes-eip97",
		.cra_priority		= 400,
		.cra_flags		= CRYPTO_ALG_ASYNC,
		.cra_blocksize		= 1,
		.cra_ctxsize		= sizeof(struct mtk_aes_gcm_ctx),
		.cra_alignmask		= 0xf,
		.cra_module		= THIS_MODULE,
	},
};

static void mtk_aes_queue_task(unsigned long data)
{
	struct mtk_aes_rec *aes = (struct mtk_aes_rec *)data;

	mtk_aes_handle_queue(aes->cryp, aes->id, NULL);
}

static void mtk_aes_done_task(unsigned long data)
{
	struct mtk_aes_rec *aes = (struct mtk_aes_rec *)data;
	struct mtk_cryp *cryp = aes->cryp;

	int err = mtk_res_error(cryp->ring[aes->id]->res_prev, aes->stat);

	mtk_aes_unmap(cryp, aes, err);
	if (err) {
		if (err != -EBADMSG)
			dev_err_ratelimited(cryp->dev,
					    "AES packet failed: status %08x, descriptor %08x, token %08x\n",
					    aes->stat,
					    cryp->ring[aes->id]->res_prev->hdr,
					    cryp->ring[aes->id]->res_prev->ct);
		mtk_aes_complete(cryp, aes, err);
		return;
	}
	aes->resume(cryp, aes);
}

/*
 * Takes the result of the packet that is at the engine and hands it to the
 * tasklet. With aes->lock held. False if no packet is out.
 */
static bool mtk_aes_take_result(struct mtk_aes_rec *aes)
{
	struct mtk_cryp *cryp = aes->cryp;
	u32 val = mtk_aes_read(cryp, RDR_STAT(aes->id));

	mtk_aes_write(cryp, RDR_STAT(aes->id), val);
	if (!aes->sent)
		return false;

	aes->sent = false;
	aes->stat = val;
	mtk_aes_write(cryp, RDR_PROC_COUNT(aes->id), MTK_CNT_RST);
	mtk_aes_write(cryp, RDR_THRESH(aes->id),
		      MTK_RDR_PROC_THRESH | MTK_RDR_PROC_MODE);
	tasklet_schedule(&aes->done_task);
	return true;
}

static irqreturn_t mtk_aes_irq(int irq, void *dev_id)
{
	struct mtk_aes_rec *aes  = (struct mtk_aes_rec *)dev_id;
	struct mtk_cryp *cryp = aes->cryp;
	unsigned long flags;
	bool taken;

	mtk_stat_inc(cryp, MTK_STAT_INTERRUPTS);
	spin_lock_irqsave(&aes->lock, flags);
	taken = mtk_aes_take_result(aes);
	spin_unlock_irqrestore(&aes->lock, flags);

	if (!taken) {
		/*
		 * Not ours to handle: said so, the interrupt core counts it
		 * and shuts a line that keeps coming, instead of this handler
		 * keeping a CPU busy for good.
		 */
		dev_warn_ratelimited(cryp->dev,
				     "AES interrupt when no active requests.\n");
		return IRQ_NONE;
	}
	return IRQ_HANDLED;
}

/*
 * The purpose of creating encryption and decryption records is
 * to process outbound/inbound data in parallel, it can improve
 * performance in most use cases, such as IPSec VPN, especially
 * under heavy network traffic.
 */
static int mtk_aes_record_init(struct mtk_cryp *cryp)
{
	struct mtk_aes_rec **aes = cryp->aes;
	int i, err = -ENOMEM;

	for (i = 0; i < MTK_REC_NUM; i++) {
		aes[i] = kzalloc(sizeof(**aes), GFP_KERNEL);
		if (!aes[i])
			goto err_cleanup;

		aes[i]->buf = (void *)__get_free_pages(GFP_KERNEL,
						AES_BUF_ORDER);
		if (!aes[i]->buf)
			goto err_cleanup;

		aes[i]->cryp = cryp;

		spin_lock_init(&aes[i]->lock);
		crypto_init_queue(&aes[i]->queue, AES_QUEUE_SIZE);

		tasklet_init(&aes[i]->queue_task, mtk_aes_queue_task,
			     (unsigned long)aes[i]);
		tasklet_init(&aes[i]->done_task, mtk_aes_done_task,
			     (unsigned long)aes[i]);
	}

	aes[0]->id = MTK_RING_AES;

	return 0;

err_cleanup:
	/* the entry that failed too: it may be there without its buffer */
	for (; i >= 0; i--) {
		if (!aes[i])
			continue;
		free_pages((unsigned long)aes[i]->buf, AES_BUF_ORDER);
		kfree(aes[i]);
		aes[i] = NULL;
	}

	return err;
}

static void mtk_aes_record_free(struct mtk_cryp *cryp, bool quiet)
{
	int i;

	for (i = 0; i < MTK_REC_NUM; i++) {
		tasklet_kill(&cryp->aes[i]->done_task);
		tasklet_kill(&cryp->aes[i]->queue_task);
		if (!quiet)
			continue;

		free_pages((unsigned long)cryp->aes[i]->buf, AES_BUF_ORDER);
		kfree(cryp->aes[i]);
		cryp->aes[i] = NULL;
	}
}

static void mtk_aes_unregister_algs(void)
{
	int i;

	crypto_unregister_aead(&aes_gcm_alg);

	for (i = 0; i < ARRAY_SIZE(aes_algs); i++)
		crypto_unregister_skcipher(&aes_algs[i]);
}

static int mtk_aes_register_algs(void)
{
	int err, i;

	for (i = 0; i < ARRAY_SIZE(aes_algs); i++) {
		err = crypto_register_skcipher(&aes_algs[i]);
		if (err)
			goto err_aes_algs;
	}

	err = crypto_register_aead(&aes_gcm_alg);
	if (err)
		goto err_aes_algs;

	return 0;

err_aes_algs:
	for (; i--; )
		crypto_unregister_skcipher(&aes_algs[i]);

	return err;
}

int mtk_aes_rec_init(struct mtk_cryp *cryp)
{
	int ret;

	ret = mtk_aes_record_init(cryp);
	if (ret)
		return ret;

	ret = devm_request_irq(cryp->dev, cryp->irq[MTK_RING_AES], mtk_aes_irq,
			       0, "eip97-aes", cryp->aes[0]);
	if (ret) {
		dev_err(cryp->dev, "unable to request AES irq.\n");
		mtk_aes_record_free(cryp, true);
		return ret;
	}

	/* The result ring of AES raises the line of its own controller */
	mtk_aes_write(cryp, AIC_ENABLE_SET(MTK_RING_AES), MTK_IRQ_RDR0);
	return 0;
}

void mtk_aes_rec_free(struct mtk_cryp *cryp, bool quiet)
{
	/*
	 * The interrupt goes first, and devm_free_irq() waits for a handler
	 * that is running: the handler and its tasklets use the record.
	 */
	mtk_aes_write(cryp, AIC_ENABLE_CLR(MTK_RING_AES), MTK_IRQ_RDR0);
	devm_free_irq(cryp->dev, cryp->irq[MTK_RING_AES], cryp->aes[0]);
	mtk_aes_record_free(cryp, quiet);
}

int mtk_cipher_alg_register(struct mtk_cryp *cryp)
{
	int ret;

	INIT_LIST_HEAD(&cryp->aes_list);
	spin_lock(&mtk_aes.lock);
	list_add_tail(&cryp->aes_list, &mtk_aes.dev_list);
	spin_unlock(&mtk_aes.lock);

	ret = mtk_aes_register_algs();
	if (ret) {
		spin_lock(&mtk_aes.lock);
		list_del(&cryp->aes_list);
		spin_unlock(&mtk_aes.lock);
		dev_err(cryp->dev, "AES initialization failed.\n");
	}
	return ret;
}

void mtk_cipher_alg_unregister(struct mtk_cryp *cryp)
{
	spin_lock(&mtk_aes.lock);
	list_del(&cryp->aes_list);
	spin_unlock(&mtk_aes.lock);

	mtk_aes_unregister_algs();
}
