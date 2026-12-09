// SPDX-License-Identifier: GPL-2.0-only
/*
 * Live Crypto API verification & pipelined throughput benchmark for
 * drivers/crypto/zx279133-ipsec.c on SK-D840N.
 */

#include <crypto/aead.h>
#include <crypto/aes.h>
#include <crypto/algapi.h>
#include <crypto/authenc.h>
#include <crypto/hash.h>
#include <crypto/sha1.h>
#include <crypto/sha2.h>
#include <crypto/skcipher.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/rtnetlink.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/string.h>

#define BENCH_PKTS	1024
#define BENCH_INFLIGHT	32
#define BENCH_LEN	1408
#define BENCH_AAD	16

static unsigned int bench_pkts = BENCH_PKTS;
module_param(bench_pkts, uint, 0444);

static int test_sk_pair(const char *hw_name, const char *sw_name,
			unsigned int keylen, unsigned int ivlen, unsigned int len)
{
	DECLARE_CRYPTO_WAIT(hw_wait);
	DECLARE_CRYPTO_WAIT(sw_wait);
	struct crypto_skcipher *hw = NULL, *sw = NULL;
	struct skcipher_request *hreq = NULL, *sreq = NULL;
	struct scatterlist sg_in[2], sg_hw[2], sg_sw[2];
	u8 key[36], iv_hw[16], iv_sw[16];
	u8 *buf = NULL, *pt, *ct_hw, *ct_sw;
	unsigned int i;
	int ret;

	hw = crypto_alloc_skcipher(hw_name, 0, 0);
	if (IS_ERR(hw))
		return PTR_ERR(hw);
	sw = crypto_alloc_skcipher(sw_name, 0, CRYPTO_ALG_ASYNC);
	if (IS_ERR(sw)) {
		ret = PTR_ERR(sw);
		sw = NULL;
		goto out;
	}
	hreq = skcipher_request_alloc(hw, GFP_KERNEL);
	sreq = skcipher_request_alloc(sw, GFP_KERNEL);
	buf = kmalloc(len * 3, GFP_KERNEL);
	if (!hreq || !sreq || !buf) {
		ret = -ENOMEM;
		goto out;
	}
	pt = buf;
	ct_hw = buf + len;
	ct_sw = buf + len * 2;

	for (i = 0; i < keylen; i++)
		key[i] = 0x11 + i * 7;
	for (i = 0; i < 16; i++)
		iv_hw[i] = iv_sw[i] = 0xa0 + i;
	for (i = 0; i < len; i++)
		pt[i] = 0x3c ^ (u8)(i * 13);

	ret = crypto_skcipher_setkey(hw, key, keylen) ?: crypto_skcipher_setkey(sw, key, keylen);
	if (ret)
		goto out;

	sg_init_table(sg_in, 2);
	sg_set_buf(&sg_in[0], pt, 13);
	sg_set_buf(&sg_in[1], pt + 13, len - 13);
	sg_init_table(sg_hw, 2);
	sg_set_buf(&sg_hw[0], ct_hw, 29);
	sg_set_buf(&sg_hw[1], ct_hw + 29, len - 29);
	sg_init_table(sg_sw, 2);
	sg_set_buf(&sg_sw[0], ct_sw, 17);
	sg_set_buf(&sg_sw[1], ct_sw + 17, len - 17);

	skcipher_request_set_callback(hreq, CRYPTO_TFM_REQ_MAY_SLEEP | CRYPTO_TFM_REQ_MAY_BACKLOG,
				      crypto_req_done, &hw_wait);
	skcipher_request_set_crypt(hreq, sg_in, sg_hw, len, ivlen ? iv_hw : NULL);
	ret = crypto_wait_req(crypto_skcipher_encrypt(hreq), &hw_wait);
	if (ret)
		goto out;

	skcipher_request_set_callback(sreq, CRYPTO_TFM_REQ_MAY_SLEEP, crypto_req_done, &sw_wait);
	skcipher_request_set_crypt(sreq, sg_in, sg_sw, len, ivlen ? iv_sw : NULL);
	ret = crypto_wait_req(crypto_skcipher_encrypt(sreq), &sw_wait);
	if (ret)
		goto out;

	if (memcmp(ct_hw, ct_sw, len) || (ivlen && memcmp(iv_hw, iv_sw, ivlen))) {
		pr_err("sk-crypto-bench: %s enc mismatch (keylen=%u len=%u)\n", hw_name, keylen, len);
		ret = -EBADMSG;
		goto out;
	}

	/* In-place decrypt */
	for (i = 0; i < 16; i++)
		iv_hw[i] = iv_sw[i] = 0xa0 + i;
	skcipher_request_set_crypt(hreq, sg_hw, sg_hw, len, ivlen ? iv_hw : NULL);
	ret = crypto_wait_req(crypto_skcipher_decrypt(hreq), &hw_wait);
	if (ret)
		goto out;
	skcipher_request_set_crypt(sreq, sg_sw, sg_sw, len, ivlen ? iv_sw : NULL);
	ret = crypto_wait_req(crypto_skcipher_decrypt(sreq), &sw_wait);
	if (ret)
		goto out;

	if (memcmp(ct_hw, pt, len) || (ivlen && memcmp(iv_hw, iv_sw, ivlen))) {
		pr_err("sk-crypto-bench: %s dec mismatch (keylen=%u len=%u)\n", hw_name, keylen, len);
		ret = -EBADMSG;
		goto out;
	}
	pr_info("sk-crypto-bench: PASS %s (key=%uB len=%uB)\n", hw_name, keylen, len);

out:
	kfree(buf);
	skcipher_request_free(sreq);
	skcipher_request_free(hreq);
	if (sw)
		crypto_free_skcipher(sw);
	crypto_free_skcipher(hw);
	return ret;
}

static int test_gcm_pair(const char *hw_name, const char *sw_name,
			 unsigned int keylen, unsigned int assoclen,
			 unsigned int ptlen, unsigned int authsize)
{
	DECLARE_CRYPTO_WAIT(hw_wait);
	DECLARE_CRYPTO_WAIT(sw_wait);
	struct crypto_aead *hw = NULL, *sw = NULL;
	struct aead_request *hreq = NULL, *sreq = NULL;
	struct scatterlist sg_hw, sg_sw, sg_src[2], sg_dst[2];
	u8 key[36], iv[16];
	u8 *buf_hw = NULL, *buf_sw = NULL, *dst_hw = NULL, *orig = NULL;
	unsigned int total = assoclen + ptlen + authsize;
	unsigned int split_s = (total > 19) ? 13 : (total / 2);
	unsigned int split_d = (total > 23) ? 17 : (total / 2);
	unsigned int i;
	int ret;

	hw = crypto_alloc_aead(hw_name, 0, 0);
	if (IS_ERR(hw))
		return PTR_ERR(hw);
	sw = crypto_alloc_aead(sw_name, 0, CRYPTO_ALG_ASYNC);
	if (IS_ERR(sw)) {
		ret = PTR_ERR(sw);
		sw = NULL;
		goto out;
	}
	hreq = aead_request_alloc(hw, GFP_KERNEL);
	sreq = aead_request_alloc(sw, GFP_KERNEL);
	buf_hw = kmalloc(total, GFP_KERNEL);
	buf_sw = kmalloc(total, GFP_KERNEL);
	dst_hw = kmalloc(total, GFP_KERNEL);
	orig = kmalloc(total, GFP_KERNEL);
	if (!hreq || !sreq || !buf_hw || !buf_sw || !dst_hw || !orig) {
		ret = -ENOMEM;
		goto out;
	}

	for (i = 0; i < keylen; i++)
		key[i] = 0x21 + i * 5;
	for (i = 0; i < 16; i++)
		iv[i] = 0x50 + i;
	for (i = 0; i < assoclen + ptlen; i++)
		orig[i] = 0x7a ^ (u8)(i * 19);
	memcpy(buf_hw, orig, assoclen + ptlen);
	memcpy(buf_sw, orig, assoclen + ptlen);

	ret = crypto_aead_setkey(hw, key, keylen) ?:
	      crypto_aead_setkey(sw, key, keylen) ?:
	      crypto_aead_setauthsize(hw, authsize) ?:
	      crypto_aead_setauthsize(sw, authsize);
	if (ret)
		goto out;

	sg_init_one(&sg_hw, buf_hw, total);
	sg_init_one(&sg_sw, buf_sw, total);

	aead_request_set_callback(hreq, CRYPTO_TFM_REQ_MAY_SLEEP | CRYPTO_TFM_REQ_MAY_BACKLOG,
				  crypto_req_done, &hw_wait);
	aead_request_set_crypt(hreq, &sg_hw, &sg_hw, ptlen, iv);
	aead_request_set_ad(hreq, assoclen);
	ret = crypto_wait_req(crypto_aead_encrypt(hreq), &hw_wait);
	if (ret)
		goto out;

	aead_request_set_callback(sreq, CRYPTO_TFM_REQ_MAY_SLEEP, crypto_req_done, &sw_wait);
	aead_request_set_crypt(sreq, &sg_sw, &sg_sw, ptlen, iv);
	aead_request_set_ad(sreq, assoclen);
	ret = crypto_wait_req(crypto_aead_encrypt(sreq), &sw_wait);
	if (ret)
		goto out;

	if (memcmp(buf_hw, buf_sw, total)) {
		pr_err("sk-crypto-bench: %s enc mismatch (key=%u assoc=%u pt=%u)\n",
		       hw_name, keylen, assoclen, ptlen);
		ret = -EBADMSG;
		goto out;
	}

	/* Tampered Tag must return -EBADMSG */
	buf_hw[total - 1] ^= 0x01;
	aead_request_set_crypt(hreq, &sg_hw, &sg_hw, ptlen + authsize, iv);
	aead_request_set_ad(hreq, assoclen);
	ret = crypto_wait_req(crypto_aead_decrypt(hreq), &hw_wait);
	if (ret != -EBADMSG) {
		pr_err("sk-crypto-bench: %s tamper returned %d (expected -EBADMSG)\n", hw_name, ret);
		ret = -EIO;
		goto out;
	}

	/* Valid decrypt (in-place) */
	memcpy(buf_hw, buf_sw, total);
	aead_request_set_crypt(hreq, &sg_hw, &sg_hw, ptlen + authsize, iv);
	aead_request_set_ad(hreq, assoclen);
	ret = crypto_wait_req(crypto_aead_decrypt(hreq), &hw_wait);
	if (ret || (ptlen && memcmp(buf_hw + assoclen, orig + assoclen, ptlen))) {
		pr_err("sk-crypto-bench: %s dec mismatch (ret=%d)\n", hw_name, ret);
		ret = ret ?: -EBADMSG;
		goto out;
	}

	/* Out-of-place multi-segment scatterlist encrypt & decrypt */
	if (split_s > 0 && split_s < total && split_d > 0 && split_d < total) {
		memset(dst_hw, 0xa5, total);
		sg_init_table(sg_src, 2);
		sg_set_buf(&sg_src[0], orig, split_s);
		sg_set_buf(&sg_src[1], orig + split_s, total - split_s);
		sg_init_table(sg_dst, 2);
		sg_set_buf(&sg_dst[0], dst_hw, split_d);
		sg_set_buf(&sg_dst[1], dst_hw + split_d, total - split_d);

		aead_request_set_crypt(hreq, sg_src, sg_dst, ptlen, iv);
		aead_request_set_ad(hreq, assoclen);
		ret = crypto_wait_req(crypto_aead_encrypt(hreq), &hw_wait);
		if (ret || memcmp(dst_hw + assoclen, buf_sw + assoclen, ptlen + authsize)) {
			pr_err("sk-crypto-bench: %s oop/sg enc mismatch (ret=%d)\n", hw_name, ret);
			ret = ret ?: -EBADMSG;
			goto out;
		}

		memset(dst_hw, 0x5a, total);
		sg_set_buf(&sg_src[0], buf_sw, split_s);
		sg_set_buf(&sg_src[1], buf_sw + split_s, total - split_s);
		aead_request_set_crypt(hreq, sg_src, sg_dst, ptlen + authsize, iv);
		aead_request_set_ad(hreq, assoclen);
		ret = crypto_wait_req(crypto_aead_decrypt(hreq), &hw_wait);
		if (ret || (ptlen && memcmp(dst_hw + assoclen, orig + assoclen, ptlen))) {
			pr_err("sk-crypto-bench: %s oop/sg dec mismatch (ret=%d)\n", hw_name, ret);
			ret = ret ?: -EBADMSG;
			goto out;
		}
	}

	pr_info("sk-crypto-bench: PASS %s (key=%uB assoc=%uB pt=%uB tag=%uB)\n",
		hw_name, keylen, assoclen, ptlen, authsize);

out:
	kfree(orig);
	kfree(dst_hw);
	kfree(buf_sw);
	kfree(buf_hw);
	aead_request_free(sreq);
	aead_request_free(hreq);
	if (sw)
		crypto_free_aead(sw);
	crypto_free_aead(hw);
	return ret;
}

static int test_authenc_pair(const char *hw_name, const char *sw_name, unsigned int tag)
{
	u8 keyblob[RTA_SPACE(sizeof(struct crypto_authenc_key_param)) + 20 + 16];
	struct rtattr *rta = (void *)keyblob;
	struct crypto_authenc_key_param *param;
	DECLARE_CRYPTO_WAIT(hw_wait);
	DECLARE_CRYPTO_WAIT(sw_wait);
	struct crypto_aead *hw = NULL, *sw = NULL;
	struct aead_request *hreq = NULL, *sreq = NULL;
	struct scatterlist sg_hw, sg_sw, sg_src[2], sg_dst[2];
	u8 iv_hw[16], iv_sw[16], *buf_hw = NULL, *buf_sw = NULL, *dst_hw = NULL, *orig = NULL;
	unsigned int assoc = 16, pt = 144, total = 16 + 144 + tag, i;
	int ret;

	rta->rta_type = CRYPTO_AUTHENC_KEYA_PARAM;
	rta->rta_len = RTA_LENGTH(sizeof(*param));
	param = RTA_DATA(rta);
	param->enckeylen = cpu_to_be32(16);
	for (i = 0; i < 36; i++)
		keyblob[RTA_SPACE(sizeof(*param)) + i] = 0x33 + i;
	for (i = 0; i < 16; i++)
		iv_hw[i] = iv_sw[i] = 0x90 + i;

	hw = crypto_alloc_aead(hw_name, 0, 0);
	if (IS_ERR(hw))
		return PTR_ERR(hw);
	sw = crypto_alloc_aead(sw_name, 0, CRYPTO_ALG_ASYNC);
	if (IS_ERR(sw)) {
		ret = PTR_ERR(sw);
		sw = NULL;
		goto out;
	}
	hreq = aead_request_alloc(hw, GFP_KERNEL);
	sreq = aead_request_alloc(sw, GFP_KERNEL);
	buf_hw = kmalloc(total, GFP_KERNEL);
	buf_sw = kmalloc(total, GFP_KERNEL);
	dst_hw = kmalloc(total, GFP_KERNEL);
	orig = kmalloc(total, GFP_KERNEL);
	if (!hreq || !sreq || !buf_hw || !buf_sw || !dst_hw || !orig) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < assoc + pt; i++)
		orig[i] = 0x5c ^ (u8)(i * 11);
	memcpy(buf_hw, orig, assoc + pt);
	memcpy(buf_sw, orig, assoc + pt);

	ret = crypto_aead_setkey(hw, keyblob, sizeof(keyblob)) ?:
	      crypto_aead_setkey(sw, keyblob, sizeof(keyblob)) ?:
	      crypto_aead_setauthsize(hw, tag) ?:
	      crypto_aead_setauthsize(sw, tag);
	if (ret)
		goto out;

	sg_init_one(&sg_hw, buf_hw, total);
	sg_init_one(&sg_sw, buf_sw, total);

	aead_request_set_callback(hreq, CRYPTO_TFM_REQ_MAY_SLEEP | CRYPTO_TFM_REQ_MAY_BACKLOG,
				  crypto_req_done, &hw_wait);
	aead_request_set_crypt(hreq, &sg_hw, &sg_hw, pt, iv_hw);
	aead_request_set_ad(hreq, assoc);
	ret = crypto_wait_req(crypto_aead_encrypt(hreq), &hw_wait);
	if (ret)
		goto out;

	aead_request_set_callback(sreq, CRYPTO_TFM_REQ_MAY_SLEEP, crypto_req_done, &sw_wait);
	aead_request_set_crypt(sreq, &sg_sw, &sg_sw, pt, iv_sw);
	aead_request_set_ad(sreq, assoc);
	ret = crypto_wait_req(crypto_aead_encrypt(sreq), &sw_wait);
	if (ret)
		goto out;

	if (memcmp(buf_hw, buf_sw, total)) {
		pr_err("sk-crypto-bench: %s enc mismatch\n", hw_name);
		ret = -EBADMSG;
		goto out;
	}
	for (i = 0; i < 16; i++)
		iv_hw[i] = 0x90 + i;
	buf_hw[total - 1] ^= 0x01;
	aead_request_set_crypt(hreq, &sg_hw, &sg_hw, pt + tag, iv_hw);
	aead_request_set_ad(hreq, assoc);
	ret = crypto_wait_req(crypto_aead_decrypt(hreq), &hw_wait);
	if (ret != -EBADMSG) {
		pr_err("sk-crypto-bench: %s tamper returned %d\n", hw_name, ret);
		ret = -EIO;
		goto out;
	}
	for (i = 0; i < 16; i++)
		iv_hw[i] = 0x90 + i;
	memcpy(buf_hw, buf_sw, total);
	aead_request_set_crypt(hreq, &sg_hw, &sg_hw, pt + tag, iv_hw);
	aead_request_set_ad(hreq, assoc);
	ret = crypto_wait_req(crypto_aead_decrypt(hreq), &hw_wait);
	if (ret || memcmp(buf_hw + assoc, orig + assoc, pt)) {
		pr_err("sk-crypto-bench: %s dec mismatch (%d)\n", hw_name, ret);
		ret = ret ?: -EBADMSG;
		goto out;
	}

	/* Out-of-place multi-segment scatterlist encrypt & decrypt */
	for (i = 0; i < 16; i++)
		iv_hw[i] = 0x90 + i;
	memset(dst_hw, 0xa5, total);
	sg_init_table(sg_src, 2);
	sg_set_buf(&sg_src[0], orig, 19);
	sg_set_buf(&sg_src[1], orig + 19, total - 19);
	sg_init_table(sg_dst, 2);
	sg_set_buf(&sg_dst[0], dst_hw, 23);
	sg_set_buf(&sg_dst[1], dst_hw + 23, total - 23);
	aead_request_set_crypt(hreq, sg_src, sg_dst, pt, iv_hw);
	aead_request_set_ad(hreq, assoc);
	ret = crypto_wait_req(crypto_aead_encrypt(hreq), &hw_wait);
	if (ret || memcmp(dst_hw + assoc, buf_sw + assoc, pt + tag)) {
		pr_err("sk-crypto-bench: %s oop/sg enc mismatch (%d)\n", hw_name, ret);
		ret = ret ?: -EBADMSG;
		goto out;
	}
	for (i = 0; i < 16; i++)
		iv_hw[i] = 0x90 + i;
	memset(dst_hw, 0x5a, total);
	sg_set_buf(&sg_src[0], buf_sw, 19);
	sg_set_buf(&sg_src[1], buf_sw + 19, total - 19);
	aead_request_set_crypt(hreq, sg_src, sg_dst, pt + tag, iv_hw);
	aead_request_set_ad(hreq, assoc);
	ret = crypto_wait_req(crypto_aead_decrypt(hreq), &hw_wait);
	if (ret || memcmp(dst_hw + assoc, orig + assoc, pt)) {
		pr_err("sk-crypto-bench: %s oop/sg dec mismatch (%d)\n", hw_name, ret);
		ret = ret ?: -EBADMSG;
		goto out;
	}

	pr_info("sk-crypto-bench: PASS %s (tag=%uB)\n", hw_name, tag);

out:
	kfree(orig);
	kfree(dst_hw);
	kfree(buf_sw);
	kfree(buf_hw);
	aead_request_free(sreq);
	aead_request_free(hreq);
	if (sw)
		crypto_free_aead(sw);
	crypto_free_aead(hw);
	return ret;
}

static int test_hmac_pair(void)
{
	DECLARE_CRYPTO_WAIT(wait);
	struct crypto_ahash *hw = NULL;
	struct crypto_shash *sw = NULL;
	struct ahash_request *req = NULL;
	struct scatterlist sg;
	u8 key[20], data[512], out_hw[32], out_sw[32];
	unsigned int i;
	int ret;

	for (i = 0; i < sizeof(key); i++)
		key[i] = 0x42 + i;
	for (i = 0; i < sizeof(data); i++)
		data[i] = (u8)(i * 31 + 7);

	hw = crypto_alloc_ahash("hmac-sha256-zx279133", 0, 0);
	if (IS_ERR(hw))
		return PTR_ERR(hw);
	sw = crypto_alloc_shash("hmac(sha256)", 0, 0);
	if (IS_ERR(sw)) {
		ret = PTR_ERR(sw);
		sw = NULL;
		goto out;
	}
	req = ahash_request_alloc(hw, GFP_KERNEL);
	if (!req) {
		ret = -ENOMEM;
		goto out;
	}
	ret = crypto_ahash_setkey(hw, key, sizeof(key)) ?:
	      crypto_shash_setkey(sw, key, sizeof(key));
	if (ret)
		goto out;

	sg_init_one(&sg, data, sizeof(data));
	ahash_request_set_callback(req, CRYPTO_TFM_REQ_MAY_SLEEP | CRYPTO_TFM_REQ_MAY_BACKLOG,
				   crypto_req_done, &wait);
	ahash_request_set_crypt(req, &sg, out_hw, sizeof(data));
	ret = crypto_wait_req(crypto_ahash_digest(req), &wait);
	if (ret)
		goto out;

	{
		SHASH_DESC_ON_STACK(desc, sw);
		desc->tfm = sw;
		ret = crypto_shash_digest(desc, data, sizeof(data), out_sw);
		shash_desc_zero(desc);
	}
	if (ret || memcmp(out_hw, out_sw, 32)) {
		pr_err("sk-crypto-bench: hmac-sha256 mismatch (%d)\n", ret);
		ret = ret ?: -EBADMSG;
		goto out;
	}
	pr_info("sk-crypto-bench: PASS hmac(sha256) (512B digest)\n");

out:
	ahash_request_free(req);
	if (sw)
		crypto_free_shash(sw);
	crypto_free_ahash(hw);
	return ret;
}

struct bench_ctx {
	atomic_t remaining;
	atomic_t err;
	struct completion done;
};

static void bench_cb(void *data, int err)
{
	struct bench_ctx *b = data;

	if (err == -EINPROGRESS)
		return;
	if (err)
		atomic_cmpxchg(&b->err, 0, err);
	if (atomic_dec_and_test(&b->remaining))
		complete(&b->done);
}

static int bench_gcm(const char *name, u32 mask, bool async_pipe)
{
	struct crypto_aead *tfm;
	struct aead_request *reqs[BENCH_INFLIGHT] = {};
	struct scatterlist sgs[BENCH_INFLIGHT];
	u8 *bufs[BENCH_INFLIGHT] = {};
	u8 key[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
	u8 iv[12] = { 0xca,0xfe,0xba,0xbe,0,0,0,1,0,0,0,2 };
	unsigned int total = BENCH_AAD + BENCH_LEN + 16;
	unsigned int depth = async_pipe ? BENCH_INFLIGHT : 1;
	unsigned int batches = max(1U, bench_pkts / depth);
	unsigned int i, b;
	ktime_t t0;
	s64 us;
	int ret = 0;

	tfm = crypto_alloc_aead(name, 0, mask);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	ret = crypto_aead_setkey(tfm, key, sizeof(key)) ?: crypto_aead_setauthsize(tfm, 16);
	if (ret)
		goto out;

	for (i = 0; i < depth; i++) {
		reqs[i] = aead_request_alloc(tfm, GFP_KERNEL);
		bufs[i] = kmalloc(total, GFP_KERNEL);
		if (!reqs[i] || !bufs[i]) {
			ret = -ENOMEM;
			goto out;
		}
		memset(bufs[i], 0x55 + i, total);
		sg_init_one(&sgs[i], bufs[i], total);
	}

	t0 = ktime_get();
	for (b = 0; b < batches; b++) {
		struct bench_ctx ctx;

		atomic_set(&ctx.remaining, depth);
		atomic_set(&ctx.err, 0);
		init_completion(&ctx.done);
		for (i = 0; i < depth; i++) {
			aead_request_set_callback(reqs[i],
						  CRYPTO_TFM_REQ_MAY_SLEEP | CRYPTO_TFM_REQ_MAY_BACKLOG,
						  bench_cb, &ctx);
			aead_request_set_crypt(reqs[i], &sgs[i], &sgs[i], BENCH_LEN, iv);
			aead_request_set_ad(reqs[i], BENCH_AAD);
			ret = crypto_aead_encrypt(reqs[i]);
			if (ret != -EINPROGRESS && ret != -EBUSY) {
				if (ret)
					atomic_cmpxchg(&ctx.err, 0, ret);
				if (atomic_dec_and_test(&ctx.remaining))
					complete(&ctx.done);
			}
		}
		wait_for_completion(&ctx.done);
		ret = atomic_read(&ctx.err);
		if (ret)
			goto out;
	}
	us = ktime_us_delta(ktime_get(), t0);
	if (us > 0) {
		u64 bytes = (u64)batches * depth * BENCH_LEN;
		u64 mbps = div64_u64(bytes * 8, (u64)us);

		pr_info("sk-crypto-bench: BENCH %s (depth=%u, %u pkts x %uB): %lld us -> ~%llu Mbps\n",
			name, depth, batches * depth, BENCH_LEN, us, mbps);
	}
	ret = 0;

out:
	for (i = 0; i < depth; i++) {
		kfree(bufs[i]);
		aead_request_free(reqs[i]);
	}
	crypto_free_aead(tfm);
	return ret;
}

static int verify_aead_default(const char *alg_name, const char *expected_drv)
{
	struct crypto_aead *tfm;
	const char *actual;

	tfm = crypto_alloc_aead(alg_name, 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	actual = crypto_tfm_alg_driver_name(crypto_aead_tfm(tfm));
	if (strcmp(actual, expected_drv)) {
		pr_err("sk-crypto-bench: %s resolved to %s (expected %s)\n",
		       alg_name, actual, expected_drv);
		crypto_free_aead(tfm);
		return -ENODEV;
	}
	crypto_free_aead(tfm);
	return 0;
}

static int verify_ahash_default(const char *alg_name, const char *expected_drv)
{
	struct crypto_ahash *tfm;
	const char *actual;

	tfm = crypto_alloc_ahash(alg_name, 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);
	actual = crypto_tfm_alg_driver_name(crypto_ahash_tfm(tfm));
	if (strcmp(actual, expected_drv)) {
		pr_err("sk-crypto-bench: %s resolved to %s (expected %s)\n",
		       alg_name, actual, expected_drv);
		crypto_free_ahash(tfm);
		return -ENODEV;
	}
	crypto_free_ahash(tfm);
	return 0;
}

static int __init sk_crypto_bench_init(void)
{
	int ret;

	ret = verify_aead_default("gcm(aes)", "gcm-aes-zx279133") ?:
	      verify_aead_default("rfc4106(gcm(aes))", "rfc4106-gcm-aes-zx279133") ?:
	      verify_aead_default("authenc(hmac(sha256),cbc(aes))",
				  "authenc-hmac-sha256-cbc-aes-zx279133") ?:
	      verify_aead_default("authenc(hmac(sha1),cbc(aes))",
				  "authenc-hmac-sha1-cbc-aes-zx279133") ?:
	      verify_ahash_default("hmac(sha256)", "hmac-sha256-zx279133") ?:
	      test_sk_pair("ecb-aes-zx279133", "ecb(aes)", 16, 0, 144) ?:
	      test_sk_pair("ecb-aes-zx279133", "ecb(aes)", 24, 0, 144) ?:
	      test_sk_pair("ecb-aes-zx279133", "ecb(aes)", 32, 0, 144) ?:
	      test_sk_pair("cbc-aes-zx279133", "cbc(aes)", 16, 16, 1408) ?:
	      test_sk_pair("cbc-aes-zx279133", "cbc(aes)", 32, 16, 1408) ?:
	      test_sk_pair("ctr-aes-zx279133", "ctr(aes)", 16, 16, 1403) ?:
	      test_sk_pair("rfc3686-ctr-aes-zx279133", "rfc3686(ctr(aes))", 20, 8, 1403) ?:
	      test_gcm_pair("gcm-aes-zx279133", "gcm(aes)", 16, 16, 1408, 16) ?:
	      test_gcm_pair("gcm-aes-zx279133", "gcm(aes)", 32, 20, 1397, 16) ?:
	      test_gcm_pair("gcm-aes-zx279133", "gcm(aes)", 16, 0, 64, 16) ?:
	      test_gcm_pair("gcm-aes-zx279133", "gcm(aes)", 16, 16, 0, 16) ?: /* SW fallback ptlen=0 */
	      test_gcm_pair("gcm-aes-zx279133", "gcm(aes)", 16, 16, 12000, 16) ?: /* SW fallback >10K */
	      test_gcm_pair("rfc4106-gcm-aes-zx279133", "rfc4106(gcm(aes))", 20, 16, 1408, 16) ?:
	      test_gcm_pair("rfc4106-gcm-aes-zx279133", "rfc4106(gcm(aes))", 36, 20, 1408, 16) ?:
	      test_authenc_pair("authenc-hmac-sha256-cbc-aes-zx279133", "authenc(hmac(sha256),cbc(aes))", 32) ?:
	      test_authenc_pair("authenc-hmac-sha1-cbc-aes-zx279133", "authenc(hmac(sha1),cbc(aes))", 20) ?:
	      test_hmac_pair();
	if (ret)
		return ret;

	ret = bench_gcm("gcm-aes-zx279133", 0, true);
	if (ret)
		return ret;
	return bench_gcm("gcm(aes)", CRYPTO_ALG_ASYNC, false);
}

static void __exit sk_crypto_bench_exit(void)
{
}

module_init(sk_crypto_bench_init);
module_exit(sk_crypto_bench_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SK-D840N ZX279133 Crypto API cross-check and throughput benchmark");
