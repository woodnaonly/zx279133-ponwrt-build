// SPDX-License-Identifier: GPL-2.0-only
/* Raw baseline and extended OMCI submission through the dedicated IDM queue 0.
 * The optical MAC activation, OMCC provisioning and integrity key lifecycle
 * are separate prerequisites, not inferred from an Ethernet carrier bit.
 */
#include <linux/iopoll.h>
#include <linux/lockdep.h>
#include <linux/spinlock.h>
#include "zx279133.h"
#include "zx279133-omci-wire.h"
#include "zxpon.h"

#define ZX279133_OMCI_BUF_SIZE	2048

/* Caller holds eth->tx_lock (spin_lock_bh). */
void zx279133_omci_reclaim(struct zx279133_eth *eth)
{
	u16 done;

	lockdep_assert_held(&eth->tx_lock);
	if (!eth->omci_pending)
		return;
	done = readl(eth->base + ZX279133_IDM_BASE +
		     zx279133_idm_tx_done_reg(0)) & 0xffff;
	if (done == eth->omci_done)
		return;
	/* There is at most one outstanding management descriptor. */
	dma_rmb();
	eth->omci_pending = false;
	eth->omci_completed++;
	eth->omci_done = done;
}

int zx279133_omci_prepare(struct zx279133_eth *eth)
{
	int ret = 0;

	spin_lock_bh(&eth->tx_lock);
	zx279133_omci_reclaim(eth);
	if (eth->omci_pending) {
		ret = -EBUSY;
		goto out_unlock;
	}
	eth->omci_done = readl(eth->base + ZX279133_IDM_BASE +
			       zx279133_idm_tx_done_reg(0)) & 0xffff;
	eth->omci_producer = eth->omci_done & (ZX279133_IDM_TX_DEPTH - 1);
out_unlock:
	spin_unlock_bh(&eth->tx_lock);
	return ret;
}

int zx279133_omci_send(struct zx279133_eth *eth, u16 gem,
			const u8 *frame, size_t length)
{
	struct zx279133_idm_desc *descriptor;
	u16 expected_done;
	u32 done;
	int result;

	if (length < ZXPON_OMCI_EXT_MIN_LEN ||
	    length > ZXPON_OMCI_EXT_MAX_LEN || gem >= 0xfffe)
		return -EINVAL;
	mutex_lock(&eth->datapath_lock);
	if (!eth->tx_prepared || eth->tx_stopping) {
		result = -ENETDOWN;
		goto out_error;
	}
	spin_lock_bh(&eth->tx_lock);
	zx279133_omci_reclaim(eth);
	if (eth->omci_pending) {
		spin_unlock_bh(&eth->tx_lock);
		result = -EBUSY;
		goto out_error;
	}
	spin_unlock_bh(&eth->tx_lock);

	if (!eth->omci_buffer) {
		void *buf;
		dma_addr_t dma;

		buf = dmam_alloc_coherent(eth->dev, ZX279133_OMCI_BUF_SIZE,
					  &dma, GFP_KERNEL);
		if (!buf) {
			result = -ENOMEM;
			goto out_error;
		}
		eth->omci_buffer = buf;
		eth->omci_dma = dma;
	}
	if (upper_32_bits(eth->omci_dma)) {
		result = -ERANGE;
		goto out_error;
	}

	spin_lock_bh(&eth->tx_lock);
	if (!eth->tx_prepared || eth->tx_stopping) {
		spin_unlock_bh(&eth->tx_lock);
		result = -ENETDOWN;
		goto out_error;
	}
	zx279133_omci_reclaim(eth);
	if (eth->omci_pending) {
		spin_unlock_bh(&eth->tx_lock);
		result = -EBUSY;
		goto out_error;
	}
	memcpy(eth->omci_buffer, frame, length);
	/* The reserved first ring is already covered by tx_descs' coherent DMA
	 * allocation. Do not pad to ETH_ZLEN or use LAN/PON data metadata.
	 */
	descriptor = eth->tx_descs + eth->omci_producer;
	memset(descriptor, 0, sizeof(*descriptor));
	descriptor->address = cpu_to_le32(lower_32_bits(eth->omci_dma));
	descriptor->length_flags = cpu_to_le32(zx279133_omci_length_word(length));
	descriptor->metadata[0] = cpu_to_le32(zx279133_omci_control_word());
	descriptor->metadata[4] = cpu_to_le32(zx279133_omci_gem_word(gem));
	expected_done = eth->omci_done;
	eth->omci_pending = true;
	eth->omci_producer = (eth->omci_producer + 1) & (ZX279133_IDM_TX_DEPTH - 1);
	wmb();
	writel(1 << ZX279133_IDM_TX_DOORBELL_COUNT_SHIFT,
	       eth->base + ZX279133_IDM_BASE + zx279133_idm_tx_doorbell_reg(0));
	eth->omci_submitted++;
	spin_unlock_bh(&eth->tx_lock);

	/* Poll outside tx_lock because readl_poll_timeout() may sleep. */
	result = readl_poll_timeout(eth->base + ZX279133_IDM_BASE +
				    zx279133_idm_tx_done_reg(0), done,
				    (u16)done != expected_done, 100, 20000);
	/* On timeout keep both the descriptor and coherent payload alive. A
	 * later call/drain reclaims it only after the hardware counter advances.
	 */
	spin_lock_bh(&eth->tx_lock);
	if (!result)
		zx279133_omci_reclaim(eth);
	eth->omci_error = result;
	spin_unlock_bh(&eth->tx_lock);
	mutex_unlock(&eth->datapath_lock);
	/* 0 means IDM consumed the descriptor, NOT that an OLT accepted it. */
	return result;

out_error:
	spin_lock_bh(&eth->tx_lock);
	eth->omci_error = result;
	spin_unlock_bh(&eth->tx_lock);
	mutex_unlock(&eth->datapath_lock);
	return result;
}
