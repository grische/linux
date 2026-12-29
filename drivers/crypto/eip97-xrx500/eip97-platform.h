/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Driver for the EIP97 cryptographic accelerator of the Intel xRX500 SoCs.
 *
 * This is the MediaTek driver for the same engine, drivers/crypto/mediatek
 * as it was in Linux 5.11, adapted to a big-endian CPU and to the two
 * interrupt lines that are wired in this SoC.
 *
 * Copyright (c) 2016 Ryder Lee <ryder.lee@mediatek.com>
 * Copyright (C) 2026 Marc Torlo <github@torlo.de>
 */

#ifndef __MTK_PLATFORM_H_
#define __MTK_PLATFORM_H_

#include <crypto/algapi.h>
#include <crypto/internal/aead.h>
#include <crypto/internal/hash.h>
#include <crypto/scatterwalk.h>
#include <crypto/skcipher.h>
#include <linux/crypto.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/workqueue.h>
#include <linux/unaligned.h>
#include "eip97-regs.h"

#define MTK_RDR_PROC_THRESH	BIT(0)
#define MTK_RDR_PROC_MODE	BIT(23)
#define MTK_CNT_RST		BIT(31)
#define MTK_IRQ_RDR0		BIT(1)
#define MTK_IRQ_RDR1		BIT(3)
#define MTK_IRQ_RDR2		BIT(5)
#define MTK_IRQ_RDR3		BIT(7)

#define SIZE_IN_WORDS(x)	((x) >> 2)

/*
 * What the engine reads from memory as numbers - descriptors, tokens and the
 * control words of a context - reaches it in the byte order of the CPU. That
 * is how the bus of the xRX500 hands over a word, and it was tried on a
 * GRX350: an engine left alone works with words written the plain way, and
 * does not with little-endian ones. So these are no u32, unlike in the
 * MediaTek driver this one comes from.
 *
 * Byte strings are a different matter. Packet data goes through the byte
 * swap of the two ring managers (MTK_DMA_SWAP_DATA below), and what sits in
 * a context as a string - keys, IVs, digests - is a little-endian number to
 * the engine: mtk_state_copy() and le32_to_cpu() on the way back.
 */
#define mtk_w32(x)		((u32)(x))
#define MTK_DMA_SWAP_DATA	BIT(8)

/* The length of a packet has 17 bits in descriptor and token. */
#define MTK_PKT_MAX		GENMASK(16, 0)

/*
 * A ring is used by one request at a time. This is how many pieces of
 * memory the request may have in each direction; with more it goes through
 * the bounce buffer.
 */
#define MTK_DESC_SG_MAX		(MTK_DESC_NUM / 2)

/*
 * A packet that has not come back after this long is looked for: its
 * result may be there without the interrupt, or the engine is stuck and is
 * started afresh.
 */
#define MTK_REQ_TIMEOUT		msecs_to_jiffies(2000)
/* An engine that did not come out of its reset is tried again this often. */
#define MTK_RESET_RETRY		msecs_to_jiffies(10000)

/* RDR_STAT: DMA error, descriptor error, the two overflows */
#define MTK_RDR_STAT_ERR	(BIT(0) | BIT(2) | BIT(6) | BIT(7))
/* RDR_PROC_COUNT: packets done */
#define MTK_PROC_PKT_MSK	GENMASK(30, 24)
/* result descriptor, first word: descriptor or buffer overflow */
#define MTK_DESC_OVERFLOW	mtk_w32(BIT(20) | BIT(21))

static inline void mtk_state_copy(u32 *dst, const void *src, unsigned int len)
{
	unsigned int i;

	for (i = 0; i < SIZE_IN_WORDS(len); i++)
		dst[i] = get_unaligned_le32(src + 4 * i);
}

/*
 * The engine has four rings and four ring interrupt controllers, but in the
 * xRX500 only the outputs of the first two controllers are wired to the
 * interrupt controller of the SoC. So there are two rings in use, each with
 * its own line: ring 0 for AES and ring 1 for SHA. The third line is the
 * global one.
 */
enum {
	MTK_RING0,
	MTK_RING1,
	MTK_RING_MAX
};

#define MTK_RING_AES		MTK_RING0
#define MTK_RING_SHA		MTK_RING1
#define MTK_REC_NUM		1
#define MTK_IRQ_NUM		3

/**
 * struct mtk_desc - DMA descriptor
 * @hdr:	the descriptor control header
 * @buf:	DMA address of input buffer segment
 * @ct:		DMA address of command token that control operation flow
 * @ct_hdr:	the command token control header
 * @tag:	the user-defined field
 * @tfm:	DMA address of transform state
 * @bound:	align descriptors offset boundary
 *
 * Structure passed to the crypto engine to describe where source
 * data needs to be fetched and how it needs to be processed.
 */
struct mtk_desc {
	u32 hdr;
	u32 buf;
	u32 ct;
	u32 ct_hdr;
	u32 tag;
	u32 tfm;
	u32 bound[2];
};

#define MTK_DESC_NUM		512
/*
 * What the engine says about a packet: the status of the result ring as
 * the interrupt found it, the overflow bits of the last result descriptor
 * and the error code in the result token, which sits above the 17 bits of
 * the length there. Bit 9 of the code is a wrong authentication tag; the
 * other masks are those of crypto_safexcel for the same engine.
 */
static inline int mtk_res_error(const struct mtk_desc *res, u32 stat)
{
	u32 code = res->ct >> 17;

	if ((stat & MTK_RDR_STAT_ERR) || (res->hdr & MTK_DESC_OVERFLOW) ||
	    (code & 0x4066))
		return -EIO;
	if (code & (BIT(7) | BIT(4) | BIT(3) | BIT(0)))
		return -EINVAL;
	if (code & BIT(9))
		return -EBADMSG;
	return 0;
}

#define MTK_DESC_OFF		SIZE_IN_WORDS(sizeof(struct mtk_desc))
#define MTK_DESC_SZ		(MTK_DESC_OFF - 2)
#define MTK_DESC_RING_SZ	((sizeof(struct mtk_desc) * MTK_DESC_NUM))
#define MTK_DESC_CNT(x)		((MTK_DESC_OFF * (x)) << 2)
#define MTK_DESC_LAST		mtk_w32(BIT(22))
#define MTK_DESC_FIRST		mtk_w32(BIT(23))
#define MTK_DESC_BUF_LEN(x)	mtk_w32(x)
#define MTK_DESC_CT_LEN(x)	mtk_w32((x) << 24)

/**
 * struct mtk_ring - Descriptor ring
 * @cmd_base:	pointer to command descriptor ring base
 * @cmd_next:	pointer to the next command descriptor
 * @cmd_dma:	DMA address of command descriptor ring
 * @res_base:	pointer to result descriptor ring base
 * @res_next:	pointer to the next result descriptor
 * @res_prev:	pointer to the previous result descriptor
 * @res_dma:	DMA address of result descriptor ring
 *
 * A descriptor ring is a circular buffer that is used to manage
 * one or more descriptors. There are two type of descriptor rings;
 * the command descriptor ring and result descriptor ring.
 */
struct mtk_ring {
	struct mtk_desc *cmd_base;
	struct mtk_desc *cmd_next;
	dma_addr_t cmd_dma;
	struct mtk_desc *res_base;
	struct mtk_desc *res_next;
	struct mtk_desc *res_prev;
	dma_addr_t res_dma;
};

/**
 * struct mtk_aes_dma - Structure that holds sg list info
 * @sg:		pointer to scatter-gather list
 * @nents:	number of entries in the sg list
 * @remainder:	remainder of sg list
 * @sg_len:	number of entries in the sg mapped list
 */
struct mtk_aes_dma {
	struct scatterlist *sg;
	int nents;
	/*
	 * The entry of the caller's list that was shortened to the length of
	 * the request, if one was, and by how much: mtk_aes_restore_sg()
	 */
	struct scatterlist *trimmed;
	u32 remainder;
	u32 sg_len;
};

struct mtk_aes_base_ctx;
struct mtk_aes_reqctx;
struct mtk_aes_rec;
struct mtk_cryp;

typedef int (*mtk_aes_fn)(struct mtk_cryp *cryp, struct mtk_aes_rec *aes);

/**
 * struct mtk_aes_rec - AES operation record
 * @cryp:	pointer to Cryptographic device
 * @queue:	crypto request queue
 * @areq:	pointer to async request
 * @done_task:	the tasklet is use in AES interrupt
 * @queue_task:	the tasklet is used to dequeue request
 * @ctx:	pointer to current context
 * @rctx:	pointer to the context of the current request
 * @src:	the structure that holds source sg list info
 * @dst:	the structure that holds destination sg list info
 * @aligned_sg:	the scatter list is use to alignment
 * @real_dst:	pointer to the destination sg list
 * @resume:	pointer to resume function
 * @total:	request buffer length
 * @buf:	pointer to page buffer
 * @id:		the current use of ring
 * @flags:	it's describing AES operation state
 * @lock:	the async queue lock
 *
 * Structure used to record AES execution state.
 */
struct mtk_aes_rec {
	struct mtk_cryp *cryp;
	struct crypto_queue queue;
	struct crypto_async_request *areq;
	struct tasklet_struct done_task;
	struct tasklet_struct queue_task;
	struct mtk_aes_base_ctx *ctx;
	struct mtk_aes_reqctx *rctx;
	struct mtk_aes_dma src;
	struct mtk_aes_dma dst;

	struct scatterlist aligned_sg;
	struct scatterlist *real_dst;

	mtk_aes_fn resume;

	size_t total;
	/*
	 * What the engine writes: out_len bytes, of which the first out_skip
	 * are the associated data of an AEAD, which it copies through.
	 */
	size_t out_len;
	u32 out_skip;
	/*
	 * Of a result that goes to the memory of the caller the engine
	 * writes edge_len bytes into buf at edge_off instead, from where
	 * they are copied: see mtk_aes_cut().
	 */
	u32 edge_off;
	u32 edge_len;
	dma_addr_t edge_dma;
	/*
	 * GCM: bytes at the end of the source pieces that are not input:
	 * room for the tag that the engine appends, or padding of the
	 * bounce buffer
	 */
	u32 src_extra;
	void *buf;

	u8 id;
	unsigned long flags;
	/* RDR_STAT as the interrupt found it */
	u32 stat;
	/* when the packet in work is overdue */
	unsigned long deadline;
	/*
	 * One lock for the queue and for what says where a request stands:
	 * the BUSY bit in flags, a request is in work; starting, one is being
	 * set up, and until that call has come back no other is; sent, a
	 * packet of it is at the engine and its result has not been taken;
	 * hold and dead, the watchdog has stopped the queue. The interrupt
	 * handler takes it too. Callbacks run without it.
	 */
	bool starting, sent, hold, dead;
	spinlock_t lock;
};

/**
 * struct mtk_sha_rec - SHA operation record
 * @cryp:	pointer to Cryptographic device
 * @queue:	crypto request queue
 * @req:	pointer to ahash request
 * @done_task:	the tasklet is use in SHA interrupt
 * @queue_task:	the tasklet is used to dequeue request
 * @info:	token and context of the piece in work
 * @info_dma:	its DMA address
 * @buf:	the data of the piece in work
 * @buf_dma:	its DMA address
 * @buf_len:	its length
 * @id:		the current use of ring
 * @flags:	it's describing SHA operation state
 * @lock:	the async queue lock
 *
 * Structure used to record SHA execution state.
 */
struct mtk_sha_info;

struct mtk_sha_rec {
	struct mtk_cryp *cryp;
	struct crypto_queue queue;
	struct ahash_request *req;
	struct tasklet_struct done_task;
	struct tasklet_struct queue_task;

	/* what the engine reads for the piece in work, and where from */
	struct mtk_sha_info *info;
	dma_addr_t info_dma;
	u8 *buf;
	dma_addr_t buf_dma;
	size_t buf_len;
	/* result descriptor of the piece in work */
	struct mtk_desc *res;

	u8 id;
	unsigned long flags;
	/* RDR_STAT as the interrupt found it */
	u32 stat;
	/* when the packet in work is overdue */
	unsigned long deadline;
	/*
	 * One lock for the queue and for what says where a request stands:
	 * the BUSY bit in flags, a request is in work; starting, one is being
	 * set up, and until that call has come back no other is; sent, a
	 * packet of it is at the engine and its result has not been taken;
	 * hold and dead, the watchdog has stopped the queue. The interrupt
	 * handler takes it too. Callbacks run without it.
	 */
	bool starting, sent, hold, dead;
	spinlock_t lock;
};

/**
 * struct mtk_cryp - Cryptographic device
 * @base:	pointer to mapped register I/O base
 * @dev:	pointer to device
 * @clk_cryp:	pointer to crypto clock
 * @irq:	global system and rings IRQ
 * @ring:	pointer to descriptor rings
 * @aes:	pointer to operation record of AES
 * @sha:	pointer to operation record of SHA
 * @aes_list:	device list of AES
 * @sha_list:	device list of SHA
 *
 * Structure storing cryptographic device information.
 */
/*
 * Counters, to be read under debugfs in eip97/ and set there, to zero for
 * one. They tell what a change to the driver does to the way the requests
 * take.
 *
 * aes_requests, sha_requests: requests answered, whatever the answer.
 * aes_bytes, sha_bytes: what the engine was given to read.
 * dma_direct: packets the engine took from the memory of the caller and
 * wrote there. bounce_src, bounce_dst: packets whose input, or whose
 * output, went through a buffer of the driver; bounce_bytes: what was
 * copied for that. A hash is always copied and counts as bounce_src.
 * queue_max_depth: the most requests that waited behind the one in work.
 * interrupts: those of the two rings. timeouts: requests answered with
 * -ETIMEDOUT. resets: the times the engine was started afresh.
 * polled: packets whose result was taken where they were waited for, see
 * MTK_POLL_BYTES; poll_missed: packets that were not there in time and
 * came by their interrupt.
 * edge_copy_bytes: what of the results that the engine wrote into the
 * memory of the caller went through the buffer all the same, the edges of
 * the pieces, see mtk_aes_cut(); edge_pad_bytes: the room behind them for
 * the rest of a last word. Neither is in bounce_bytes.
 * bounce_tag_split, bounce_sg_limit: requests that had to go through the
 * buffer, with one of their lists or with both, because the last piece of
 * the text has no room for the GCM tag, and because a list has more pieces,
 * or needs more descriptors or more room for its edges, than a request may
 * have. A request counts once in each, also when both of its lists are
 * over the limit, and also when it is refused then for not fitting into
 * the buffer.
 */
enum mtk_stat {
	MTK_STAT_AES_REQUESTS,
	MTK_STAT_AES_BYTES,
	MTK_STAT_SHA_REQUESTS,
	MTK_STAT_SHA_BYTES,
	MTK_STAT_DMA_DIRECT,
	MTK_STAT_BOUNCE_SRC,
	MTK_STAT_BOUNCE_DST,
	MTK_STAT_BOUNCE_BYTES,
	MTK_STAT_QUEUE_MAX_DEPTH,
	MTK_STAT_INTERRUPTS,
	MTK_STAT_TIMEOUTS,
	MTK_STAT_RESETS,
	MTK_STAT_POLLED,
	MTK_STAT_POLL_MISSED,
	MTK_STAT_EDGE_COPY_BYTES,
	MTK_STAT_EDGE_PAD_BYTES,
	MTK_STAT_BOUNCE_TAG_SPLIT,
	MTK_STAT_BOUNCE_SG_LIMIT,
	MTK_STAT_NUM
};

/*
 * The counters are kept for each CPU and added up when they are read. A
 * 32-bit kernel has no atomic 64-bit variable and takes a lock for each
 * access to one, and a small request counts five to seven times. A CPU
 * adds to its own counters with its interrupts off, and reads them so:
 * see mtk_stat_sum(). queue_max_depth is not a sum and has a variable of
 * its own.
 */
struct mtk_stats {
	u64 v[MTK_STAT_NUM];
};

/* a counter in debugfs */
struct mtk_stat_file {
	struct mtk_cryp *cryp;
	enum mtk_stat nr;
};

struct mtk_cryp {
	void __iomem *base;
	struct device *dev;
	struct clk *clk_cryp;
	int irq[MTK_IRQ_NUM];

	struct mtk_ring *ring[MTK_RING_MAX];
	struct mtk_aes_rec *aes[MTK_REC_NUM];
	struct mtk_sha_rec *sha[MTK_REC_NUM];

	struct list_head aes_list;
	struct list_head sha_list;

	/* looks for packets that do not come back */
	struct delayed_work watchdog;
	/*
	 * failed: the engine did not come out of a reset. Nothing is handed to
	 * it, and what it had in work stays mapped and unanswered, because
	 * nobody knows whether it still reads and writes that memory.
	 * stopping: the driver goes away, the watchdog is not started again.
	 */
	bool failed;
	bool stopping;

	struct mtk_stats __percpu *stats;
	atomic_t queue_max_depth;
	/*
	 * What is taken off the sum of a counter when it is read: a counter
	 * is set by setting this, and the CPUs keep theirs to themselves.
	 */
	u64 stat_base[MTK_STAT_NUM];
	struct mutex stat_lock;
	struct mtk_stat_file stat_file[MTK_STAT_NUM];
	struct dentry *debugfs;
};

/* Counted from every context, the interrupt handlers among them. */
static inline void mtk_stat_add(struct mtk_cryp *cryp, enum mtk_stat stat,
				u64 n)
{
	this_cpu_add(cryp->stats->v[stat], n);
}

static inline void mtk_stat_inc(struct mtk_cryp *cryp, enum mtk_stat stat)
{
	mtk_stat_add(cryp, stat, 1);
}

/*
 * A packet of no more than MTK_POLL_BYTES is not left to its interrupt:
 * who started it waits for the result and takes it. The engine needs
 * about 2 us for a packet and 2 to 4 ns for a byte, and the way by the
 * interrupt, the tasklet and the wake-up of a caller that has gone to
 * sleep meanwhile costs some 20 us on this SoC. A caller that waits for
 * its one request has the answer before it sleeps, and with requests
 * queued the tasklets work through the queue without an interrupt
 * between two of them. The wait ends after MTK_POLL_NS and
 * MTK_POLL_NS_BYTE for a byte, several times what the engine needs; then
 * the interrupt is let through again and brings the result as for any
 * other packet.
 */
#define MTK_POLL_BYTES		2048
#define MTK_POLL_NS		4000
#define MTK_POLL_NS_BYTE	10

/* True when the engine has a packet done in the result ring. */
static inline bool mtk_poll_result(struct mtk_cryp *cryp, int ring, size_t len)
{
	u64 end = ktime_get_ns() + MTK_POLL_NS + len * MTK_POLL_NS_BYTE;

	do {
		if (readl(cryp->base + RDR_PROC_COUNT(ring)) & MTK_PROC_PKT_MSK)
			return true;
	} while (ktime_get_ns() < end);

	return false;
}

/* The one maximum among the counters, queue_max_depth. */
static inline void mtk_stat_max(struct mtk_cryp *cryp, unsigned int n)
{
	int old = atomic_read(&cryp->queue_max_depth);

	while (n > old && !atomic_try_cmpxchg(&cryp->queue_max_depth, &old, n))
		;
}

/*
 * rec_init: what a ring needs to work, its interrupt included.
 * alg_register: the algorithms; from here on requests come.
 * rec_free with quiet false keeps the memory: the engine did not stop.
 */
int mtk_aes_rec_init(struct mtk_cryp *cryp);
void mtk_aes_rec_free(struct mtk_cryp *cryp, bool quiet);
int mtk_cipher_alg_register(struct mtk_cryp *cryp);
void mtk_cipher_alg_unregister(struct mtk_cryp *cryp);
int mtk_sha_rec_init(struct mtk_cryp *cryp);
void mtk_sha_rec_free(struct mtk_cryp *cryp, bool quiet);
int mtk_hash_alg_register(struct mtk_cryp *cryp);
void mtk_hash_alg_unregister(struct mtk_cryp *cryp);

/* a packet has been handed to the engine */
static inline void mtk_cryp_watch(struct mtk_cryp *cryp)
{
	if (!cryp->stopping)
		schedule_delayed_work(&cryp->watchdog, MTK_REQ_TIMEOUT + 1);
}

/*
 * For the watchdog. late: a packet is overdue and its result is not there
 * either. freeze: let nothing new start and nothing finish. thaw: go on,
 * and if the engine was started afresh give the request in work back with
 * -ETIMEDOUT; only then, because only then the engine is known to have let
 * go of the memory. fail: the engine is out of service, give back what
 * waits in the queue and take nothing new, until thaw. busy: a request is
 * in work.
 */
bool mtk_aes_late(struct mtk_cryp *cryp);
void mtk_aes_freeze(struct mtk_cryp *cryp);
void mtk_aes_thaw(struct mtk_cryp *cryp, bool restarted);
bool mtk_aes_busy(struct mtk_cryp *cryp);
void mtk_aes_fail(struct mtk_cryp *cryp);
bool mtk_sha_late(struct mtk_cryp *cryp);
void mtk_sha_freeze(struct mtk_cryp *cryp);
void mtk_sha_thaw(struct mtk_cryp *cryp, bool restarted);
void mtk_sha_fail(struct mtk_cryp *cryp);
bool mtk_sha_busy(struct mtk_cryp *cryp);

#endif /* __MTK_PLATFORM_H_ */
