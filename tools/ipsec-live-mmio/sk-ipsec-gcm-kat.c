// SPDX-License-Identifier: GPL-2.0-only
/*
 * SK-D840N ZX279133 IPsec engine live KAT probe for Phase 1b:
 *   - AES-128-CBC (0x12) & AES-128-CTR (0x11)
 *   - AES-128-CCM (0x15) dual-buffer AEAD control (RFC 3610)
 *   - HMAC-SHA256 (0x44) (RFC 4231)
 *   - authenc(hmac(sha256), cbc(aes)) (0x12 + 0x44) enc/dec/tamper
 *   - AES-128-GCM mode 0x14 (3 IV layouts + dec + tamper + unaligned + empty AAD)
 *   - Mode 0x16 probe (exauth GMAC + fallback AEAD check)
 *
 * Read-only MMIO check by default; pass run=1 to execute hardware KATs.
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/reset.h>
#include <linux/sizes.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "zx279133-ipsec-kat-core.h"

#define ZX_TOPCRM_BASE		0x10e10000
#define ZX_TOPCRM_SEC_MUX	0x08
#define ZX_TOPCRM_GATE2		0x38
#define ZX_TOPCRM_BUS_DIV	0x5c
#define ZX_TOPCRM_RESET		0x60
#define ZX_IPSEC_GATES		(BIT(17) | BIT(19) | BIT(28) | BIT(29))
#define ZX_IPSEC_RESET_ID	13

#define ZX_BTLL_BASE		0x12000000
#define ZX_SEC_BASE		0x12400000
#define ZX_QC_BASE		0x12500000
#define ZX_BTLL_ERR_STATUS	0x20
#define ZX_BTLL_EUC1_ERR_STATUS	0x3020
#define ZX_BTLL_EUC2_ERR_STATUS	0x4020

/* Arena offsets inside the 2 MiB coherent DMA allocation */
#define ZX_AAD_OFF		0x1e0000
#define ZX_SRC_OFF		0x1f0000
#define ZX_DST_OFF		0x1f4000
#define ZX_BUF_SZ		0x1000

/* Mode opcodes decoded from np_133.ko (.data+0x2b800 & ipsec_khb_set) */
#define ZX_ALG_AES_CTR		0x11
#define ZX_ALG_AES_CBC		0x12
#define ZX_ALG_AES_GCM		0x14
#define ZX_ALG_AES_CCM		0x15
#define ZX_ALG_AES_GMAC		0x16
#define ZX_ALG_HMAC_SHA256	0x44

static bool run;
module_param(run, bool, 0400);
MODULE_PARM_DESC(run, "Execute hardware KATs (default false = read-only MMIO snapshot)");

static bool probe_0x16 = true;
module_param(probe_0x16, bool, 0400);
MODULE_PARM_DESC(probe_0x16, "Also probe mode 0x16 as exauth GMAC and fallback AEAD");

/* ---- Verified NIST / RFC test vectors ---- */

/* AES-128-CBC (NIST SP 800-38A F.2.1) */
static const u8 v_cbc_key[16] = {
	0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
	0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c,
};
static const u8 v_cbc_dec_key[16] = {
	0xd0, 0x14, 0xf9, 0xa8, 0xc9, 0xee, 0x25, 0x89,
	0xe1, 0x3f, 0x0c, 0xc8, 0xb6, 0x63, 0x0c, 0xa6,
};
static const u8 v_cbc_iv[16] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
};
static const u8 v_cbc_pt[32] = {
	0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
	0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
	0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c,
	0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
};
static const u8 v_cbc_ct[32] = {
	0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46,
	0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d,
	0x50, 0x86, 0xcb, 0x9b, 0x50, 0x72, 0x19, 0xee,
	0x95, 0xdb, 0x11, 0x3a, 0x91, 0x76, 0x78, 0xb2,
};

/* AES-128-CTR (NIST SP 800-38A F.5.1, unaligned 31B) */
static const u8 v_ctr_iv[16] = {
	0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
	0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff,
};
static const u8 v_ctr_pt[31] = {
	0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
	0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
	0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c,
	0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e,
};
static const u8 v_ctr_ct[31] = {
	0x87, 0x4d, 0x61, 0x91, 0xb6, 0x20, 0xe3, 0x26,
	0x1b, 0xef, 0x68, 0x64, 0x99, 0x0d, 0xb6, 0xce,
	0x98, 0x06, 0xf6, 0x6b, 0x79, 0x70, 0xfd, 0xff,
	0x86, 0x17, 0x18, 0x7b, 0xb9, 0xff, 0xfd,
};

/* AES-128-CCM (RFC 3610 Packet Vector #1) */
static const u8 v_ccm_key[16] = {
	0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
	0xc8, 0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf,
};
static const u8 v_ccm_b0[16] = {
	0x59, 0x00, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00,
	0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0x00, 0x17,
};
static const u8 v_ccm_aad_fmt[16] = {
	0x00, 0x08, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
	0x06, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const u8 v_ccm_pt[23] = {
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
	0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
	0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e,
};
static const u8 v_ccm_ct_tag[31] = {
	0x58, 0x8c, 0x97, 0x9a, 0x61, 0xc6, 0x63, 0xd2,
	0xf0, 0x66, 0xd0, 0xc2, 0xc0, 0xf9, 0x89, 0x80,
	0x6d, 0x5f, 0x6b, 0x61, 0xda, 0xc3, 0x84,
	0x17, 0xe8, 0xd1, 0x2c, 0xfd, 0xf9, 0x26, 0xe0,
};

/* AES-128-GCM vectors */
static const u8 v_gcm_key[16] = {
	0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c,
	0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08,
};
/* GHASH subkey H = AES_K(0^128) in case hardware expects K||H in ZX_KEY */
static const u8 v_gcm_h[16] = {
	0xb8, 0x3b, 0x53, 0x37, 0x08, 0xbf, 0x53, 0x5d,
	0x0a, 0xa6, 0xe5, 0x29, 0x80, 0xd5, 0x3b, 0x78,
};
static const u8 v_gcm_iv[12] = {
	0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce, 0xdb, 0xad,
	0xde, 0xca, 0xf8, 0x88,
};
static const u8 v_g0_aad[16] = {
	0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
	0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
};
static const u8 v_g0_pt[16] = {
	0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
	0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
};
static const u8 v_g0_ct_tag[32] = {
	0x42, 0x83, 0x1e, 0xc2, 0x21, 0x77, 0x74, 0x24,
	0x4b, 0x72, 0x21, 0xb7, 0x84, 0xd0, 0xd4, 0x9c,
	0x80, 0x3a, 0x17, 0x70, 0x9e, 0x28, 0x1b, 0xcb,
	0xd7, 0xe9, 0x20, 0xf1, 0x3c, 0xf4, 0x15, 0x05,
};
static const u8 v_g1_aad[20] = {
	0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
	0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
	0xab, 0xad, 0xda, 0xd2,
};
static const u8 v_g1_pt[13] = {
	0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5,
	0xa5, 0x59, 0x09, 0xc5, 0xaf,
};
static const u8 v_g1_ct_tag[29] = {
	0x42, 0x83, 0x1e, 0xc2, 0x21, 0x77, 0x74, 0x24,
	0x4b, 0x72, 0x21, 0xb7, 0x84,
	0x99, 0xf5, 0x78, 0xc4, 0x33, 0x8b, 0x89, 0x90,
	0x31, 0x09, 0xb7, 0xd7, 0xf7, 0x15, 0x7d, 0x43,
};
static const u8 v_g2_ct_tag[32] = {
	0x42, 0x83, 0x1e, 0xc2, 0x21, 0x77, 0x74, 0x24,
	0x4b, 0x72, 0x21, 0xb7, 0x84, 0xd0, 0xd4, 0x9c,
	0x57, 0x92, 0x6d, 0xde, 0x92, 0xa5, 0xc0, 0x1e,
	0xe8, 0x54, 0xdc, 0x9b, 0x33, 0xeb, 0xc8, 0x56,
};
static const u8 v_gmac_tag[16] = {
	0x34, 0x64, 0x34, 0xfd, 0x51, 0xd5, 0xcd, 0x0c,
	0x58, 0x87, 0xec, 0x63, 0xe3, 0x9b, 0x90, 0x7a,
};

/* HMAC-SHA256 (RFC 4231 Test Case 2) */
static const u8 v_hm_key[4] = { 0x4a, 0x65, 0x66, 0x65 };
static const u8 v_hm_data[28] = {
	0x77, 0x68, 0x61, 0x74, 0x20, 0x64, 0x6f, 0x20,
	0x79, 0x61, 0x20, 0x77, 0x61, 0x6e, 0x74, 0x20,
	0x66, 0x6f, 0x72, 0x20, 0x6e, 0x6f, 0x74, 0x68,
	0x69, 0x6e, 0x67, 0x3f,
};
static const u8 v_hm_mac[32] = {
	0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e,
	0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
	0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83,
	0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43,
};

/* authenc(hmac(sha256), cbc(aes)): 16B assoc + 16B IV + 32B PT -> 32B CT + 32B MAC */
static const u8 v_ae_assoc[16] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
};
static const u8 v_ae_authkey[20] = {
	0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
	0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
	0x0b, 0x0b, 0x0b, 0x0b,
};
static const u8 v_ae_mac[32] = {
	0xc1, 0xa4, 0x78, 0xf4, 0x86, 0x14, 0xb8, 0x05,
	0x92, 0x36, 0x0a, 0xb2, 0x09, 0x62, 0x79, 0x69,
	0x76, 0x27, 0x6c, 0x96, 0x6f, 0x82, 0xe1, 0xfc,
	0xb8, 0xf2, 0x81, 0xd9, 0xbf, 0xf8, 0x65, 0x9a,
};

/* ---- Reset provider bridge (same safe pattern as sk-ipsec-live-mmio.c) ---- */

struct sk_gcm_reset_ref {
	struct fwnode_handle consumer;
	struct fwnode_handle *provider;
};

static int sk_gcm_reset_ref(const struct fwnode_handle *node, const char *prop,
			    const char *nargs_prop, unsigned int nargs,
			    unsigned int index, struct fwnode_reference_args *args)
{
	const struct sk_gcm_reset_ref *ref =
		container_of(node, struct sk_gcm_reset_ref, consumer);

	if (strcmp(prop, "resets") || index)
		return -ENOENT;
	args->fwnode = fwnode_handle_get(ref->provider);
	args->nargs = 1;
	args->args[0] = ZX_IPSEC_RESET_ID;
	return 0;
}

static const struct fwnode_operations sk_gcm_reset_ops = {
	.get_reference_args = sk_gcm_reset_ref,
};

static int sk_gcm_reset_pulse(struct reset_control *rst)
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
	return asserted == 1 && !released ? 0 : -EIO;
}

/* ---- Hardware submission engine ---- */

struct sk_gcm_ctx {
	void __iomem *btll;
	void __iomem *sec;
	void __iomem *qc;
	u8 *arena;
	u32 dma_base;
	bool fatal;
	bool submitted;
};

static void sk_clear_slot(struct sk_gcm_ctx *c)
{
	memset(c->arena + ZX_PD, 0, ZX_DESC_SIZE * 2);
	memset(c->arena + ZX_KEY, 0, 320);
	memset(c->arena + ZX_DYN, 0, 64);
	memset(c->arena + ZX_AAD_OFF, 0, ZX_BUF_SZ);
	memset(c->arena + ZX_SRC_OFF, 0, ZX_BUF_SZ);
	memset(c->arena + ZX_DST_OFF, 0, ZX_BUF_SZ);
}

static void sk_khb_init_defaults(u8 khb[ZX_DESC_SIZE], u32 base)
{
	unsigned int off;

	memset(khb, 0, ZX_DESC_SIZE);
	for (off = 0x18; off <= 0x2c; off += 4)
		put_unaligned_be16(0xffff, khb + off);
	put_unaligned_be32(base + ZX_KEY, khb + 0x30);
	put_unaligned_be32(base + ZX_DYN, khb + 0x34);
	put_unaligned_be32(base + ZX_DST_OFF, khb + 0x38);
}

/*
 * Submit one PD/KHB already written to arena+ZX_PD / arena+ZX_KHB and poll
 * for completion (20 ms timeout). Sets c->fatal = true on any ambiguous DMA
 * or queue state so caller quarantines the arena.
 */
static int sk_submit_and_wait(struct sk_gcm_ctx *c, const char *label,
			      bool decrypt, u16 *pd_err)
{
	const struct zx_queue *q = decrypt ? &zx_dec : &zx_enc;
	u8 *pd = c->arena + ZX_PD;
	u32 count, completed;
	int ret;

	if (c->fatal)
		return -ECANCELED;
	if (zx_queues_busy(c->qc)) {
		pr_err("sk-ipsec-gcm-kat: [%s] queues busy before submit\n", label);
		c->fatal = true;
		return -EBUSY;
	}

	memset(pd, 0, ZX_DESC_SIZE);
	put_unaligned_be32(c->dma_base + ZX_KHB, pd + 0x24);
	put_unaligned_be16(decrypt ? 1 : 0, pd + 0x38);
	dma_wmb();

	c->submitted = true;
	writel(1, c->qc + q->request_credit);
	writel(c->dma_base + ZX_PD, c->qc + q->submit);

	ret = readl_poll_timeout(c->qc + q->count, count, count, 10, 20000);
	if (ret) {
		pr_err("sk-ipsec-gcm-kat: [%s] TIMEOUT in=%#x out=%#x btll=%#x euc1=%#x euc2=%#x\n",
		       label, readl(c->qc + q->input_count), count,
		       readl(c->btll + ZX_BTLL_ERR_STATUS),
		       readl(c->btll + ZX_BTLL_EUC1_ERR_STATUS),
		       readl(c->btll + ZX_BTLL_EUC2_ERR_STATUS));
		c->fatal = true;
		return ret;
	}
	if (count != 1) {
		pr_err("sk-ipsec-gcm-kat: [%s] unexpected completion count %#x\n", label, count);
		c->fatal = true;
		return -EIO;
	}
	completed = readl(c->qc + q->complete);
	if (completed != c->dma_base + ZX_PD) {
		pr_err("sk-ipsec-gcm-kat: [%s] unexpected completion addr %#x\n", label, completed);
		c->fatal = true;
		return -EIO;
	}

	dma_rmb();
	*pd_err = get_unaligned_be16(pd + ZX_PD_STATUS);
	writel(1, c->qc + q->completion_credit);
	if (zx_queues_busy(c->qc)) {
		pr_err("sk-ipsec-gcm-kat: [%s] queues still busy after drain\n", label);
		c->fatal = true;
		return -EBUSY;
	}
	return 0;
}

/* ---- Individual test runners ---- */

static void test_cbc_ctr(struct sk_gcm_ctx *c)
{
	u8 *khb = c->arena + ZX_KHB;
	u16 err = 0;

	/* T1a: AES-128-CBC encrypt */
	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x40;
	khb[1] = ZX_ALG_AES_CBC;
	khb[4] = 0x01;
	khb[5] = sizeof(v_cbc_key);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
	put_unaligned_be32(0xffffffff, khb + 0x0c);
	put_unaligned_be16(sizeof(v_cbc_pt), khb + 0x10);
	put_unaligned_be16(sizeof(v_cbc_pt), khb + 0x16);
	memcpy(c->arena + ZX_KEY, v_cbc_key, sizeof(v_cbc_key));
	memcpy(c->arena + ZX_DYN, v_cbc_iv, sizeof(v_cbc_iv));
	memcpy(c->arena + ZX_SRC_OFF, v_cbc_pt, sizeof(v_cbc_pt));
	if (!sk_submit_and_wait(c, "CBC-enc", false, &err)) {
		bool ok = (err == 0xffff) && !memcmp(c->arena + ZX_DST_OFF, v_cbc_ct, sizeof(v_cbc_ct));

		pr_info("sk-ipsec-gcm-kat: T1a CBC-enc %s (PD+1e=%#06x)\n", ok ? "PASS" : "FAIL", err);
		if (!ok)
			pr_info("sk-ipsec-gcm-kat:   got=%*phN\n", (int)sizeof(v_cbc_ct), c->arena + ZX_DST_OFF);
	}

	/* T1b: AES-128-CBC decrypt (last round key) */
	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x41;
	khb[1] = ZX_ALG_AES_CBC;
	khb[4] = 0x01;
	khb[5] = sizeof(v_cbc_dec_key);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
	put_unaligned_be32(0xffffffff, khb + 0x0c);
	put_unaligned_be16(sizeof(v_cbc_ct), khb + 0x10);
	put_unaligned_be16(sizeof(v_cbc_ct), khb + 0x16);
	memcpy(c->arena + ZX_KEY, v_cbc_dec_key, sizeof(v_cbc_dec_key));
	memcpy(c->arena + ZX_DYN, v_cbc_iv, sizeof(v_cbc_iv));
	memcpy(c->arena + ZX_SRC_OFF, v_cbc_ct, sizeof(v_cbc_ct));
	if (!sk_submit_and_wait(c, "CBC-dec", true, &err)) {
		bool ok = (err == 0xffff) && !memcmp(c->arena + ZX_DST_OFF, v_cbc_pt, sizeof(v_cbc_pt));

		pr_info("sk-ipsec-gcm-kat: T1b CBC-dec %s (PD+1e=%#06x)\n", ok ? "PASS" : "FAIL", err);
		if (!ok)
			pr_info("sk-ipsec-gcm-kat:   got=%*phN\n", (int)sizeof(v_cbc_pt), c->arena + ZX_DST_OFF);
	}

	/* T2a: AES-128-CTR encrypt (31B unaligned) */
	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x40;
	khb[1] = ZX_ALG_AES_CTR;
	khb[4] = 0x01;
	khb[5] = sizeof(v_cbc_key);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
	put_unaligned_be32(0xffffffff, khb + 0x0c);
	put_unaligned_be16(sizeof(v_ctr_pt), khb + 0x10);
	put_unaligned_be16(sizeof(v_ctr_pt), khb + 0x16);
	memcpy(c->arena + ZX_KEY, v_cbc_key, sizeof(v_cbc_key));
	memcpy(c->arena + ZX_DYN, v_ctr_iv, sizeof(v_ctr_iv));
	memcpy(c->arena + ZX_SRC_OFF, v_ctr_pt, sizeof(v_ctr_pt));
	if (!sk_submit_and_wait(c, "CTR-enc", false, &err)) {
		bool ok = (err == 0xffff) && !memcmp(c->arena + ZX_DST_OFF, v_ctr_ct, sizeof(v_ctr_ct));

		pr_info("sk-ipsec-gcm-kat: T2a CTR-enc(31B) %s (PD+1e=%#06x)\n", ok ? "PASS" : "FAIL", err);
		if (!ok)
			pr_info("sk-ipsec-gcm-kat:   got=%*phN\n", (int)sizeof(v_ctr_ct), c->arena + ZX_DST_OFF);
	}

	/* T2b: AES-128-CTR decrypt (forward key!) */
	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x41;
	khb[1] = ZX_ALG_AES_CTR;
	khb[4] = 0x01;
	khb[5] = sizeof(v_cbc_key);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
	put_unaligned_be32(0xffffffff, khb + 0x0c);
	put_unaligned_be16(sizeof(v_ctr_ct), khb + 0x10);
	put_unaligned_be16(sizeof(v_ctr_ct), khb + 0x16);
	memcpy(c->arena + ZX_KEY, v_cbc_key, sizeof(v_cbc_key));
	memcpy(c->arena + ZX_DYN, v_ctr_iv, sizeof(v_ctr_iv));
	memcpy(c->arena + ZX_SRC_OFF, v_ctr_ct, sizeof(v_ctr_ct));
	if (!sk_submit_and_wait(c, "CTR-dec", true, &err)) {
		bool ok = (err == 0xffff) && !memcmp(c->arena + ZX_DST_OFF, v_ctr_pt, sizeof(v_ctr_pt));

		pr_info("sk-ipsec-gcm-kat: T2b CTR-dec(31B) %s (PD+1e=%#06x)\n", ok ? "PASS" : "FAIL", err);
		if (!ok)
			pr_info("sk-ipsec-gcm-kat:   got=%*phN\n", (int)sizeof(v_ctr_pt), c->arena + ZX_DST_OFF);
	}
}

/* Dual-buffer AEAD helper matching ipsec_khb_set {0x14, 0x15, 0x16} */
static int run_dual_aead(struct sk_gcm_ctx *c, const char *label,
			 u8 alg, bool decrypt,
			 const u8 *key, u8 keylen,
			 const u8 *dyn, u8 dynlen,
			 const u8 *aad, u16 aadlen,
			 const u8 *in, u16 inlen,
			 u16 taglen, u16 *pd_err)
{
	u8 *khb = c->arena + ZX_KHB;
	u16 cryptlen, icv_off;

	if (decrypt && inlen < taglen)
		return -EINVAL;
	cryptlen = decrypt ? (inlen - taglen) : inlen;
	icv_off = decrypt ? (aadlen + cryptlen) : cryptlen;

	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x40 | (decrypt ? 1 : 0);
	khb[1] = alg;
	khb[4] = 0x01;
	khb[5] = keylen;
	put_unaligned_be32(c->dma_base + ZX_AAD_OFF, khb + 0x08);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x0c);
	put_unaligned_be16(aadlen, khb + 0x10);
	put_unaligned_be16(inlen, khb + 0x12);
	put_unaligned_be16(aadlen, khb + 0x14);
	put_unaligned_be16(cryptlen, khb + 0x16);
	put_unaligned_be16(0, khb + 0x18);
	put_unaligned_be16(aadlen, khb + 0x1a);
	put_unaligned_be16(icv_off, khb + 0x28);
	put_unaligned_be16(taglen, khb + 0x2a);

	memcpy(c->arena + ZX_KEY, key, keylen);
	if (dyn && dynlen)
		memcpy(c->arena + ZX_DYN, dyn, dynlen);
	if (aad && aadlen)
		memcpy(c->arena + ZX_AAD_OFF, aad, aadlen);
	if (in && inlen)
		memcpy(c->arena + ZX_SRC_OFF, in, inlen);

	return sk_submit_and_wait(c, label, decrypt, pd_err);
}

static void test_ccm_control(struct sk_gcm_ctx *c)
{
	u8 tampered[sizeof(v_ccm_ct_tag)];
	u16 err = 0;

	/* T3a: CCM encrypt (known-good dual-buffer control) */
	if (!run_dual_aead(c, "CCM-enc", ZX_ALG_AES_CCM, false,
			   v_ccm_key, sizeof(v_ccm_key),
			   v_ccm_b0, sizeof(v_ccm_b0),
			   v_ccm_aad_fmt, sizeof(v_ccm_aad_fmt),
			   v_ccm_pt, sizeof(v_ccm_pt), 8, &err)) {
		bool ok = (err == 0xffff) &&
			  !memcmp(c->arena + ZX_DST_OFF, v_ccm_ct_tag, sizeof(v_ccm_ct_tag));

		pr_info("sk-ipsec-gcm-kat: T3a CCM-enc(0x15) %s (PD+1e=%#06x)\n",
			ok ? "PASS" : "FAIL", err);
		if (!ok)
			pr_info("sk-ipsec-gcm-kat:   dst[0..39]=%*phN\n",
				40, c->arena + ZX_DST_OFF);
	}

	/* T3b: CCM decrypt (valid Tag) */
	if (!run_dual_aead(c, "CCM-dec", ZX_ALG_AES_CCM, true,
			   v_ccm_key, sizeof(v_ccm_key),
			   v_ccm_b0, sizeof(v_ccm_b0),
			   v_ccm_aad_fmt, sizeof(v_ccm_aad_fmt),
			   v_ccm_ct_tag, sizeof(v_ccm_ct_tag), 8, &err)) {
		bool pt_ok = !memcmp(c->arena + ZX_DST_OFF, v_ccm_pt, sizeof(v_ccm_pt));

		pr_info("sk-ipsec-gcm-kat: T3b CCM-dec(0x15) %s (PD+1e=%#06x tag_out=%*phN)\n",
			(err == 0xffff && pt_ok) ? "PASS" : "FAIL", err,
			8, c->arena + ZX_DST_OFF + sizeof(v_ccm_pt));
	}

	/* T3c: CCM decrypt (1-bit tampered Tag) */
	memcpy(tampered, v_ccm_ct_tag, sizeof(tampered));
	tampered[sizeof(tampered) - 1] ^= 0x01;
	if (!run_dual_aead(c, "CCM-dec-tamper", ZX_ALG_AES_CCM, true,
			   v_ccm_key, sizeof(v_ccm_key),
			   v_ccm_b0, sizeof(v_ccm_b0),
			   v_ccm_aad_fmt, sizeof(v_ccm_aad_fmt),
			   tampered, sizeof(tampered), 8, &err)) {
		pr_info("sk-ipsec-gcm-kat: T3c CCM-dec-tamper PD+1e=%#06x tag_out=%*phN\n",
			err, 8, c->arena + ZX_DST_OFF + sizeof(v_ccm_pt));
	}
}

static void test_hmac_sha256(struct sk_gcm_ctx *c)
{
	u8 *khb = c->arena + ZX_KHB;
	u16 err = 0;

	/* T4: HMAC-SHA256 (0x44) */
	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x80;
	khb[2] = ZX_ALG_HMAC_SHA256;
	khb[4] = 0x01;
	khb[6] = sizeof(v_hm_key);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
	put_unaligned_be32(0xffffffff, khb + 0x0c);
	put_unaligned_be16(sizeof(v_hm_data), khb + 0x10);
	put_unaligned_be16(sizeof(v_hm_data), khb + 0x16);
	put_unaligned_be16(0, khb + 0x28);
	put_unaligned_be16(sizeof(v_hm_mac), khb + 0x2a);
	memcpy(c->arena + ZX_KEY, v_hm_key, sizeof(v_hm_key));
	memcpy(c->arena + ZX_SRC_OFF, v_hm_data, sizeof(v_hm_data));

	if (!sk_submit_and_wait(c, "HMAC-SHA256", false, &err)) {
		bool ok = (err == 0xffff) &&
			  !memcmp(c->arena + ZX_DST_OFF, v_hm_mac, sizeof(v_hm_mac));

		pr_info("sk-ipsec-gcm-kat: T4 HMAC-SHA256(0x44) %s (PD+1e=%#06x)\n",
			ok ? "PASS" : "FAIL", err);
		if (!ok)
			pr_info("sk-ipsec-gcm-kat:   got=%*phN\n",
				(int)sizeof(v_hm_mac), c->arena + ZX_DST_OFF);
	}
}

static void test_authenc_cbc_sha256(struct sk_gcm_ctx *c)
{
	u8 *khb = c->arena + ZX_KHB;
	u8 in_pkt[16 + 16 + 32 + 32];
	u16 err = 0;

	/* T5a: authenc(hmac(sha256), cbc(aes)) encrypt */
	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x60;
	khb[1] = ZX_ALG_AES_CBC;
	khb[2] = ZX_ALG_HMAC_SHA256;
	khb[4] = 0x00; /* frag_flag = 0 in combined cipher+auth mode */
	khb[5] = sizeof(v_cbc_key);
	khb[6] = sizeof(v_ae_authkey);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
	put_unaligned_be32(0xffffffff, khb + 0x0c);
	put_unaligned_be16(64, khb + 0x10); /* assoc(16) + iv(16) + pt(32) */
	put_unaligned_be16(32, khb + 0x14); /* srcdataoffset = assoc + iv */
	put_unaligned_be16(32, khb + 0x16); /* srcdatalen = pt */
	put_unaligned_be16(0, khb + 0x18);  /* authheadoffset = 0 */
	put_unaligned_be16(32, khb + 0x1a); /* authheadlen = assoc + iv */
	put_unaligned_be16(64, khb + 0x28); /* authicvoffset = 64 */
	put_unaligned_be16(32, khb + 0x2a); /* authicvlen = 32 */
	put_unaligned_be16(32, khb + 0x3c); /* dstdataoffset = srcdataoffset */

	memcpy(c->arena + ZX_KEY, v_cbc_key, sizeof(v_cbc_key));
	memcpy(c->arena + ZX_KEY + sizeof(v_cbc_key), v_ae_authkey, sizeof(v_ae_authkey));
	memcpy(c->arena + ZX_DYN, v_cbc_iv, sizeof(v_cbc_iv));

	memcpy(in_pkt, v_ae_assoc, 16);
	memcpy(in_pkt + 16, v_cbc_iv, 16);
	memcpy(in_pkt + 32, v_cbc_pt, 32);
	memcpy(c->arena + ZX_SRC_OFF, in_pkt, 64);

	if (!sk_submit_and_wait(c, "authenc-enc", false, &err)) {
		bool ct_ok = !memcmp(c->arena + ZX_DST_OFF + 32, v_cbc_ct, 32);
		bool mac_ok = !memcmp(c->arena + ZX_DST_OFF + 64, v_ae_mac, 32);

		pr_info("sk-ipsec-gcm-kat: T5a authenc(sha256,cbc) enc %s (PD+1e=%#06x ct=%d mac=%d)\n",
			(err == 0xffff && ct_ok && mac_ok) ? "PASS" : "FAIL", err, ct_ok, mac_ok);
		if (!ct_ok || !mac_ok) {
			pr_info("sk-ipsec-gcm-kat:   dst+32(ct)=%*phN\n", 32, c->arena + ZX_DST_OFF + 32);
			pr_info("sk-ipsec-gcm-kat:   dst+64(mac)=%*phN\n", 32, c->arena + ZX_DST_OFF + 64);
		}
	}

	/* T5b: authenc decrypt (valid MAC) */
	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x91;
	khb[1] = ZX_ALG_AES_CBC;
	khb[2] = ZX_ALG_HMAC_SHA256;
	khb[4] = 0x00;
	khb[5] = sizeof(v_cbc_dec_key);
	khb[6] = sizeof(v_ae_authkey);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
	put_unaligned_be32(0xffffffff, khb + 0x0c);
	put_unaligned_be16(96, khb + 0x10); /* assoc(16)+iv(16)+ct(32)+mac(32) */
	put_unaligned_be16(32, khb + 0x14);
	put_unaligned_be16(32, khb + 0x16);
	put_unaligned_be16(0, khb + 0x18);
	put_unaligned_be16(32, khb + 0x1a);
	put_unaligned_be16(64, khb + 0x28);
	put_unaligned_be16(32, khb + 0x2a);
	put_unaligned_be16(32, khb + 0x3c);

	memcpy(c->arena + ZX_KEY, v_cbc_dec_key, sizeof(v_cbc_dec_key));
	memcpy(c->arena + ZX_KEY + sizeof(v_cbc_dec_key), v_ae_authkey, sizeof(v_ae_authkey));
	memcpy(c->arena + ZX_DYN, v_cbc_iv, sizeof(v_cbc_iv));

	memcpy(in_pkt, v_ae_assoc, 16);
	memcpy(in_pkt + 16, v_cbc_iv, 16);
	memcpy(in_pkt + 32, v_cbc_ct, 32);
	memcpy(in_pkt + 64, v_ae_mac, 32);
	memcpy(c->arena + ZX_SRC_OFF, in_pkt, 96);

	if (!sk_submit_and_wait(c, "authenc-dec", true, &err)) {
		bool pt_ok = !memcmp(c->arena + ZX_DST_OFF + 32, v_cbc_pt, 32);

		pr_info("sk-ipsec-gcm-kat: T5b authenc(sha256,cbc) dec %s (PD+1e=%#06x pt=%d)\n",
			(err == 0xffff && pt_ok) ? "PASS" : "FAIL", err, pt_ok);
		if (!pt_ok)
			pr_info("sk-ipsec-gcm-kat:   dst+32(pt)=%*phN\n", 32, c->arena + ZX_DST_OFF + 32);
	}

	/* T5c: authenc decrypt (1-bit tampered MAC -> expect PD+1e == 0x1102 or 0x2102) */
	sk_clear_slot(c);
	sk_khb_init_defaults(khb, c->dma_base);
	khb[0] = 0x91;
	khb[1] = ZX_ALG_AES_CBC;
	khb[2] = ZX_ALG_HMAC_SHA256;
	khb[4] = 0x00;
	khb[5] = sizeof(v_cbc_dec_key);
	khb[6] = sizeof(v_ae_authkey);
	put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
	put_unaligned_be32(0xffffffff, khb + 0x0c);
	put_unaligned_be16(96, khb + 0x10);
	put_unaligned_be16(32, khb + 0x14);
	put_unaligned_be16(32, khb + 0x16);
	put_unaligned_be16(0, khb + 0x18);
	put_unaligned_be16(32, khb + 0x1a);
	put_unaligned_be16(64, khb + 0x28);
	put_unaligned_be16(32, khb + 0x2a);
	put_unaligned_be16(32, khb + 0x3c);

	memcpy(c->arena + ZX_KEY, v_cbc_dec_key, sizeof(v_cbc_dec_key));
	memcpy(c->arena + ZX_KEY + sizeof(v_cbc_dec_key), v_ae_authkey, sizeof(v_ae_authkey));
	memcpy(c->arena + ZX_DYN, v_cbc_iv, sizeof(v_cbc_iv));

	in_pkt[95] ^= 0x01;
	memcpy(c->arena + ZX_SRC_OFF, in_pkt, 96);

	if (!sk_submit_and_wait(c, "authenc-dec-tamper", true, &err)) {
		bool rejected = (((err - 0x1102) & 0xefff) == 0);

		pr_info("sk-ipsec-gcm-kat: T5c authenc-dec-tamper %s (PD+1e=%#06x)\n",
			rejected ? "PASS(rejected)" : "CHECK", err);
	}
}

static void build_gcm_iv(u8 out[16], u32 tail_be)
{
	memcpy(out, v_gcm_iv, 12);
	put_unaligned_be32(tail_be, out + 12);
}

static void test_gcm_matrix(struct sk_gcm_ctx *c, u8 alg, const char *alg_name)
{
	static const struct {
		const char *name;
		u32 tail_be;
	} iv_modes[] = {
		{ "iv12+00000000", 0x00000000 },
		{ "iv12+00000001(J0)", 0x00000001 },
		{ "iv12+00000002(J0+1)", 0x00000002 },
	};
	u8 iv16[16], win_iv[16], tampered[sizeof(v_g0_ct_tag)];
	bool won = false;
	unsigned int i;
	u16 err = 0;

	/* T6a: G0 encrypt across 3 IV layouts */
	for (i = 0; i < ARRAY_SIZE(iv_modes) && !c->fatal; i++) {
		char lbl[48];

		build_gcm_iv(iv16, iv_modes[i].tail_be);
		snprintf(lbl, sizeof(lbl), "%s-G0-enc-%s", alg_name, iv_modes[i].name);
		if (run_dual_aead(c, lbl, alg, false,
				  v_gcm_key, sizeof(v_gcm_key),
				  iv16, sizeof(iv16),
				  v_g0_aad, sizeof(v_g0_aad),
				  v_g0_pt, sizeof(v_g0_pt), 16, &err))
			return;
		{
			bool ct_ok = !memcmp(c->arena + ZX_DST_OFF, v_g0_ct_tag, 16);
			bool tag_ok = !memcmp(c->arena + ZX_DST_OFF + 16, v_g0_ct_tag + 16, 16);

			pr_info("sk-ipsec-gcm-kat: T6a %s %s (PD+1e=%#06x ct=%d tag=%d)\n",
				lbl, (err == 0xffff && ct_ok && tag_ok) ? "PASS" : "MISMATCH",
				err, ct_ok, tag_ok);
			if (!ct_ok || !tag_ok) {
				pr_info("sk-ipsec-gcm-kat:   dst[0..47]=%*phN\n", 48, c->arena + ZX_DST_OFF);
				pr_info("sk-ipsec-gcm-kat:   dyn[0..31]=%*phN\n", 32, c->arena + ZX_DYN);
			} else if (!won) {
				memcpy(win_iv, iv16, sizeof(win_iv));
				won = true;
			}
		}
	}

	if (!won && !c->fatal) {
		/* Extra probe 1: K||H in ZX_KEY (keep cipkeylen=16) with J0 */
		u8 *khb = c->arena + ZX_KHB;

		build_gcm_iv(iv16, 0x00000001);
		sk_clear_slot(c);
		sk_khb_init_defaults(khb, c->dma_base);
		khb[0] = 0x40;
		khb[1] = alg;
		khb[4] = 0x01;
		khb[5] = sizeof(v_gcm_key);
		put_unaligned_be32(c->dma_base + ZX_AAD_OFF, khb + 0x08);
		put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x0c);
		put_unaligned_be16(sizeof(v_g0_aad), khb + 0x10);
		put_unaligned_be16(sizeof(v_g0_pt), khb + 0x12);
		put_unaligned_be16(sizeof(v_g0_aad), khb + 0x14);
		put_unaligned_be16(sizeof(v_g0_pt), khb + 0x16);
		put_unaligned_be16(0, khb + 0x18);
		put_unaligned_be16(sizeof(v_g0_aad), khb + 0x1a);
		put_unaligned_be16(sizeof(v_g0_pt), khb + 0x28);
		put_unaligned_be16(16, khb + 0x2a);
		memcpy(c->arena + ZX_KEY, v_gcm_key, 16);
		memcpy(c->arena + ZX_KEY + 16, v_gcm_h, 16);
		memcpy(c->arena + ZX_DYN, iv16, 16);
		memcpy(c->arena + ZX_AAD_OFF, v_g0_aad, sizeof(v_g0_aad));
		memcpy(c->arena + ZX_SRC_OFF, v_g0_pt, sizeof(v_g0_pt));
		if (!sk_submit_and_wait(c, "GCM-G0-K+H", false, &err)) {
			bool ct_ok = !memcmp(c->arena + ZX_DST_OFF, v_g0_ct_tag, 16);
			bool tag_ok = !memcmp(c->arena + ZX_DST_OFF + 16, v_g0_ct_tag + 16, 16);

			pr_info("sk-ipsec-gcm-kat: T6a-extra %s-K||H(J0) %s (PD+1e=%#06x ct=%d tag=%d)\n",
				alg_name, (err == 0xffff && ct_ok && tag_ok) ? "PASS" : "MISMATCH",
				err, ct_ok, tag_ok);
			if (!ct_ok || !tag_ok)
				pr_info("sk-ipsec-gcm-kat:   dst[0..47]=%*phN\n",
					48, c->arena + ZX_DST_OFF);
		}
	}

	if (!won || c->fatal)
		return;

	/* T6b: G0 decrypt (valid Tag) */
	if (!run_dual_aead(c, "GCM-G0-dec", alg, true,
			   v_gcm_key, sizeof(v_gcm_key),
			   win_iv, sizeof(win_iv),
			   v_g0_aad, sizeof(v_g0_aad),
			   v_g0_ct_tag, sizeof(v_g0_ct_tag), 16, &err)) {
		bool pt_ok = !memcmp(c->arena + ZX_DST_OFF, v_g0_pt, sizeof(v_g0_pt));

		pr_info("sk-ipsec-gcm-kat: T6b %s-G0-dec %s (PD+1e=%#06x pt=%d tag_out=%*phN)\n",
			alg_name, (err == 0xffff && pt_ok) ? "PASS" : "FAIL",
			err, pt_ok, 16, c->arena + ZX_DST_OFF + 16);
	}

	/* T6c: G0 decrypt (1-bit tampered Tag) */
	memcpy(tampered, v_g0_ct_tag, sizeof(tampered));
	tampered[sizeof(tampered) - 1] ^= 0x01;
	if (!run_dual_aead(c, "GCM-G0-tamper", alg, true,
			   v_gcm_key, sizeof(v_gcm_key),
			   win_iv, sizeof(win_iv),
			   v_g0_aad, sizeof(v_g0_aad),
			   tampered, sizeof(tampered), 16, &err)) {
		pr_info("sk-ipsec-gcm-kat: T6c %s-G0-tamper PD+1e=%#06x tag_out=%*phN\n",
			alg_name, err, 16, c->arena + ZX_DST_OFF + 16);
	}

	/* T6d: G1 unaligned (20B AAD + 13B PT) enc + dec */
	if (!run_dual_aead(c, "GCM-G1-enc", alg, false,
			   v_gcm_key, sizeof(v_gcm_key),
			   win_iv, sizeof(win_iv),
			   v_g1_aad, sizeof(v_g1_aad),
			   v_g1_pt, sizeof(v_g1_pt), 16, &err)) {
		bool ok = (err == 0xffff) &&
			  !memcmp(c->arena + ZX_DST_OFF, v_g1_ct_tag, sizeof(v_g1_ct_tag));

		pr_info("sk-ipsec-gcm-kat: T6d %s-G1-enc(20A/13P) %s (PD+1e=%#06x)\n",
			alg_name, ok ? "PASS" : "FAIL", err);
		if (!ok)
			pr_info("sk-ipsec-gcm-kat:   dst[0..31]=%*phN\n", 32, c->arena + ZX_DST_OFF);
	}
	if (!run_dual_aead(c, "GCM-G1-dec", alg, true,
			   v_gcm_key, sizeof(v_gcm_key),
			   win_iv, sizeof(win_iv),
			   v_g1_aad, sizeof(v_g1_aad),
			   v_g1_ct_tag, sizeof(v_g1_ct_tag), 16, &err)) {
		bool pt_ok = !memcmp(c->arena + ZX_DST_OFF, v_g1_pt, sizeof(v_g1_pt));

		pr_info("sk-ipsec-gcm-kat: T6e %s-G1-dec(20A/13P) %s (PD+1e=%#06x)\n",
			alg_name, (err == 0xffff && pt_ok) ? "PASS" : "FAIL", err);
	}

	/* T6f: G2 empty AAD (0B AAD + 16B PT) enc + dec */
	if (!run_dual_aead(c, "GCM-G2-enc", alg, false,
			   v_gcm_key, sizeof(v_gcm_key),
			   win_iv, sizeof(win_iv),
			   NULL, 0,
			   v_g0_pt, sizeof(v_g0_pt), 16, &err)) {
		bool ok = (err == 0xffff) &&
			  !memcmp(c->arena + ZX_DST_OFF, v_g2_ct_tag, sizeof(v_g2_ct_tag));

		pr_info("sk-ipsec-gcm-kat: T6f %s-G2-enc(0A/16P) %s (PD+1e=%#06x)\n",
			alg_name, ok ? "PASS" : "FAIL", err);
		if (!ok)
			pr_info("sk-ipsec-gcm-kat:   dst[0..31]=%*phN\n", 32, c->arena + ZX_DST_OFF);
	}
	if (!run_dual_aead(c, "GCM-G2-dec", alg, true,
			   v_gcm_key, sizeof(v_gcm_key),
			   win_iv, sizeof(win_iv),
			   NULL, 0,
			   v_g2_ct_tag, sizeof(v_g2_ct_tag), 16, &err)) {
		bool pt_ok = !memcmp(c->arena + ZX_DST_OFF, v_g0_pt, sizeof(v_g0_pt));

		pr_info("sk-ipsec-gcm-kat: T6g %s-G2-dec(0A/16P) %s (PD+1e=%#06x)\n",
			alg_name, (err == 0xffff && pt_ok) ? "PASS" : "FAIL", err);
	}
}

static void test_gmac_0x16(struct sk_gcm_ctx *c)
{
	static const u32 tails[2] = { 0x00000001, 0x00000000 };
	u8 *khb = c->arena + ZX_KHB;
	u8 iv16[16];
	unsigned int i;
	u16 err = 0;

	/* T7a: pure exauth GMAC (khb[0]=0xc0, khb[3]=0x16, khb[7]=16) */
	for (i = 0; i < ARRAY_SIZE(tails) && !c->fatal; i++) {
		sk_clear_slot(c);
		sk_khb_init_defaults(khb, c->dma_base);
		khb[0] = 0xc0;
		khb[3] = ZX_ALG_AES_GMAC;
		khb[4] = 0x01;
		khb[7] = sizeof(v_gcm_key);
		put_unaligned_be32(c->dma_base + ZX_SRC_OFF, khb + 0x08);
		put_unaligned_be32(0xffffffff, khb + 0x0c);
		put_unaligned_be16(sizeof(v_g1_aad), khb + 0x10);
		put_unaligned_be16(sizeof(v_g1_aad), khb + 0x16);
		put_unaligned_be16(0, khb + 0x2c);  /* exauthicvoffset = 0 */
		put_unaligned_be16(16, khb + 0x2e); /* exauthicvlen = 16 */
		build_gcm_iv(iv16, tails[i]);
		memcpy(c->arena + ZX_KEY, v_gcm_key, sizeof(v_gcm_key));
		memcpy(c->arena + ZX_DYN, iv16, sizeof(iv16));
		memcpy(c->arena + ZX_SRC_OFF, v_g1_aad, sizeof(v_g1_aad));

		if (!sk_submit_and_wait(c, "GMAC-exauth-0x16", false, &err)) {
			bool ok = (err == 0xffff) &&
				  !memcmp(c->arena + ZX_DST_OFF, v_gmac_tag, sizeof(v_gmac_tag));

			pr_info("sk-ipsec-gcm-kat: T7a GMAC-exauth(0x16,tail=%#x) %s (PD+1e=%#06x)\n",
				tails[i], ok ? "PASS" : "MISMATCH", err);
			if (!ok)
				pr_info("sk-ipsec-gcm-kat:   dst[0..31]=%*phN\n",
					32, c->arena + ZX_DST_OFF);
		}
	}

	/* T7b: dual-buffer AEAD probe with mode 0x16 */
	if (!c->fatal)
		test_gcm_matrix(c, ZX_ALG_AES_GMAC, "MODE0x16");
}

static int sk_run_all(struct reset_control *rst, void __iomem *btll,
		      void __iomem *sec, void __iomem *qc)
{
	struct platform_device *pdev;
	struct sk_gcm_ctx c = { .btll = btll, .sec = sec, .qc = qc };
	dma_addr_t dma;
	int ret, reset_ret;

	pdev = platform_device_register_simple("sk-ipsec-gcm-kat-dma",
					       PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		goto out_dev;
	c.arena = dma_alloc_coherent(&pdev->dev, SZ_2M, &dma, GFP_KERNEL | GFP_DMA32);
	if (!c.arena) {
		ret = -ENOMEM;
		goto out_dev;
	}
	if (!IS_ALIGNED(dma, SZ_512K) || upper_32_bits(dma + SZ_2M - 1)) {
		ret = -ERANGE;
		goto out_dma;
	}
	c.dma_base = lower_32_bits(dma);
	pr_info("sk-ipsec-gcm-kat: isolated 2 MiB DMA arena at %pad\n", &dma);

	ret = zx_init(&pdev->dev, btll, sec, qc, c.dma_base);
	if (ret) {
		(void)sk_gcm_reset_pulse(rst);
		goto out_dma;
	}

	test_cbc_ctr(&c);
	test_ccm_control(&c);
	test_hmac_sha256(&c);
	test_authenc_cbc_sha256(&c);
	test_gcm_matrix(&c, ZX_ALG_AES_GCM, "GCM0x14");
	if (probe_0x16 && !c.fatal)
		test_gmac_0x16(&c);

	if (c.fatal || zx_queues_busy(qc))
		goto quarantine;

	reset_ret = sk_gcm_reset_pulse(rst);
	if (reset_ret || readl(btll + ZX_BTLL_TOP_CTRL) || readl(qc) || zx_queues_busy(qc)) {
		pr_err("sk-ipsec-gcm-kat: post-test reset verification failed (%d)\n", reset_ret);
		goto quarantine;
	}

	pr_info("sk-ipsec-gcm-kat: suite finished cleanly and engine reset\n");
out_dma:
	dma_free_coherent(&pdev->dev, SZ_2M, c.arena, dma);
out_dev:
	platform_device_unregister(pdev);
	return ret;

quarantine:
	__module_get(THIS_MODULE);
	pr_err("sk-ipsec-gcm-kat: fatal DMA/reset error; module and 2 MiB arena pinned until power cycle\n");
	return 0;
}

static int __init sk_gcm_kat_init(void)
{
	struct device_node *rst_np __free(device_node) =
		of_find_node_by_path("/soc/reset-controller@10e10060");
	struct sk_gcm_reset_ref ref = { .consumer.ops = &sk_gcm_reset_ops };
	struct reset_control *rst = NULL;
	void __iomem *crm, *btll, *sec, *qc;
	u32 gates, reset;
	int ret = -ENOMEM;

	if (!of_machine_is_compatible("skyworth,sk-d840n"))
		return -ENODEV;

	crm = ioremap(ZX_TOPCRM_BASE, SZ_4K);
	if (!crm)
		return -ENOMEM;
	gates = readl(crm + ZX_TOPCRM_GATE2);
	reset = readl(crm + ZX_TOPCRM_RESET);
	pr_info("sk-ipsec-gcm-kat: TOPCRM mux=%#x gate2=%#x bus_div=%#x reset=%#x\n",
		readl(crm + ZX_TOPCRM_SEC_MUX), gates,
		readl(crm + ZX_TOPCRM_BUS_DIV), reset);
	iounmap(crm);

	if ((gates & ZX_IPSEC_GATES) != ZX_IPSEC_GATES || !(reset & BIT(ZX_IPSEC_RESET_ID))) {
		pr_err("sk-ipsec-gcm-kat: IPsec clocks/reset not enabled (gate2=%#x reset=%#x)\n",
		       gates, reset);
		return run ? -EAGAIN : 0;
	}

	btll = ioremap(ZX_BTLL_BASE, SZ_32K);
	if (!btll)
		return -ENOMEM;
	sec = ioremap(ZX_SEC_BASE, SZ_4K);
	if (!sec)
		goto out_btll;
	qc = ioremap(ZX_QC_BASE, SZ_1M);
	if (!qc)
		goto out_sec;

	pr_info("sk-ipsec-gcm-kat: BTLL[4]=%#x SEC[450]=%#x QC[0/4]=%#x/%#x\n",
		readl(btll + 4), readl(sec + ZX_SEC_CTRL), readl(qc), readl(qc + 4));

	if (!run) {
		ret = 0;
		goto out_qc;
	}

	if (readl(btll + 4) || readl(qc) || zx_queues_busy(qc)) {
		pr_err("sk-ipsec-gcm-kat: engine already active (built-in provider loaded?); refusing to collide\n");
		ret = -EBUSY;
		goto out_qc;
	}

	if (!rst_np || !of_device_is_compatible(rst_np, "zte,zx296718-reset")) {
		ret = -ENODEV;
		goto out_qc;
	}
	ref.provider = of_fwnode_handle(rst_np);
	rst = __fwnode_reset_control_get(&ref.consumer, NULL, 0, RESET_CONTROL_EXCLUSIVE);
	if (IS_ERR(rst)) {
		ret = PTR_ERR(rst);
		pr_err("sk-ipsec-gcm-kat: cannot acquire exclusive IPsec reset (%d)\n", ret);
		goto out_qc;
	}
	ret = sk_gcm_reset_pulse(rst);
	if (ret) {
		pr_err("sk-ipsec-gcm-kat: initial reset pulse failed (%d)\n", ret);
		goto out_rst;
	}
	if (readl(qc) || zx_queues_busy(qc)) {
		ret = -EBUSY;
		goto out_rst;
	}

	ret = sk_run_all(rst, btll, sec, qc);

out_rst:
	reset_control_put(rst);
out_qc:
	iounmap(qc);
out_sec:
	iounmap(sec);
out_btll:
	iounmap(btll);
	return ret;
}

static void __exit sk_gcm_kat_exit(void)
{
}

module_init(sk_gcm_kat_init);
module_exit(sk_gcm_kat_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SK-D840N Phase 1b live KAT probe for CBC/CTR/CCM/HMAC/Authenc/GCM(0x14)/GMAC(0x16)");
