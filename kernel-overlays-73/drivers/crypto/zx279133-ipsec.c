// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE / Sanechips ZX279133 hardware IPsec cryptographic accelerator driver.
 *
 * Drives the on-SoC ipsec@12000000 engine via its 32-slot pipelined async
 * queue controller (QC at +0x500000, GIC SPI 174) using a dynamically
 * allocated 2 MiB 512K-aligned coherent DMA32 arena.
 *
 * Hardware-verified modes (SK-D840N silicon):
 *   - 0x11: ctr(aes), rfc3686(ctr(aes))
 *   - 0x12: cbc(aes)
 *   - 0x13: ecb(aes)
 *   - 0x14: gcm(aes), rfc4106(gcm(aes))  (J0 = iv12 || 0x00000001, auto-verify)
 *   - 0x44: hmac(sha256)
 *   - 0x12 + 0x44 / 0x41: authenc(hmac(sha256|sha1), cbc(aes))
 */

#include <crypto/aead.h>
#include <crypto/aes.h>
#include <crypto/algapi.h>
#include <crypto/authenc.h>
#include <crypto/hash.h>
#include <crypto/internal/aead.h>
#include <crypto/internal/hash.h>
#include <crypto/internal/skcipher.h>
#include <crypto/scatterwalk.h>
#include <crypto/sha1.h>
#include <crypto/sha2.h>
#include <crypto/skcipher.h>
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/rcupdate.h>
#include <linux/reset.h>
#include <linux/scatterlist.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define ZX_SEC_OFFSET		0x400000
#define ZX_QC_OFFSET		0x500000
#define ZX_SEC_CTRL		0x450
#define ZX_SEC_CTRL_INIT	0x05000000
#define ZX_BTLL_TOP_CTRL	0x04
#define ZX_BTLL_TOP_ENABLE	0x08010000
#define ZX_BTLL_ERR_STATUS	0x20
#define ZX_BTLL_EUC1_ERR	0x3020
#define ZX_BTLL_EUC2_ERR	0x4020

#define ZX_QC_FIFO_IRQ_EN	0x08
#define ZX_QC_RAM_IRQ_EN	0x0c
#define ZX_QC_PD_IRQ_EN		0x10
#define ZX_QC_PD_IRQ_STATUS	0x180

#define ZX_DESC_SIZE		64
#define ZX_PD_STATUS_OFF	0x1e
#define ZX_SLOT_PD_STRIDE	128
#define ZX_SLOT_KEY_STRIDE	320
#define ZX_SLOT_DYN_STRIDE	64

/*
 * 2 MiB (0x200000) coherent arena layout for 32 concurrent in-flight slots:
 *   0x000000..0x000fff : 32 * 128B PD+KHB (inside QC Window 0: 0x00000..0x1ffff)
 *   0x080000..0x0827ff : 32 * 320B static key contexts
 *   0x120000..0x1207ff : 32 * 64B  dynamic IV contexts
 *   0x140000..0x1fffff : 32 * 24 KiB data buffers (2K AAD + 11K SRC + 11K DST)
 */
#define ZX_NUM_SLOTS		32
#define ZX_ARENA_PD_BASE	0x000000
#define ZX_ARENA_KEY_BASE	0x080000
#define ZX_ARENA_DYN_BASE	0x120000
#define ZX_ARENA_DATA_BASE	0x140000
#define ZX_SLOT_DATA_STRIDE	0x006000	/* 24 KiB */
#define ZX_SLOT_AAD_OFF		0x000000	/* 2 KiB */
#define ZX_SLOT_SRC_OFF		0x000800	/* 11 KiB */
#define ZX_SLOT_DST_OFF		0x003400	/* 11 KiB */

#define ZX_MAX_AAD		2048
#define ZX_MAX_DATA		10240
#define ZX_MAX_HMAC_KEY		127
#define ZX_HMAC_SHA256_STATESIZE	128
#define ZX_QUEUE_BACKLOG	256
#define ZX_DONE_CAP		(ZX_NUM_SLOTS * 3)
#define ZX_ENQUEUE_DONE_CAP	16
#define ZX_WD_TIMEOUT_MS	500

/* Hardware algorithm opcodes (verified against np_133.ko and live silicon) */
#define ZX_ALG_AES_CTR		0x11
#define ZX_ALG_AES_CBC		0x12
#define ZX_ALG_AES_ECB		0x13
#define ZX_ALG_AES_GCM		0x14
#define ZX_ALG_HMAC_SHA1	0x41
#define ZX_ALG_HMAC_SHA256	0x44

#define ZX_RFC3686_NONCE_SIZE	4
#define ZX_RFC3686_IV_SIZE	8
#define ZX_RFC4106_SALT_SIZE	4
#define ZX_RFC4106_IV_SIZE	8
#define ZX_GCM_IV_SIZE		12
#define ZX_GCM_TAG_SIZE		16

static unsigned int small_thresh;
module_param(small_thresh, uint, 0644);
MODULE_PARM_DESC(small_thresh, "Route requests smaller than this (bytes) to software fallback (default 0)");

static bool hw_trunc_auth;
module_param(hw_trunc_auth, bool, 0644);
MODULE_PARM_DESC(hw_trunc_auth, "Allow truncated HMAC authsizes in hardware authenc (default false = full digest only)");

struct zx_queue_regs {
	u32 input_count;
	u32 output_count;
	u32 request_credit;
	u32 submit;
	u32 complete;
	u32 completion_credit;
};

static const struct zx_queue_regs zx_q_enc = { 0xc0, 0xe0, 0x80, 0x80000, 0x80020, 0xa0 };
static const struct zx_queue_regs zx_q_dec = { 0xd0, 0xf0, 0x90, 0x80010, 0x80030, 0xb0 };
static const u16 zx_qc_win_regs[] = { 0x1c0, 0x1e0, 0x1f8, 0x210 };

/* Standard AES S-box & Rcon for self-contained last-round decrypt seed expansion */
static const u8 zx_aes_sbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static const u8 zx_aes_rcon[10] = {
	0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
};

static int zx_aes_dec_seed(u8 *out, const u8 *key, unsigned int len)
{
	u8 w[60][4];
	unsigned int nk, nr, total, i, j;

	if (len != AES_KEYSIZE_128 && len != AES_KEYSIZE_192 && len != AES_KEYSIZE_256)
		return -EINVAL;
	nk = len / 4;
	nr = nk + 6;
	total = 4 * (nr + 1);

	for (i = 0; i < nk; i++)
		memcpy(w[i], key + i * 4, 4);
	for (i = nk; i < total; i++) {
		u8 t[4];

		memcpy(t, w[i - 1], 4);
		if (i % nk == 0) {
			u8 tmp = t[0];

			t[0] = zx_aes_sbox[t[1]] ^ zx_aes_rcon[i / nk - 1];
			t[1] = zx_aes_sbox[t[2]];
			t[2] = zx_aes_sbox[t[3]];
			t[3] = zx_aes_sbox[tmp];
		} else if (nk == 8 && i % nk == 4) {
			for (j = 0; j < 4; j++)
				t[j] = zx_aes_sbox[t[j]];
		}
		for (j = 0; j < 4; j++)
			w[i][j] = w[i - nk][j] ^ t[j];
	}

	for (i = 0; i < 4; i++)
		memcpy(out + i * 4, w[total - 4 + i], 4);
	for (i = 0; i < nk - 4; i++)
		memcpy(out + 16 + i * 4, w[total - nk + i], 4);
	memzero_explicit(w, sizeof(w));
	return 0;
}

enum zx_req_kind {
	ZX_KIND_SKCIPHER = 0,
	ZX_KIND_GCM,
	ZX_KIND_RFC4106,
	ZX_KIND_AUTHENC,
	ZX_KIND_HMAC,
};

struct zx_slot {
	bool in_use;
	bool decrypt;
	enum zx_req_kind kind;
	u8 alg;
	u8 auth_alg;
	u16 assoc_skip;
	u16 out_len;
	u16 dst_skip;
	u8 next_iv[AES_BLOCK_SIZE];
	struct crypto_async_request *areq;
	unsigned long submit_jiffies;
};

struct zx_ipsec_dev {
	struct device *dev;
	void __iomem *btll;
	void __iomem *sec;
	void __iomem *qc;
	struct clk_bulk_data clocks[4];
	struct reset_control *rst;
	int irq;

	u8 *arena;
	dma_addr_t dma;
	u32 dma_base;

	spinlock_t lock;
	spinlock_t irq_lock;
	bool irq_masked;
	bool stopping;
	bool failed;
	bool wd_timed_out;
	bool backlog_notifying;
	bool registered_sk;
	bool registered_aead;
	bool registered_ahash;

	unsigned long slot_bitmap;
	unsigned int in_flight;
	unsigned int max_inflight;
	struct zx_slot slots[ZX_NUM_SLOTS];
	struct crypto_queue queue;

	/* Owned exclusively by non-reentrant done_work (or quiesce after cancel). */
	struct crypto_async_request *wdone_reqs[ZX_DONE_CAP];
	int wdone_errs[ZX_DONE_CAP];
	struct crypto_async_request *wbacklog_reqs[ZX_NUM_SLOTS];

	struct work_struct done_work;
	struct delayed_work wd_work;
	struct dentry *dbg_dir;

	atomic64_t stat_enc;
	atomic64_t stat_dec;
	atomic64_t stat_gcm;
	atomic64_t stat_authenc;
	atomic64_t stat_hmac;
	atomic64_t stat_fallback;
	atomic64_t stat_auth_fail;
	atomic64_t stat_irqs;
};

static struct zx_ipsec_dev __rcu *zx_gdev;

static inline void zx_stat_inc_fallback(void)
{
	struct zx_ipsec_dev *zdev;

	rcu_read_lock();
	zdev = rcu_dereference(zx_gdev);
	if (zdev)
		atomic64_inc(&zdev->stat_fallback);
	rcu_read_unlock();
}

/* ---- Slot offset helpers ---- */

static inline u32 zx_slot_pd_off(unsigned int idx)
{
	return ZX_ARENA_PD_BASE + idx * ZX_SLOT_PD_STRIDE;
}

static inline u32 zx_slot_khb_off(unsigned int idx)
{
	return zx_slot_pd_off(idx) + ZX_DESC_SIZE;
}

static inline u32 zx_slot_key_off(unsigned int idx)
{
	return ZX_ARENA_KEY_BASE + idx * ZX_SLOT_KEY_STRIDE;
}

static inline u32 zx_slot_dyn_off(unsigned int idx)
{
	return ZX_ARENA_DYN_BASE + idx * ZX_SLOT_DYN_STRIDE;
}

static inline u32 zx_slot_aad_off(unsigned int idx)
{
	return ZX_ARENA_DATA_BASE + idx * ZX_SLOT_DATA_STRIDE + ZX_SLOT_AAD_OFF;
}

static inline u32 zx_slot_src_off(unsigned int idx)
{
	return ZX_ARENA_DATA_BASE + idx * ZX_SLOT_DATA_STRIDE + ZX_SLOT_SRC_OFF;
}

static inline u32 zx_slot_dst_off(unsigned int idx)
{
	return ZX_ARENA_DATA_BASE + idx * ZX_SLOT_DATA_STRIDE + ZX_SLOT_DST_OFF;
}

static bool zx_hw_queues_busy(void __iomem *qc)
{
	static const u16 counters[] = { 0xc0, 0xc4, 0xd0, 0xd4,
					0xe0, 0xe4, 0xf0, 0xf4 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(counters); i++)
		if (readl(qc + counters[i]))
			return true;
	return false;
}

static int zx_reset_pulse(struct reset_control *rst)
{
	int asserted, released, ret;

	ret = reset_control_assert(rst);
	if (ret)
		return ret;
	asserted = reset_control_status(rst);
	usleep_range(1000, 1500);
	ret = reset_control_deassert(rst);
	if (ret)
		return ret;
	usleep_range(300, 400);
	released = reset_control_status(rst);
	return (asserted == 1 && released == 0) ? 0 : -EIO;
}

static int zx_hw_init(struct zx_ipsec_dev *zdev)
{
	unsigned int i, off;
	u32 addr, aux, top;

	writel(ZX_SEC_CTRL_INIT, zdev->sec + ZX_SEC_CTRL);
	aux = readl(zdev->sec + ZX_SEC_CTRL);
	writel(0x7e9b, zdev->btll + 0x18);
	writel(readl(zdev->btll + ZX_BTLL_TOP_CTRL) | ZX_BTLL_TOP_ENABLE,
	       zdev->btll + ZX_BTLL_TOP_CTRL);
	top = readl(zdev->btll + ZX_BTLL_TOP_CTRL);
	if ((top & ZX_BTLL_TOP_ENABLE) != ZX_BTLL_TOP_ENABLE) {
		dev_err(zdev->dev, "BTLL enable did not latch: %#x (SEC[450]=%#x)\n", top, aux);
		return -EIO;
	}

	writel(0, zdev->qc + ZX_QC_PD_IRQ_EN);
	writel(0, zdev->qc + ZX_QC_FIFO_IRQ_EN);
	writel(0, zdev->qc + ZX_QC_RAM_IRQ_EN);
	writel(0x80, zdev->qc + 0x28);
	writel(0x80, zdev->qc + 0x2c);
	writel(0x2710, zdev->qc + 0x30);
	writel(0x2710, zdev->qc + 0x34);

	for (off = 0x1080; off <= 0x109c; off += 4)
		writel(0x44444444, zdev->btll + off);
	writel(0xf, zdev->btll + 0x1040);

	for (off = 0x3000; off <= 0x4000; off += 0x1000) {
		writel(readl(zdev->btll + off + 0x08) | 1, zdev->btll + off + 0x08);
		writel(0x3fffff, zdev->btll + off + 0x0c);
		writel(1, zdev->btll + off + 0x24);
	}

	writel(0x13, zdev->qc + 0x04);
	writel(2, zdev->qc + 0x00);
	for (off = 0x50; off <= 0x5c; off += 4)
		writel(0x3f8, zdev->qc + off);

	for (i = 0; i < ARRAY_SIZE(zx_qc_win_regs); i++) {
		addr = (zdev->dma_base >> 16) + 2 * i;
		writel(addr, zdev->qc + zx_qc_win_regs[i]);
		writel(addr, zdev->qc + zx_qc_win_regs[i] + 4);
		writel(0xfffe, zdev->qc + zx_qc_win_regs[i] + 8);
	}
	for (off = 0x228; off <= 0x234; off += 4)
		writel(0x40, zdev->qc + off);

	if (readl(zdev->qc) != 2 || (readl(zdev->qc + 4) & 0x1f) != 0x13 ||
	    zx_hw_queues_busy(zdev->qc)) {
		dev_err(zdev->dev, "QC readback verification failed\n");
		return -EIO;
	}
	return 0;
}

static void zx_khb_base_init(u8 khb[ZX_DESC_SIZE], u32 dma_base, unsigned int slot)
{
	unsigned int off;

	memset(khb, 0, ZX_DESC_SIZE);
	for (off = 0x18; off <= 0x2c; off += 4)
		put_unaligned_be16(0xffff, khb + off);
	put_unaligned_be32(dma_base + zx_slot_key_off(slot), khb + 0x30);
	put_unaligned_be32(dma_base + zx_slot_dyn_off(slot), khb + 0x34);
	put_unaligned_be32(dma_base + zx_slot_dst_off(slot), khb + 0x38);
}

/* ---- Startup self-test (AES-128-GCM enc + dec + 1-bit tamper reject) ---- */

static int zx_startup_selftest_one(struct zx_ipsec_dev *zdev, bool decrypt,
				   const u8 *key, const u8 *j0,
				   const u8 *aad, u16 aadlen,
				   const u8 *in, u16 inlen, u16 taglen,
				   u16 *pd_err)
{
	const struct zx_queue_regs *q = decrypt ? &zx_q_dec : &zx_q_enc;
	u8 *pd = zdev->arena + zx_slot_pd_off(0);
	u8 *khb = zdev->arena + zx_slot_khb_off(0);
	u16 cryptlen = decrypt ? (inlen - taglen) : inlen;
	u16 icv_off = decrypt ? (aadlen + cryptlen) : cryptlen;
	u32 count, completed;
	int ret;

	memset(pd, 0, ZX_SLOT_PD_STRIDE);
	memset(zdev->arena + zx_slot_key_off(0), 0, ZX_SLOT_KEY_STRIDE);
	memset(zdev->arena + zx_slot_dyn_off(0), 0, ZX_SLOT_DYN_STRIDE);
	memset(zdev->arena + zx_slot_aad_off(0), 0, 64);
	memset(zdev->arena + zx_slot_src_off(0), 0, 64);
	memset(zdev->arena + zx_slot_dst_off(0), 0, 64);

	zx_khb_base_init(khb, zdev->dma_base, 0);
	khb[0] = 0x40 | (decrypt ? 1 : 0);
	khb[1] = ZX_ALG_AES_GCM;
	khb[4] = 0x01;
	khb[5] = 16;
	put_unaligned_be32(zdev->dma_base + zx_slot_aad_off(0), khb + 0x08);
	put_unaligned_be32(zdev->dma_base + zx_slot_src_off(0), khb + 0x0c);
	put_unaligned_be16(aadlen, khb + 0x10);
	put_unaligned_be16(inlen, khb + 0x12);
	put_unaligned_be16(aadlen, khb + 0x14);
	put_unaligned_be16(cryptlen, khb + 0x16);
	put_unaligned_be16(0, khb + 0x18);
	put_unaligned_be16(aadlen, khb + 0x1a);
	put_unaligned_be16(icv_off, khb + 0x28);
	put_unaligned_be16(taglen, khb + 0x2a);

	memcpy(zdev->arena + zx_slot_key_off(0), key, 16);
	memcpy(zdev->arena + zx_slot_dyn_off(0), j0, 16);
	memcpy(zdev->arena + zx_slot_aad_off(0), aad, aadlen);
	memcpy(zdev->arena + zx_slot_src_off(0), in, inlen);

	put_unaligned_be32(zdev->dma_base + zx_slot_khb_off(0), pd + 0x24);
	put_unaligned_be16(decrypt ? 1 : 0, pd + 0x38);
	dma_wmb();

	writel(1, zdev->qc + q->request_credit);
	writel(zdev->dma_base + zx_slot_pd_off(0), zdev->qc + q->submit);

	ret = readl_poll_timeout(zdev->qc + q->output_count, count, count, 10, 20000);
	if (ret || count != 1)
		return ret ?: -EIO;
	completed = readl(zdev->qc + q->complete);
	if (completed != zdev->dma_base + zx_slot_pd_off(0))
		return -EIO;
	dma_rmb();
	*pd_err = get_unaligned_be16(pd + ZX_PD_STATUS_OFF);
	writel(1, zdev->qc + q->completion_credit);
	return zx_hw_queues_busy(zdev->qc) ? -EBUSY : 0;
}

static int zx_startup_selftest(struct zx_ipsec_dev *zdev)
{
	static const u8 key[16] = {
		0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
		0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08,
	};
	static const u8 j0[16] = {
		0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce, 0xdb, 0xad,
		0xde, 0xca, 0xf8, 0x88, 0x00, 0x00, 0x00, 0x01,
	};
	static const u8 aad[16] = {
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
	};
	static const u8 pt[16] = {
		0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
		0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
	};
	static const u8 ct_tag[32] = {
		0x42, 0x83, 0x1e, 0xc2, 0x21, 0x77, 0x74, 0x24,
		0x4b, 0x72, 0x21, 0xb7, 0x84, 0xd0, 0xd4, 0x9c,
		0x80, 0x3a, 0x17, 0x70, 0x9e, 0x28, 0x1b, 0xcb,
		0xd7, 0xe9, 0x20, 0xf1, 0x3c, 0xf4, 0x15, 0x05,
	};
	u8 tampered[32];
	u16 err = 0;
	int ret;

	ret = zx_startup_selftest_one(zdev, false, key, j0, aad, 16, pt, 16, 16, &err);
	if (ret || err != 0xffff || memcmp(zdev->arena + zx_slot_dst_off(0), ct_tag, 32))
		return ret ?: -EBADMSG;

	ret = zx_startup_selftest_one(zdev, true, key, j0, aad, 16, ct_tag, 32, 16, &err);
	if (ret || err != 0xffff || memcmp(zdev->arena + zx_slot_dst_off(0), pt, 16))
		return ret ?: -EBADMSG;

	memcpy(tampered, ct_tag, sizeof(tampered));
	tampered[31] ^= 0x01;
	ret = zx_startup_selftest_one(zdev, true, key, j0, aad, 16, tampered, 32, 16, &err);
	if (ret || (((err - 0x1102) & 0xefff) != 0))
		return ret ?: -EBADMSG;

	memzero_explicit(zdev->arena + zx_slot_key_off(0), ZX_SLOT_KEY_STRIDE);
	return 0;
}

/* ---- Transform & request context definitions ---- */

struct zx_sk_ctx {
	u8 enc_key[AES_MAX_KEY_SIZE];
	u8 dec_key[AES_MAX_KEY_SIZE];
	u8 nonce[ZX_RFC3686_NONCE_SIZE];
	u8 keylen;
	u8 alg;
	bool is_rfc3686;
	struct crypto_sync_skcipher *fallback;
};

struct zx_sk_reqctx {
	enum zx_req_kind kind;
	bool decrypt;
};

struct zx_aead_ctx {
	u8 enc_key[AES_MAX_KEY_SIZE];
	u8 dec_key[AES_MAX_KEY_SIZE];
	u8 auth_key[ZX_MAX_HMAC_KEY];
	u8 salt[ZX_RFC4106_SALT_SIZE];
	u8 keylen;
	u8 auth_keylen;
	u8 alg;
	u8 auth_alg;
	u8 digest_size;
	enum zx_req_kind kind;
	struct crypto_aead *fallback;
};

struct zx_aead_reqctx {
	enum zx_req_kind kind;
	bool decrypt;
	struct aead_request fb_req;
};

struct zx_hmac_ctx {
	u8 key[ZX_MAX_HMAC_KEY];
	u8 keylen;
	bool key_hw_ok;
	struct crypto_shash *fallback;
};

struct zx_hmac_reqctx {
	enum zx_req_kind kind;
	struct shash_desc desc;
};

/* ---- Hardware slot submission & completion ---- */

static void zx_fail_engine_locked(struct zx_ipsec_dev *zdev, const char *reason,
				  struct list_head *fail_list)
{
	unsigned long flags;
	unsigned int i;
	struct crypto_async_request *areq;

	if (!zdev->failed) {
		zdev->failed = true;
		spin_lock_irqsave(&zdev->irq_lock, flags);
		zdev->irq_masked = true;
		writel(0, zdev->qc + ZX_QC_PD_IRQ_EN);
		readl(zdev->qc + ZX_QC_PD_IRQ_EN);
		spin_unlock_irqrestore(&zdev->irq_lock, flags);
		dev_err(zdev->dev, "engine fault (%s); BTLL=%#x EUC1=%#x EUC2=%#x; arena quarantined\n",
			reason,
			readl(zdev->btll + ZX_BTLL_ERR_STATUS),
			readl(zdev->btll + ZX_BTLL_EUC1_ERR),
			readl(zdev->btll + ZX_BTLL_EUC2_ERR));
	}

	for (i = 0; i < ZX_NUM_SLOTS; i++) {
		if (!zdev->slots[i].in_use)
			continue;
		zdev->slots[i].in_use = false;
		clear_bit(i, &zdev->slot_bitmap);
		if (zdev->in_flight)
			zdev->in_flight--;
		list_add_tail(&zdev->slots[i].areq->list, fail_list);
	}

	while ((areq = crypto_dequeue_request(&zdev->queue)) != NULL)
		list_add_tail(&areq->list, fail_list);
}

static int zx_prepare_slot_locked(struct zx_ipsec_dev *zdev, unsigned int idx,
				  struct crypto_async_request *areq)
{
	struct zx_slot *slot = &zdev->slots[idx];
	u8 *pd = zdev->arena + zx_slot_pd_off(idx);
	u8 *khb = zdev->arena + zx_slot_khb_off(idx);
	u8 *key_buf = zdev->arena + zx_slot_key_off(idx);
	u8 *dyn_buf = zdev->arena + zx_slot_dyn_off(idx);
	u8 *aad_buf = zdev->arena + zx_slot_aad_off(idx);
	u8 *src_buf = zdev->arena + zx_slot_src_off(idx);
	u32 type = crypto_tfm_alg_type(areq->tfm);
	int nents;

	memset(pd, 0, ZX_DESC_SIZE);
	zx_khb_base_init(khb, zdev->dma_base, idx);
	memset(key_buf, 0, ZX_SLOT_KEY_STRIDE);
	memset(dyn_buf, 0, ZX_SLOT_DYN_STRIDE);

	slot->areq = areq;
	slot->assoc_skip = 0;
	slot->dst_skip = 0;

	if (type == CRYPTO_ALG_TYPE_SKCIPHER) {
		struct skcipher_request *req = skcipher_request_cast(areq);
		struct zx_sk_ctx *ctx = crypto_skcipher_ctx(crypto_skcipher_reqtfm(req));
		struct zx_sk_reqctx *rctx = skcipher_request_ctx(req);
		bool use_dec_key = rctx->decrypt && ctx->alg != ZX_ALG_AES_CTR;

		nents = sg_nents_for_len(req->src, req->cryptlen);
		if (nents < 0 || sg_pcopy_to_buffer(req->src, nents, src_buf, req->cryptlen, 0) != req->cryptlen)
			return -EINVAL;

		slot->kind = ZX_KIND_SKCIPHER;
		slot->decrypt = rctx->decrypt;
		slot->alg = ctx->alg;
		slot->out_len = req->cryptlen;

		if (ctx->alg == ZX_ALG_AES_CBC && rctx->decrypt)
			memcpy(slot->next_iv, src_buf + req->cryptlen - AES_BLOCK_SIZE, AES_BLOCK_SIZE);

		khb[0] = 0x40 | (rctx->decrypt ? 1 : 0);
		khb[1] = ctx->alg;
		khb[4] = 0x01;
		khb[5] = ctx->keylen;
		put_unaligned_be32(zdev->dma_base + zx_slot_src_off(idx), khb + 0x08);
		put_unaligned_be32(0xffffffff, khb + 0x0c);
		put_unaligned_be16(req->cryptlen, khb + 0x10);
		put_unaligned_be16(req->cryptlen, khb + 0x16);

		memcpy(key_buf, use_dec_key ? ctx->dec_key : ctx->enc_key, ctx->keylen);
		if (ctx->is_rfc3686) {
			memcpy(dyn_buf, ctx->nonce, ZX_RFC3686_NONCE_SIZE);
			memcpy(dyn_buf + ZX_RFC3686_NONCE_SIZE, req->iv, ZX_RFC3686_IV_SIZE);
			put_unaligned_be32(1, dyn_buf + 12);
		} else if (ctx->alg != ZX_ALG_AES_ECB) {
			memcpy(dyn_buf, req->iv, AES_BLOCK_SIZE);
		}
		if (rctx->decrypt)
			atomic64_inc(&zdev->stat_dec);
		else
			atomic64_inc(&zdev->stat_enc);
	} else if (type == CRYPTO_ALG_TYPE_AEAD) {
		struct aead_request *req = container_of(areq, struct aead_request, base);
		struct crypto_aead *tfm = crypto_aead_reqtfm(req);
		struct zx_aead_ctx *ctx = crypto_aead_ctx(tfm);
		struct zx_aead_reqctx *rctx = aead_request_ctx(req);
		unsigned int authsize = crypto_aead_authsize(tfm);

		slot->kind = ctx->kind;
		slot->decrypt = rctx->decrypt;
		slot->alg = ctx->alg;
		slot->auth_alg = ctx->auth_alg;
		slot->assoc_skip = req->assoclen;

		if (ctx->kind == ZX_KIND_GCM || ctx->kind == ZX_KIND_RFC4106) {
			u16 aad_len = (ctx->kind == ZX_KIND_RFC4106) ?
				      (req->assoclen - ZX_RFC4106_IV_SIZE) : req->assoclen;
			u16 cryptlen = rctx->decrypt ? (req->cryptlen - authsize) : req->cryptlen;
			u16 icv_off = rctx->decrypt ? (aad_len + cryptlen) : cryptlen;
			unsigned int total_in = req->assoclen + req->cryptlen;

			nents = sg_nents_for_len(req->src, total_in);
			if (nents < 0)
				return -EINVAL;
			if (aad_len && sg_pcopy_to_buffer(req->src, nents, aad_buf, aad_len, 0) != aad_len)
				return -EINVAL;
			if (sg_pcopy_to_buffer(req->src, nents, src_buf, req->cryptlen, req->assoclen) != req->cryptlen)
				return -EINVAL;

			slot->out_len = rctx->decrypt ? cryptlen : (cryptlen + authsize);
			slot->dst_skip = 0;

			khb[0] = 0x40 | (rctx->decrypt ? 1 : 0);
			khb[1] = ZX_ALG_AES_GCM;
			khb[4] = 0x01;
			khb[5] = ctx->keylen;
			put_unaligned_be32(zdev->dma_base + zx_slot_aad_off(idx), khb + 0x08);
			put_unaligned_be32(zdev->dma_base + zx_slot_src_off(idx), khb + 0x0c);
			put_unaligned_be16(aad_len, khb + 0x10);
			put_unaligned_be16(req->cryptlen, khb + 0x12);
			put_unaligned_be16(aad_len, khb + 0x14);
			put_unaligned_be16(cryptlen, khb + 0x16);
			put_unaligned_be16(0, khb + 0x18);
			put_unaligned_be16(aad_len, khb + 0x1a);
			put_unaligned_be16(icv_off, khb + 0x28);
			put_unaligned_be16(authsize, khb + 0x2a);

			memcpy(key_buf, ctx->enc_key, ctx->keylen);
			if (ctx->kind == ZX_KIND_RFC4106) {
				memcpy(dyn_buf, ctx->salt, ZX_RFC4106_SALT_SIZE);
				memcpy(dyn_buf + ZX_RFC4106_SALT_SIZE, req->iv, ZX_RFC4106_IV_SIZE);
			} else {
				memcpy(dyn_buf, req->iv, ZX_GCM_IV_SIZE);
			}
			put_unaligned_be32(1, dyn_buf + 12); /* J0 = iv12 || 0x00000001 */
			atomic64_inc(&zdev->stat_gcm);
		} else {
			/* authenc(hmac(sha256|sha1), cbc(aes)) */
			u16 assoc = req->assoclen;
			u16 ct_len = rctx->decrypt ? (req->cryptlen - authsize) : req->cryptlen;
			u16 total_in = assoc + req->cryptlen;

			nents = sg_nents_for_len(req->src, total_in);
			if (nents < 0 || sg_pcopy_to_buffer(req->src, nents, src_buf, total_in, 0) != total_in)
				return -EINVAL;

			slot->out_len = rctx->decrypt ? ct_len : (ct_len + authsize);
			slot->dst_skip = assoc;

			khb[0] = rctx->decrypt ? 0x91 : 0x60;
			khb[1] = ZX_ALG_AES_CBC;
			khb[2] = ctx->auth_alg;
			khb[4] = 0x00; /* combined cipher+auth requires frag_flag = 0 */
			khb[5] = ctx->keylen;
			khb[6] = ctx->auth_keylen;
			put_unaligned_be32(zdev->dma_base + zx_slot_src_off(idx), khb + 0x08);
			put_unaligned_be32(0xffffffff, khb + 0x0c);
			put_unaligned_be16(total_in, khb + 0x10);
			put_unaligned_be16(assoc, khb + 0x14);
			put_unaligned_be16(ct_len, khb + 0x16);
			put_unaligned_be16(assoc ? 0 : 0xffff, khb + 0x18);
			put_unaligned_be16(assoc, khb + 0x1a);
			put_unaligned_be16(assoc + ct_len, khb + 0x28);
			put_unaligned_be16(authsize, khb + 0x2a);
			put_unaligned_be16(assoc, khb + 0x3c); /* dstdataoffset */

			memcpy(key_buf, rctx->decrypt ? ctx->dec_key : ctx->enc_key, ctx->keylen);
			memcpy(key_buf + ctx->keylen, ctx->auth_key, ctx->auth_keylen);
			memcpy(dyn_buf, req->iv, AES_BLOCK_SIZE);
			atomic64_inc(&zdev->stat_authenc);
		}
	} else {
		/* AHASH single-shot HMAC-SHA256 digest */
		struct ahash_request *req = ahash_request_cast(areq);
		struct zx_hmac_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));

		nents = sg_nents_for_len(req->src, req->nbytes);
		if (nents < 0 || sg_pcopy_to_buffer(req->src, nents, src_buf, req->nbytes, 0) != req->nbytes)
			return -EINVAL;

		slot->kind = ZX_KIND_HMAC;
		slot->decrypt = false;
		slot->out_len = SHA256_DIGEST_SIZE;

		khb[0] = 0x80;
		khb[2] = ZX_ALG_HMAC_SHA256;
		khb[4] = 0x01;
		khb[6] = ctx->keylen;
		put_unaligned_be32(zdev->dma_base + zx_slot_src_off(idx), khb + 0x08);
		put_unaligned_be32(0xffffffff, khb + 0x0c);
		put_unaligned_be16(req->nbytes, khb + 0x10);
		put_unaligned_be16(req->nbytes, khb + 0x16);
		put_unaligned_be16(0, khb + 0x28);
		put_unaligned_be16(SHA256_DIGEST_SIZE, khb + 0x2a);

		memcpy(key_buf, ctx->key, ctx->keylen);
		atomic64_inc(&zdev->stat_hmac);
	}

	put_unaligned_be32(zdev->dma_base + zx_slot_khb_off(idx), pd + 0x24);
	put_unaligned_be16(slot->decrypt ? 1 : 0, pd + 0x38);
	return 0;
}

static void zx_kick_locked(struct zx_ipsec_dev *zdev,
			   struct crypto_async_request **done_reqs,
			   int *done_errs, unsigned int *done_cnt,
			   unsigned int done_cap,
			   struct crypto_async_request **backlog_reqs,
			   unsigned int *backlog_cnt,
			   unsigned int backlog_cap,
			   bool *need_requeue)
{
	/*
	 * Ensure a request promoted out of backlog during a single kick can
	 * never be dequeued within the same pass before its -EINPROGRESS
	 * notification completes.
	 */
	BUILD_BUG_ON(ZX_NUM_SLOTS >= ZX_QUEUE_BACKLOG);
	BUILD_BUG_ON(ZX_DONE_CAP >= ZX_QUEUE_BACKLOG);

	while (!zdev->failed && !zdev->stopping && !zdev->wd_timed_out &&
	       zdev->in_flight < ZX_NUM_SLOTS) {
		struct crypto_async_request *backlog, *areq;
		const struct zx_queue_regs *q;
		unsigned int idx;
		int err;

		if (*done_cnt >= done_cap ||
		    (backlog_reqs && *backlog_cnt >= backlog_cap)) {
			if (need_requeue)
				*need_requeue = true;
			else
				queue_work(system_bh_wq, &zdev->done_work);
			break;
		}
		backlog = crypto_get_backlog(&zdev->queue);
		if (backlog && !backlog_reqs) {
			/* Serialize backlog promotion & -EINPROGRESS inside done_work. */
			if (need_requeue)
				*need_requeue = true;
			else
				queue_work(system_bh_wq, &zdev->done_work);
			break;
		}
		areq = crypto_dequeue_request(&zdev->queue);
		if (!areq)
			break;
		if (backlog) {
			backlog_reqs[*backlog_cnt] = backlog;
			(*backlog_cnt)++;
		}

		idx = find_first_zero_bit(&zdev->slot_bitmap, ZX_NUM_SLOTS);
		if (idx >= ZX_NUM_SLOTS) {
			done_reqs[*done_cnt] = areq;
			done_errs[*done_cnt] = -EIO;
			(*done_cnt)++;
			break;
		}

		err = zx_prepare_slot_locked(zdev, idx, areq);
		if (err) {
			done_reqs[*done_cnt] = areq;
			done_errs[*done_cnt] = err;
			(*done_cnt)++;
			continue;
		}

		set_bit(idx, &zdev->slot_bitmap);
		zdev->slots[idx].in_use = true;
		zdev->slots[idx].submit_jiffies = jiffies;
		zdev->in_flight++;
		if (zdev->in_flight > zdev->max_inflight)
			zdev->max_inflight = zdev->in_flight;

		q = zdev->slots[idx].decrypt ? &zx_q_dec : &zx_q_enc;
		dma_wmb();
		writel(1, zdev->qc + q->request_credit);
		writel(zdev->dma_base + zx_slot_pd_off(idx), zdev->qc + q->submit);
	}

	if (zdev->in_flight && !zdev->failed && !zdev->stopping && !zdev->wd_timed_out)
		queue_delayed_work(system_dfl_wq, &zdev->wd_work, msecs_to_jiffies(200));
}

static void zx_complete_one_locked(struct zx_ipsec_dev *zdev, unsigned int idx,
				   u16 pd_err,
				   struct crypto_async_request **done_reqs,
				   int *done_errs, unsigned int *done_cnt,
				   unsigned int done_cap)
{
	struct zx_slot *slot = &zdev->slots[idx];
	u8 *dst_buf = zdev->arena + zx_slot_dst_off(idx);
	int ret = 0;

	if (pd_err == 0xffff) {
		if (slot->kind == ZX_KIND_SKCIPHER) {
			struct skcipher_request *req = skcipher_request_cast(slot->areq);
			int nents = sg_nents_for_len(req->dst, slot->out_len);

			if (nents < 0 ||
			    sg_pcopy_from_buffer(req->dst, nents, dst_buf, slot->out_len, 0) != slot->out_len) {
				ret = -EINVAL;
			} else if (slot->alg == ZX_ALG_AES_CBC) {
				if (slot->decrypt)
					memcpy(req->iv, slot->next_iv, AES_BLOCK_SIZE);
				else
					memcpy(req->iv, dst_buf + slot->out_len - AES_BLOCK_SIZE, AES_BLOCK_SIZE);
			} else if (slot->alg == ZX_ALG_AES_CTR) {
				struct zx_sk_ctx *ctx = crypto_skcipher_ctx(crypto_skcipher_reqtfm(req));

				if (!ctx->is_rfc3686) {
					unsigned int blocks = DIV_ROUND_UP(slot->out_len, AES_BLOCK_SIZE);

					while (blocks--)
						crypto_inc(req->iv, AES_BLOCK_SIZE);
				}
			}
		} else if (slot->kind == ZX_KIND_HMAC) {
			struct ahash_request *req = ahash_request_cast(slot->areq);

			memcpy(req->result, dst_buf, slot->out_len);
		} else {
			struct aead_request *req = container_of(slot->areq, struct aead_request, base);
			int nents = sg_nents_for_len(req->dst, slot->assoc_skip + slot->out_len);

			if (nents < 0 ||
			    sg_pcopy_from_buffer(req->dst, nents, dst_buf + slot->dst_skip,
						 slot->out_len, slot->assoc_skip) != slot->out_len)
				ret = -EINVAL;
		}
	} else if (((pd_err - 0x1102) & 0xefff) == 0) {
		atomic64_inc(&zdev->stat_auth_fail);
		ret = -EBADMSG;
	} else {
		ret = -EIO;
	}

	memzero_explicit(zdev->arena + zx_slot_key_off(idx), ZX_SLOT_KEY_STRIDE);
	memzero_explicit(zdev->arena + zx_slot_dyn_off(idx), ZX_SLOT_DYN_STRIDE);
	slot->in_use = false;
	clear_bit(idx, &zdev->slot_bitmap);
	if (zdev->in_flight)
		zdev->in_flight--;

	if (*done_cnt < done_cap) {
		done_reqs[*done_cnt] = slot->areq;
		done_errs[*done_cnt] = ret;
		(*done_cnt)++;
	}
}

static void zx_drain_dir_locked(struct zx_ipsec_dev *zdev, bool decrypt,
				struct crypto_async_request **done_reqs,
				int *done_errs, unsigned int *done_cnt,
				unsigned int done_cap,
				struct list_head *fail_list)
{
	const struct zx_queue_regs *q = decrypt ? &zx_q_dec : &zx_q_enc;

	while (!zdev->failed && *done_cnt < done_cap &&
	       readl(zdev->qc + q->output_count)) {
		u32 phys = readl(zdev->qc + q->complete);
		u32 off, idx;
		u16 pd_err;

		writel(1, zdev->qc + q->completion_credit);
		if (phys < zdev->dma_base) {
			zx_fail_engine_locked(zdev, "completion addr below arena", fail_list);
			return;
		}
		off = phys - zdev->dma_base;
		idx = off / ZX_SLOT_PD_STRIDE;
		if ((off % ZX_SLOT_PD_STRIDE) || idx >= ZX_NUM_SLOTS ||
		    !zdev->slots[idx].in_use || zdev->slots[idx].decrypt != decrypt) {
			zx_fail_engine_locked(zdev, "unexpected completion slot", fail_list);
			return;
		}
		dma_rmb();
		pd_err = get_unaligned_be16(zdev->arena + zx_slot_pd_off(idx) + ZX_PD_STATUS_OFF);
		zx_complete_one_locked(zdev, idx, pd_err, done_reqs, done_errs,
				       done_cnt, done_cap);
	}
}

static void zx_fire_backlog(struct crypto_async_request **reqs, unsigned int cnt)
{
	unsigned int i;

	if (!cnt)
		return;
	local_bh_disable();
	for (i = 0; i < cnt; i++)
		crypto_request_complete(reqs[i], -EINPROGRESS);
	local_bh_enable();
}

static void zx_fire_completions(struct crypto_async_request **done_reqs,
				int *done_errs, unsigned int done_cnt,
				struct list_head *fail_list)
{
	struct crypto_async_request *areq, *tmp;
	unsigned int i;

	if (!done_cnt && (!fail_list || list_empty(fail_list)))
		return;
	local_bh_disable();
	for (i = 0; i < done_cnt; i++)
		crypto_request_complete(done_reqs[i], done_errs[i]);
	if (fail_list) {
		list_for_each_entry_safe(areq, tmp, fail_list, list) {
			list_del_init(&areq->list);
			crypto_request_complete(areq, -EIO);
		}
	}
	local_bh_enable();
}

static void zx_done_worker(struct work_struct *work)
{
	struct zx_ipsec_dev *zdev = container_of(work, struct zx_ipsec_dev, done_work);
	unsigned int done_cnt = 0, backlog_cnt = 0;
	LIST_HEAD(fail_list);
	unsigned long flags;
	bool requeue = false;

	spin_lock_bh(&zdev->lock);
	if (zdev->wd_timed_out && !zdev->failed)
		zx_fail_engine_locked(zdev, "hardware completion timeout", &fail_list);
	zx_drain_dir_locked(zdev, false, zdev->wdone_reqs, zdev->wdone_errs,
			    &done_cnt, ZX_DONE_CAP, &fail_list);
	zx_drain_dir_locked(zdev, true, zdev->wdone_reqs, zdev->wdone_errs,
			    &done_cnt, ZX_DONE_CAP, &fail_list);
	zx_kick_locked(zdev, zdev->wdone_reqs, zdev->wdone_errs,
		       &done_cnt, ZX_DONE_CAP,
		       zdev->wbacklog_reqs, &backlog_cnt, ZX_NUM_SLOTS,
		       &requeue);
	if (backlog_cnt)
		zdev->backlog_notifying = true;

	spin_lock_irqsave(&zdev->irq_lock, flags);
	if (!zdev->failed && !zdev->stopping && !zdev->wd_timed_out) {
		zdev->irq_masked = false;
		writel(0xf, zdev->qc + ZX_QC_PD_IRQ_EN);
		if (readl(zdev->qc + zx_q_enc.output_count) ||
		    readl(zdev->qc + zx_q_dec.output_count))
			requeue = true;
	}
	spin_unlock_irqrestore(&zdev->irq_lock, flags);
	spin_unlock_bh(&zdev->lock);

	/*
	 * Notify promoted backlog requests while backlog_notifying fences
	 * concurrent enqueue kicks, wd_work only flags wd_timed_out for this
	 * non-reentrant worker, and quiesce waits via cancel_work_sync().
	 * None of these backlog requests can be dequeued, completed, or failed
	 * until after their -EINPROGRESS callbacks finish.
	 */
	if (backlog_cnt) {
		zx_fire_backlog(zdev->wbacklog_reqs, backlog_cnt);
		spin_lock_bh(&zdev->lock);
		zdev->backlog_notifying = false;
		if (!zdev->stopping &&
		    (zdev->wd_timed_out ||
		     (!zdev->failed && zdev->in_flight < ZX_NUM_SLOTS &&
		      zdev->queue.qlen)))
			requeue = true;
		spin_unlock_bh(&zdev->lock);
	}

	zx_fire_completions(zdev->wdone_reqs, zdev->wdone_errs, done_cnt, &fail_list);
	if (requeue && !READ_ONCE(zdev->stopping))
		queue_work(system_bh_wq, &zdev->done_work);
}

static void zx_wd_worker(struct work_struct *work)
{
	struct zx_ipsec_dev *zdev = container_of(work, struct zx_ipsec_dev, wd_work.work);
	unsigned int i;
	bool timed_out = false;

	spin_lock_bh(&zdev->lock);
	if (!zdev->failed && !zdev->stopping && !zdev->wd_timed_out && zdev->in_flight) {
		for (i = 0; i < ZX_NUM_SLOTS; i++) {
			if (!zdev->slots[i].in_use)
				continue;
			if (time_after(jiffies, zdev->slots[i].submit_jiffies +
				       msecs_to_jiffies(ZX_WD_TIMEOUT_MS))) {
				timed_out = true;
				break;
			}
		}
		if (timed_out) {
			/* Defer queue failure drain to done_work so backlog -EINPROGRESS never races. */
			zdev->wd_timed_out = true;
			queue_work(system_bh_wq, &zdev->done_work);
		} else {
			queue_delayed_work(system_dfl_wq, &zdev->wd_work, msecs_to_jiffies(200));
		}
	}
	spin_unlock_bh(&zdev->lock);
}

static irqreturn_t zx_irq_handler(int irq, void *data)
{
	struct zx_ipsec_dev *zdev = data;

	spin_lock(&zdev->irq_lock);
	(void)readl(zdev->qc + ZX_QC_PD_IRQ_STATUS);
	writel(0, zdev->qc + ZX_QC_PD_IRQ_EN);
	(void)readl(zdev->qc + ZX_QC_PD_IRQ_EN);
	zdev->irq_masked = true;
	spin_unlock(&zdev->irq_lock);

	atomic64_inc(&zdev->stat_irqs);
	if (!READ_ONCE(zdev->stopping))
		queue_work(system_bh_wq, &zdev->done_work);
	return IRQ_HANDLED;
}

static int zx_enqueue_hw_rcu(struct crypto_async_request *areq)
{
	struct crypto_async_request *done_reqs[ZX_ENQUEUE_DONE_CAP];
	int done_errs[ZX_ENQUEUE_DONE_CAP];
	unsigned int done_cnt = 0;
	struct zx_ipsec_dev *zdev;
	int ret;

	rcu_read_lock();
	zdev = rcu_dereference(zx_gdev);
	if (!zdev || READ_ONCE(zdev->failed) || READ_ONCE(zdev->stopping) ||
	    READ_ONCE(zdev->wd_timed_out)) {
		rcu_read_unlock();
		return -ENODEV;
	}
	spin_lock_bh(&zdev->lock);
	if (zdev->failed || zdev->stopping || zdev->wd_timed_out) {
		spin_unlock_bh(&zdev->lock);
		rcu_read_unlock();
		return -ENODEV;
	}
	ret = crypto_enqueue_request(&zdev->queue, areq);
	if (zdev->backlog_notifying || crypto_get_backlog(&zdev->queue))
		queue_work(system_bh_wq, &zdev->done_work);
	else
		zx_kick_locked(zdev, done_reqs, done_errs, &done_cnt,
			       ZX_ENQUEUE_DONE_CAP, NULL, NULL, 0, NULL);
	spin_unlock_bh(&zdev->lock);
	rcu_read_unlock();

	zx_fire_completions(done_reqs, done_errs, done_cnt, NULL);
	return ret;
}

/* ---- Skcipher callbacks ---- */

static int zx_sk_fallback(struct skcipher_request *req, bool decrypt)
{
	struct zx_sk_ctx *ctx = crypto_skcipher_ctx(crypto_skcipher_reqtfm(req));
	SYNC_SKCIPHER_REQUEST_ON_STACK(subreq, ctx->fallback);
	int ret;

	zx_stat_inc_fallback();
	skcipher_request_set_sync_tfm(subreq, ctx->fallback);
	skcipher_request_set_callback(subreq, req->base.flags, NULL, NULL);
	skcipher_request_set_crypt(subreq, req->src, req->dst, req->cryptlen, req->iv);
	ret = decrypt ? crypto_skcipher_decrypt(subreq) : crypto_skcipher_encrypt(subreq);
	skcipher_request_zero(subreq);
	return ret;
}

static int zx_sk_setkey(struct crypto_skcipher *tfm, const u8 *key, unsigned int len)
{
	struct zx_sk_ctx *ctx = crypto_skcipher_ctx(tfm);
	u8 dec_key[AES_MAX_KEY_SIZE];
	unsigned int aes_len = len;
	int ret;

	if (ctx->is_rfc3686) {
		if (len < ZX_RFC3686_NONCE_SIZE)
			return -EINVAL;
		aes_len = len - ZX_RFC3686_NONCE_SIZE;
	}
	ret = zx_aes_dec_seed(dec_key, key, aes_len);
	if (ret)
		return ret;
	crypto_sync_skcipher_clear_flags(ctx->fallback, CRYPTO_TFM_REQ_MASK);
	crypto_sync_skcipher_set_flags(ctx->fallback,
				       crypto_skcipher_get_flags(tfm) & CRYPTO_TFM_REQ_MASK);
	ret = crypto_sync_skcipher_setkey(ctx->fallback, key, len);
	if (ret) {
		memzero_explicit(dec_key, sizeof(dec_key));
		return ret;
	}
	if (ctx->is_rfc3686)
		memcpy(ctx->nonce, key + aes_len, ZX_RFC3686_NONCE_SIZE);
	memcpy(ctx->enc_key, key, aes_len);
	memcpy(ctx->dec_key, dec_key, aes_len);
	ctx->keylen = aes_len;
	memzero_explicit(dec_key, sizeof(dec_key));
	return 0;
}

static int zx_sk_crypt(struct skcipher_request *req, bool decrypt)
{
	struct zx_sk_ctx *ctx = crypto_skcipher_ctx(crypto_skcipher_reqtfm(req));
	struct zx_sk_reqctx *rctx = skcipher_request_ctx(req);
	unsigned int thresh = READ_ONCE(small_thresh);
	int ret;

	if (!req->cryptlen)
		return 0;
	if (ctx->alg != ZX_ALG_AES_CTR && !IS_ALIGNED(req->cryptlen, AES_BLOCK_SIZE))
		return -EINVAL;
	if (req->cryptlen > ZX_MAX_DATA || req->cryptlen < thresh)
		return zx_sk_fallback(req, decrypt);

	rctx->kind = ZX_KIND_SKCIPHER;
	rctx->decrypt = decrypt;
	ret = zx_enqueue_hw_rcu(&req->base);
	if (ret == -ENODEV)
		return zx_sk_fallback(req, decrypt);
	return ret;
}

static int zx_sk_encrypt(struct skcipher_request *req)
{
	return zx_sk_crypt(req, false);
}

static int zx_sk_decrypt(struct skcipher_request *req)
{
	return zx_sk_crypt(req, true);
}

static int zx_sk_init_common(struct crypto_skcipher *tfm, u8 alg, bool is_rfc3686)
{
	struct zx_sk_ctx *ctx = crypto_skcipher_ctx(tfm);
	const char *name = crypto_tfm_alg_name(&tfm->base);

	ctx->alg = alg;
	ctx->is_rfc3686 = is_rfc3686;
	ctx->fallback = crypto_alloc_sync_skcipher(name, 0, CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fallback))
		return PTR_ERR(ctx->fallback);
	crypto_skcipher_set_reqsize(tfm, sizeof(struct zx_sk_reqctx));
	return 0;
}

static int zx_ecb_init(struct crypto_skcipher *tfm) { return zx_sk_init_common(tfm, ZX_ALG_AES_ECB, false); }
static int zx_cbc_init(struct crypto_skcipher *tfm) { return zx_sk_init_common(tfm, ZX_ALG_AES_CBC, false); }
static int zx_ctr_init(struct crypto_skcipher *tfm) { return zx_sk_init_common(tfm, ZX_ALG_AES_CTR, false); }
static int zx_rfc3686_init(struct crypto_skcipher *tfm) { return zx_sk_init_common(tfm, ZX_ALG_AES_CTR, true); }

static void zx_sk_exit(struct crypto_skcipher *tfm)
{
	struct zx_sk_ctx *ctx = crypto_skcipher_ctx(tfm);

	crypto_free_sync_skcipher(ctx->fallback);
	memzero_explicit(ctx, sizeof(*ctx));
}

static struct skcipher_alg zx_sk_algs[] = {
	{
		.base = {
			.cra_name = "ecb(aes)",
			.cra_driver_name = "ecb-aes-zx279133",
			.cra_priority = 300,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = AES_BLOCK_SIZE,
			.cra_ctxsize = sizeof(struct zx_sk_ctx),
			.cra_module = THIS_MODULE,
		},
		.min_keysize = AES_MIN_KEY_SIZE,
		.max_keysize = AES_MAX_KEY_SIZE,
		.setkey = zx_sk_setkey,
		.encrypt = zx_sk_encrypt,
		.decrypt = zx_sk_decrypt,
		.init = zx_ecb_init,
		.exit = zx_sk_exit,
	},
	{
		.base = {
			.cra_name = "cbc(aes)",
			.cra_driver_name = "cbc-aes-zx279133",
			.cra_priority = 300,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = AES_BLOCK_SIZE,
			.cra_ctxsize = sizeof(struct zx_sk_ctx),
			.cra_module = THIS_MODULE,
		},
		.min_keysize = AES_MIN_KEY_SIZE,
		.max_keysize = AES_MAX_KEY_SIZE,
		.ivsize = AES_BLOCK_SIZE,
		.setkey = zx_sk_setkey,
		.encrypt = zx_sk_encrypt,
		.decrypt = zx_sk_decrypt,
		.init = zx_cbc_init,
		.exit = zx_sk_exit,
	},
	{
		.base = {
			.cra_name = "ctr(aes)",
			.cra_driver_name = "ctr-aes-zx279133",
			.cra_priority = 300,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = 1,
			.cra_ctxsize = sizeof(struct zx_sk_ctx),
			.cra_module = THIS_MODULE,
		},
		.min_keysize = AES_MIN_KEY_SIZE,
		.max_keysize = AES_MAX_KEY_SIZE,
		.ivsize = AES_BLOCK_SIZE,
		.chunksize = AES_BLOCK_SIZE,
		.setkey = zx_sk_setkey,
		.encrypt = zx_sk_encrypt,
		.decrypt = zx_sk_decrypt,
		.init = zx_ctr_init,
		.exit = zx_sk_exit,
	},
	{
		.base = {
			.cra_name = "rfc3686(ctr(aes))",
			.cra_driver_name = "rfc3686-ctr-aes-zx279133",
			.cra_priority = 300,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = 1,
			.cra_ctxsize = sizeof(struct zx_sk_ctx),
			.cra_module = THIS_MODULE,
		},
		.min_keysize = AES_MIN_KEY_SIZE + ZX_RFC3686_NONCE_SIZE,
		.max_keysize = AES_MAX_KEY_SIZE + ZX_RFC3686_NONCE_SIZE,
		.ivsize = ZX_RFC3686_IV_SIZE,
		.chunksize = AES_BLOCK_SIZE,
		.setkey = zx_sk_setkey,
		.encrypt = zx_sk_encrypt,
		.decrypt = zx_sk_decrypt,
		.init = zx_rfc3686_init,
		.exit = zx_sk_exit,
	},
};

/* ---- AEAD callbacks (GCM, RFC4106 GCM, Authenc CBC+HMAC) ---- */

static int zx_aead_fallback(struct aead_request *req, bool decrypt)
{
	struct zx_aead_ctx *ctx = crypto_aead_ctx(crypto_aead_reqtfm(req));
	struct zx_aead_reqctx *rctx = aead_request_ctx(req);

	zx_stat_inc_fallback();
	aead_request_set_tfm(&rctx->fb_req, ctx->fallback);
	aead_request_set_callback(&rctx->fb_req, req->base.flags,
				  req->base.complete, req->base.data);
	aead_request_set_crypt(&rctx->fb_req, req->src, req->dst, req->cryptlen, req->iv);
	aead_request_set_ad(&rctx->fb_req, req->assoclen);
	return decrypt ? crypto_aead_decrypt(&rctx->fb_req) : crypto_aead_encrypt(&rctx->fb_req);
}

static int zx_gcm_setkey(struct crypto_aead *tfm, const u8 *key, unsigned int len)
{
	struct zx_aead_ctx *ctx = crypto_aead_ctx(tfm);
	unsigned int aes_len = len;
	int ret;

	if (ctx->kind == ZX_KIND_RFC4106) {
		if (len < ZX_RFC4106_SALT_SIZE)
			return -EINVAL;
		aes_len = len - ZX_RFC4106_SALT_SIZE;
	}
	if (aes_len != AES_KEYSIZE_128 && aes_len != AES_KEYSIZE_192 && aes_len != AES_KEYSIZE_256)
		return -EINVAL;
	crypto_aead_clear_flags(ctx->fallback, CRYPTO_TFM_REQ_MASK);
	crypto_aead_set_flags(ctx->fallback, crypto_aead_get_flags(tfm) & CRYPTO_TFM_REQ_MASK);
	ret = crypto_aead_setkey(ctx->fallback, key, len);
	if (ret)
		return ret;
	if (ctx->kind == ZX_KIND_RFC4106)
		memcpy(ctx->salt, key + aes_len, ZX_RFC4106_SALT_SIZE);
	memcpy(ctx->enc_key, key, aes_len);
	ctx->keylen = aes_len;
	return 0;
}

static int zx_gcm_setauthsize(struct crypto_aead *tfm, unsigned int authsize)
{
	struct zx_aead_ctx *ctx = crypto_aead_ctx(tfm);

	if (ctx->kind == ZX_KIND_RFC4106) {
		if (authsize != 8 && authsize != 12 && authsize != 16)
			return -EINVAL;
	} else {
		switch (authsize) {
		case 4: case 8: case 12: case 13: case 14: case 15: case 16:
			break;
		default:
			return -EINVAL;
		}
	}
	return crypto_aead_setauthsize(ctx->fallback, authsize);
}

static int zx_authenc_setkey(struct crypto_aead *tfm, const u8 *key, unsigned int len)
{
	struct zx_aead_ctx *ctx = crypto_aead_ctx(tfm);
	struct crypto_authenc_keys keys;
	u8 dec_key[AES_MAX_KEY_SIZE];
	int ret;

	ret = crypto_authenc_extractkeys(&keys, key, len);
	if (ret)
		return ret;
	ret = zx_aes_dec_seed(dec_key, keys.enckey, keys.enckeylen);
	if (ret) {
		memzero_explicit(&keys, sizeof(keys));
		return ret;
	}
	crypto_aead_clear_flags(ctx->fallback, CRYPTO_TFM_REQ_MASK);
	crypto_aead_set_flags(ctx->fallback, crypto_aead_get_flags(tfm) & CRYPTO_TFM_REQ_MASK);
	ret = crypto_aead_setkey(ctx->fallback, key, len);
	if (ret) {
		memzero_explicit(dec_key, sizeof(dec_key));
		memzero_explicit(&keys, sizeof(keys));
		return ret;
	}
	memcpy(ctx->enc_key, keys.enckey, keys.enckeylen);
	memcpy(ctx->dec_key, dec_key, keys.enckeylen);
	ctx->keylen = keys.enckeylen;
	if (keys.authkeylen <= ZX_MAX_HMAC_KEY) {
		memcpy(ctx->auth_key, keys.authkey, keys.authkeylen);
		ctx->auth_keylen = keys.authkeylen;
	} else {
		ctx->auth_keylen = 0; /* force software fallback */
	}
	memzero_explicit(dec_key, sizeof(dec_key));
	memzero_explicit(&keys, sizeof(keys));
	return 0;
}

static int zx_authenc_setauthsize(struct crypto_aead *tfm, unsigned int authsize)
{
	struct zx_aead_ctx *ctx = crypto_aead_ctx(tfm);

	if (authsize > ctx->digest_size)
		return -EINVAL;
	return crypto_aead_setauthsize(ctx->fallback, authsize);
}

static int zx_aead_crypt(struct aead_request *req, bool decrypt)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct zx_aead_ctx *ctx = crypto_aead_ctx(tfm);
	struct zx_aead_reqctx *rctx = aead_request_ctx(req);
	unsigned int authsize = crypto_aead_authsize(tfm);
	unsigned int thresh = READ_ONCE(small_thresh);
	bool trunc_ok = READ_ONCE(hw_trunc_auth);
	unsigned int cryptlen;
	int ret;

	if (decrypt && req->cryptlen < authsize)
		return -EINVAL;
	cryptlen = decrypt ? (req->cryptlen - authsize) : req->cryptlen;

	if (ctx->kind == ZX_KIND_RFC4106 && req->assoclen != 16 && req->assoclen != 20)
		return -EINVAL;

	if (cryptlen == 0 || cryptlen < thresh)
		return zx_aead_fallback(req, decrypt);

	if (ctx->kind == ZX_KIND_GCM || ctx->kind == ZX_KIND_RFC4106) {
		u32 aad_len = (ctx->kind == ZX_KIND_RFC4106) ?
			      (req->assoclen - ZX_RFC4106_IV_SIZE) : req->assoclen;

		if (authsize != ZX_GCM_TAG_SIZE || aad_len > ZX_MAX_AAD ||
		    req->cryptlen > ZX_MAX_DATA || cryptlen + authsize > ZX_MAX_DATA)
			return zx_aead_fallback(req, decrypt);
	} else {
		if (!IS_ALIGNED(cryptlen, AES_BLOCK_SIZE))
			return -EINVAL;
		if (!ctx->auth_keylen || req->assoclen == 0 || authsize == 0 ||
		    req->assoclen > ZX_MAX_DATA || req->cryptlen > ZX_MAX_DATA ||
		    (!trunc_ok && authsize != ctx->digest_size) ||
		    req->assoclen + req->cryptlen + authsize > ZX_MAX_DATA)
			return zx_aead_fallback(req, decrypt);
	}

	rctx->kind = ctx->kind;
	rctx->decrypt = decrypt;
	ret = zx_enqueue_hw_rcu(&req->base);
	if (ret == -ENODEV)
		return zx_aead_fallback(req, decrypt);
	return ret;
}

static int zx_aead_encrypt(struct aead_request *req) { return zx_aead_crypt(req, false); }
static int zx_aead_decrypt(struct aead_request *req) { return zx_aead_crypt(req, true); }

static int zx_aead_init_common(struct crypto_aead *tfm, enum zx_req_kind kind,
			       u8 alg, u8 auth_alg, u8 digest_size)
{
	struct zx_aead_ctx *ctx = crypto_aead_ctx(tfm);
	const char *name = crypto_tfm_alg_name(&tfm->base);

	ctx->kind = kind;
	ctx->alg = alg;
	ctx->auth_alg = auth_alg;
	ctx->digest_size = digest_size;
	ctx->fallback = crypto_alloc_aead(name, 0, CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fallback))
		return PTR_ERR(ctx->fallback);
	crypto_aead_set_reqsize(tfm, sizeof(struct zx_aead_reqctx) +
				     crypto_aead_reqsize(ctx->fallback));
	return 0;
}

static int zx_gcm_init(struct crypto_aead *tfm)
{
	return zx_aead_init_common(tfm, ZX_KIND_GCM, ZX_ALG_AES_GCM, 0, ZX_GCM_TAG_SIZE);
}

static int zx_rfc4106_init(struct crypto_aead *tfm)
{
	return zx_aead_init_common(tfm, ZX_KIND_RFC4106, ZX_ALG_AES_GCM, 0, ZX_GCM_TAG_SIZE);
}

static int zx_authenc_sha256_init(struct crypto_aead *tfm)
{
	return zx_aead_init_common(tfm, ZX_KIND_AUTHENC, ZX_ALG_AES_CBC,
				   ZX_ALG_HMAC_SHA256, SHA256_DIGEST_SIZE);
}

static int zx_authenc_sha1_init(struct crypto_aead *tfm)
{
	return zx_aead_init_common(tfm, ZX_KIND_AUTHENC, ZX_ALG_AES_CBC,
				   ZX_ALG_HMAC_SHA1, SHA1_DIGEST_SIZE);
}

static void zx_aead_exit(struct crypto_aead *tfm)
{
	struct zx_aead_ctx *ctx = crypto_aead_ctx(tfm);

	crypto_free_aead(ctx->fallback);
	memzero_explicit(ctx, sizeof(*ctx));
}

static struct aead_alg zx_aead_algs[] = {
	{
		.base = {
			.cra_name = "gcm(aes)",
			.cra_driver_name = "gcm-aes-zx279133",
			.cra_priority = 300,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = 1,
			.cra_ctxsize = sizeof(struct zx_aead_ctx),
			.cra_module = THIS_MODULE,
		},
		.ivsize = ZX_GCM_IV_SIZE,
		.maxauthsize = ZX_GCM_TAG_SIZE,
		.setkey = zx_gcm_setkey,
		.setauthsize = zx_gcm_setauthsize,
		.encrypt = zx_aead_encrypt,
		.decrypt = zx_aead_decrypt,
		.init = zx_gcm_init,
		.exit = zx_aead_exit,
	},
	{
		.base = {
			.cra_name = "rfc4106(gcm(aes))",
			.cra_driver_name = "rfc4106-gcm-aes-zx279133",
			.cra_priority = 300,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = 1,
			.cra_ctxsize = sizeof(struct zx_aead_ctx),
			.cra_module = THIS_MODULE,
		},
		.ivsize = ZX_RFC4106_IV_SIZE,
		.maxauthsize = ZX_GCM_TAG_SIZE,
		.setkey = zx_gcm_setkey,
		.setauthsize = zx_gcm_setauthsize,
		.encrypt = zx_aead_encrypt,
		.decrypt = zx_aead_decrypt,
		.init = zx_rfc4106_init,
		.exit = zx_aead_exit,
	},
	{
		.base = {
			.cra_name = "authenc(hmac(sha256),cbc(aes))",
			.cra_driver_name = "authenc-hmac-sha256-cbc-aes-zx279133",
			.cra_priority = 4000,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = AES_BLOCK_SIZE,
			.cra_ctxsize = sizeof(struct zx_aead_ctx),
			.cra_module = THIS_MODULE,
		},
		.ivsize = AES_BLOCK_SIZE,
		.maxauthsize = SHA256_DIGEST_SIZE,
		.setkey = zx_authenc_setkey,
		.setauthsize = zx_authenc_setauthsize,
		.encrypt = zx_aead_encrypt,
		.decrypt = zx_aead_decrypt,
		.init = zx_authenc_sha256_init,
		.exit = zx_aead_exit,
	},
	{
		.base = {
			.cra_name = "authenc(hmac(sha1),cbc(aes))",
			.cra_driver_name = "authenc-hmac-sha1-cbc-aes-zx279133",
			.cra_priority = 4000,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = AES_BLOCK_SIZE,
			.cra_ctxsize = sizeof(struct zx_aead_ctx),
			.cra_module = THIS_MODULE,
		},
		.ivsize = AES_BLOCK_SIZE,
		.maxauthsize = SHA1_DIGEST_SIZE,
		.setkey = zx_authenc_setkey,
		.setauthsize = zx_authenc_setauthsize,
		.encrypt = zx_aead_encrypt,
		.decrypt = zx_aead_decrypt,
		.init = zx_authenc_sha1_init,
		.exit = zx_aead_exit,
	},
};

/* ---- AHASH callbacks: hmac(sha256) single-shot HW + streaming SW fallback ---- */

static int zx_hmac_setkey(struct crypto_ahash *tfm, const u8 *key, unsigned int keylen)
{
	struct zx_hmac_ctx *ctx = crypto_ahash_ctx(tfm);
	int ret;

	crypto_shash_clear_flags(ctx->fallback, CRYPTO_TFM_REQ_MASK);
	crypto_shash_set_flags(ctx->fallback,
			       crypto_ahash_get_flags(tfm) & CRYPTO_TFM_REQ_MASK);
	ret = crypto_shash_setkey(ctx->fallback, key, keylen);
	if (ret)
		return ret;

	if (keylen > 0 && keylen <= ZX_MAX_HMAC_KEY) {
		memcpy(ctx->key, key, keylen);
		ctx->keylen = keylen;
		ctx->key_hw_ok = true;
	} else {
		memzero_explicit(ctx->key, sizeof(ctx->key));
		ctx->keylen = 0;
		ctx->key_hw_ok = false;
	}
	return 0;
}

static int zx_hmac_init(struct ahash_request *req)
{
	struct zx_hmac_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct zx_hmac_reqctx *rctx = ahash_request_ctx(req);

	rctx->desc.tfm = ctx->fallback;
	return crypto_shash_init(&rctx->desc);
}

static int zx_hmac_update_sg(struct shash_desc *desc, struct scatterlist *sg, unsigned int nbytes)
{
	struct scatter_walk walk;
	unsigned int rem = nbytes;
	int ret = 0;

	if (!rem)
		return 0;
	scatterwalk_start(&walk, sg);
	while (rem) {
		unsigned int n = scatterwalk_next(&walk, rem);

		ret = crypto_shash_update(desc, walk.addr, n);
		scatterwalk_done_src(&walk, n);
		if (ret)
			break;
		rem -= n;
	}
	return ret;
}

static int zx_hmac_update(struct ahash_request *req)
{
	struct zx_hmac_reqctx *rctx = ahash_request_ctx(req);

	return zx_hmac_update_sg(&rctx->desc, req->src, req->nbytes);
}

static int zx_hmac_final(struct ahash_request *req)
{
	struct zx_hmac_reqctx *rctx = ahash_request_ctx(req);

	return crypto_shash_final(&rctx->desc, req->result);
}

static int zx_hmac_finup(struct ahash_request *req)
{
	int ret = zx_hmac_update(req);

	return ret ?: zx_hmac_final(req);
}

static int zx_hmac_digest(struct ahash_request *req)
{
	struct zx_hmac_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct zx_hmac_reqctx *rctx = ahash_request_ctx(req);
	unsigned int thresh = READ_ONCE(small_thresh);

	if (ctx->key_hw_ok &&
	    req->nbytes > 0 && req->nbytes <= ZX_MAX_DATA && req->nbytes >= thresh) {
		int ret;

		rctx->kind = ZX_KIND_HMAC;
		ret = zx_enqueue_hw_rcu(&req->base);
		if (ret != -ENODEV)
			return ret;
	}
	zx_stat_inc_fallback();
	return zx_hmac_init(req) ?: zx_hmac_finup(req);
}

static int zx_hmac_export(struct ahash_request *req, void *out)
{
	struct zx_hmac_reqctx *rctx = ahash_request_ctx(req);

	return crypto_shash_export(&rctx->desc, out);
}

static int zx_hmac_import(struct ahash_request *req, const void *in)
{
	struct zx_hmac_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct zx_hmac_reqctx *rctx = ahash_request_ctx(req);

	rctx->desc.tfm = ctx->fallback;
	return crypto_shash_import(&rctx->desc, in);
}

static int zx_hmac_cra_init(struct crypto_tfm *tfm)
{
	struct crypto_ahash *ahash = __crypto_ahash_cast(tfm);
	struct zx_hmac_ctx *ctx = crypto_tfm_ctx(tfm);

	ctx->fallback = crypto_alloc_shash("hmac(sha256)", 0, CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fallback))
		return PTR_ERR(ctx->fallback);
	if (crypto_shash_statesize(ctx->fallback) > ZX_HMAC_SHA256_STATESIZE) {
		crypto_free_shash(ctx->fallback);
		return -EINVAL;
	}
	crypto_ahash_set_reqsize(ahash, sizeof(struct zx_hmac_reqctx) +
					crypto_shash_descsize(ctx->fallback));
	return 0;
}

static void zx_hmac_cra_exit(struct crypto_tfm *tfm)
{
	struct zx_hmac_ctx *ctx = crypto_tfm_ctx(tfm);

	crypto_free_shash(ctx->fallback);
	memzero_explicit(ctx, sizeof(*ctx));
}

static struct ahash_alg zx_hmac_alg = {
	.init = zx_hmac_init,
	.update = zx_hmac_update,
	.final = zx_hmac_final,
	.finup = zx_hmac_finup,
	.digest = zx_hmac_digest,
	.export = zx_hmac_export,
	.import = zx_hmac_import,
	.setkey = zx_hmac_setkey,
	.halg = {
		.digestsize = SHA256_DIGEST_SIZE,
		.statesize = ZX_HMAC_SHA256_STATESIZE,
		.base = {
			.cra_name = "hmac(sha256)",
			.cra_driver_name = "hmac-sha256-zx279133",
			.cra_priority = 350,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = SHA256_BLOCK_SIZE,
			.cra_ctxsize = sizeof(struct zx_hmac_ctx),
			.cra_init = zx_hmac_cra_init,
			.cra_exit = zx_hmac_cra_exit,
			.cra_module = THIS_MODULE,
		},
	},
};

/* ---- debugfs stats ---- */

static int zx_stats_show(struct seq_file *s, void *unused)
{
	struct zx_ipsec_dev *zdev = s->private;

	seq_printf(s, "hw_enc:       %lld\n", atomic64_read(&zdev->stat_enc));
	seq_printf(s, "hw_dec:       %lld\n", atomic64_read(&zdev->stat_dec));
	seq_printf(s, "hw_gcm:       %lld\n", atomic64_read(&zdev->stat_gcm));
	seq_printf(s, "hw_authenc:   %lld\n", atomic64_read(&zdev->stat_authenc));
	seq_printf(s, "hw_hmac:      %lld\n", atomic64_read(&zdev->stat_hmac));
	seq_printf(s, "sw_fallback:  %lld\n", atomic64_read(&zdev->stat_fallback));
	seq_printf(s, "auth_fail:    %lld\n", atomic64_read(&zdev->stat_auth_fail));
	seq_printf(s, "irqs:         %lld\n", atomic64_read(&zdev->stat_irqs));
	seq_printf(s, "in_flight:    %u\n", zdev->in_flight);
	seq_printf(s, "max_inflight: %u\n", zdev->max_inflight);
	seq_printf(s, "failed:       %u\n", READ_ONCE(zdev->failed));
	seq_printf(s, "arena_dma:    %pad\n", &zdev->dma);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zx_stats);

/* ---- Platform driver probe / remove / shutdown ---- */

static void zx_ipsec_quiesce(struct zx_ipsec_dev *zdev, const char *reason,
			     bool free_irq_line)
{
	LIST_HEAD(fail_list);
	unsigned long flags;

	/* Stop new lookups via zx_gdev and wait for active RCU readers to exit. */
	RCU_INIT_POINTER(zx_gdev, NULL);
	synchronize_rcu();

	/* Block new HW submissions, IRQ re-enables, and work re-arming. */
	spin_lock_bh(&zdev->lock);
	WRITE_ONCE(zdev->stopping, true);
	spin_lock_irqsave(&zdev->irq_lock, flags);
	zdev->irq_masked = true;
	writel(0, zdev->qc + ZX_QC_PD_IRQ_EN);
	(void)readl(zdev->qc + ZX_QC_PD_IRQ_EN);
	spin_unlock_irqrestore(&zdev->irq_lock, flags);
	spin_unlock_bh(&zdev->lock);

	if (free_irq_line)
		free_irq(zdev->irq, zdev);
	else
		disable_irq(zdev->irq);

	cancel_work_sync(&zdev->done_work);
	cancel_delayed_work_sync(&zdev->wd_work);

	/*
	 * Give genuinely in-flight HW jobs a brief window to finish cleanly so
	 * the engine can reset cleanly, then fail any remaining in-flight or
	 * queued requests so no caller hangs forever.
	 */
	spin_lock_bh(&zdev->lock);
	if (!zdev->failed && !zdev->wd_timed_out && zdev->in_flight) {
		unsigned long deadline = jiffies + msecs_to_jiffies(50);

		while (zdev->in_flight && time_before(jiffies, deadline)) {
			unsigned int cnt = 0;

			zx_drain_dir_locked(zdev, false, zdev->wdone_reqs,
					    zdev->wdone_errs, &cnt, ZX_DONE_CAP,
					    &fail_list);
			zx_drain_dir_locked(zdev, true, zdev->wdone_reqs,
					    zdev->wdone_errs, &cnt, ZX_DONE_CAP,
					    &fail_list);
			if (cnt) {
				spin_unlock_bh(&zdev->lock);
				zx_fire_completions(zdev->wdone_reqs,
						    zdev->wdone_errs, cnt, NULL);
				spin_lock_bh(&zdev->lock);
			} else if (zdev->in_flight && !zdev->failed) {
				spin_unlock_bh(&zdev->lock);
				usleep_range(50, 100);
				spin_lock_bh(&zdev->lock);
			}
		}
	}
	if (zdev->in_flight) {
		zx_fail_engine_locked(zdev, reason, &fail_list);
	} else {
		struct crypto_async_request *areq;

		while ((areq = crypto_dequeue_request(&zdev->queue)) != NULL)
			list_add_tail(&areq->list, &fail_list);
	}
	spin_unlock_bh(&zdev->lock);

	zx_fire_completions(NULL, NULL, 0, &fail_list);
}

static bool zx_ipsec_clean_reset(struct zx_ipsec_dev *zdev)
{
	return !READ_ONCE(zdev->failed) && !zx_hw_queues_busy(zdev->qc) &&
	       !zx_reset_pulse(zdev->rst) && !readl(zdev->qc) &&
	       !readl(zdev->btll + ZX_BTLL_TOP_CTRL) &&
	       !readl(zdev->sec + ZX_SEC_CTRL);
}

static int zx_ipsec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct zx_ipsec_dev *zdev;
	struct resource *res;
	int ret;

	if (rcu_access_pointer(zx_gdev))
		return -EBUSY;

	zdev = devm_kzalloc(dev, sizeof(*zdev), GFP_KERNEL);
	if (!zdev)
		return -ENOMEM;
	zdev->dev = dev;
	spin_lock_init(&zdev->lock);
	spin_lock_init(&zdev->irq_lock);
	crypto_init_queue(&zdev->queue, ZX_QUEUE_BACKLOG);
	INIT_WORK(&zdev->done_work, zx_done_worker);
	INIT_DELAYED_WORK(&zdev->wd_work, zx_wd_worker);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < ZX_QC_OFFSET + SZ_1M)
		return dev_err_probe(dev, -EINVAL, "invalid IPsec MMIO resource\n");
	zdev->btll = devm_ioremap_resource(dev, res);
	if (IS_ERR(zdev->btll))
		return PTR_ERR(zdev->btll);
	zdev->sec = zdev->btll + ZX_SEC_OFFSET;
	zdev->qc = zdev->btll + ZX_QC_OFFSET;

	zdev->irq = platform_get_irq(pdev, 0);
	if (zdev->irq < 0)
		return zdev->irq;

	zdev->rst = devm_reset_control_get_exclusive(dev, "ipsec");
	if (IS_ERR(zdev->rst))
		return dev_err_probe(dev, PTR_ERR(zdev->rst), "cannot get IPsec reset\n");

	zdev->clocks[0].id = "wclk";
	zdev->clocks[1].id = "aclk";
	zdev->clocks[2].id = "sec_hclk";
	zdev->clocks[3].id = "sec_wclk";
	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(zdev->clocks), zdev->clocks);
	if (ret)
		return dev_err_probe(dev, ret, "cannot get IPsec clocks\n");
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(zdev->clocks), zdev->clocks);
	if (ret)
		return dev_err_probe(dev, ret, "cannot enable IPsec clocks\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_clk;

	zdev->arena = dma_alloc_coherent(dev, SZ_2M, &zdev->dma, GFP_KERNEL | GFP_DMA32);
	if (!zdev->arena) {
		ret = -ENOMEM;
		goto err_clk;
	}
	if (!IS_ALIGNED(zdev->dma, SZ_512K) || upper_32_bits(zdev->dma + SZ_2M - 1)) {
		ret = -ERANGE;
		goto err_dma;
	}
	zdev->dma_base = lower_32_bits(zdev->dma);

	ret = zx_reset_pulse(zdev->rst);
	if (ret) {
		dev_err(dev, "initial reset pulse failed (%d)\n", ret);
		goto err_dma;
	}

	ret = zx_hw_init(zdev);
	if (ret)
		goto err_reset;

	ret = zx_startup_selftest(zdev);
	if (ret) {
		dev_err(dev, "hardware AES-128-GCM self-test failed (%d)\n", ret);
		goto err_quarantine;
	}

	ret = request_irq(zdev->irq, zx_irq_handler, 0, "zx279133-ipsec", zdev);
	if (ret)
		goto err_reset;

	rcu_assign_pointer(zx_gdev, zdev);
	platform_set_drvdata(pdev, zdev);
	writel(0xf, zdev->qc + ZX_QC_PD_IRQ_EN);

	ret = crypto_register_skciphers(zx_sk_algs, ARRAY_SIZE(zx_sk_algs));
	if (ret)
		goto err_irq;
	zdev->registered_sk = true;

	ret = crypto_register_aeads(zx_aead_algs, ARRAY_SIZE(zx_aead_algs));
	if (ret)
		goto err_unreg_sk;
	zdev->registered_aead = true;

	ret = crypto_register_ahash(&zx_hmac_alg);
	if (ret)
		goto err_unreg_aead;
	zdev->registered_ahash = true;

	zdev->dbg_dir = debugfs_create_dir("zx279133-ipsec", NULL);
	debugfs_create_file("stats", 0444, zdev->dbg_dir, zdev, &zx_stats_fops);

	dev_info(dev, "ZX279133 IPsec crypto ready (32 slots, arena %pad, GCM/CBC/CTR/HMAC/Authenc)\n",
		 &zdev->dma);
	return 0;

err_unreg_aead:
	crypto_unregister_aeads(zx_aead_algs, ARRAY_SIZE(zx_aead_algs));
err_unreg_sk:
	crypto_unregister_skciphers(zx_sk_algs, ARRAY_SIZE(zx_sk_algs));
err_irq:
	zx_ipsec_quiesce(zdev, "probe rollback", true);
err_reset:
	if (!zx_ipsec_clean_reset(zdev))
		goto err_quarantine;
	memzero_explicit(zdev->arena, SZ_2M);
err_dma:
	dma_free_coherent(dev, SZ_2M, zdev->arena, zdev->dma);
err_clk:
	clk_bulk_disable_unprepare(ARRAY_SIZE(zdev->clocks), zdev->clocks);
	return ret;

err_quarantine:
	/* Selftest or rollback could not verify clean reset: quarantine arena & clocks. */
	dev_err(dev, "quarantining 2 MiB DMA arena after unverified engine reset\n");
	return ret;
}

static void zx_ipsec_remove(struct platform_device *pdev)
{
	struct zx_ipsec_dev *zdev = platform_get_drvdata(pdev);

	if (!zdev)
		return;
	debugfs_remove_recursive(zdev->dbg_dir);
	if (zdev->registered_ahash)
		crypto_unregister_ahash(&zx_hmac_alg);
	if (zdev->registered_aead)
		crypto_unregister_aeads(zx_aead_algs, ARRAY_SIZE(zx_aead_algs));
	if (zdev->registered_sk)
		crypto_unregister_skciphers(zx_sk_algs, ARRAY_SIZE(zx_sk_algs));

	zx_ipsec_quiesce(zdev, "driver remove", true);

	if (zx_ipsec_clean_reset(zdev)) {
		memzero_explicit(zdev->arena, SZ_2M);
		dma_free_coherent(zdev->dev, SZ_2M, zdev->arena, zdev->dma);
		clk_bulk_disable_unprepare(ARRAY_SIZE(zdev->clocks), zdev->clocks);
	} else {
		dev_err(zdev->dev, "cannot verify clean reset on remove; retaining DMA arena\n");
	}
}

static void zx_ipsec_shutdown(struct platform_device *pdev)
{
	struct zx_ipsec_dev *zdev = platform_get_drvdata(pdev);

	if (!zdev)
		return;
	zx_ipsec_quiesce(zdev, "system shutdown", false);
	if (!zx_hw_queues_busy(zdev->qc))
		(void)zx_reset_pulse(zdev->rst);
	else
		(void)reset_control_assert(zdev->rst);
}

static const struct of_device_id zx_ipsec_of_match[] = {
	{ .compatible = "zte,zx279133-ipsec" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx_ipsec_of_match);

static struct platform_driver zx_ipsec_driver = {
	.probe = zx_ipsec_probe,
	.remove = zx_ipsec_remove,
	.shutdown = zx_ipsec_shutdown,
	.driver = {
		.name = "zx279133-ipsec",
		.of_match_table = zx_ipsec_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(zx_ipsec_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ZX279133 multi-slot async hardware IPsec Crypto API driver");
