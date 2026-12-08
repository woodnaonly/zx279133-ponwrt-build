/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_ZX279133_PON_HW_H
#define _LINUX_ZX279133_PON_HW_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>
#include <uapi/linux/zte_pon.h>

struct net_device;
struct sk_buff;

/* Idle/unconfigured metadata[4] TX control word for PON port 0 */
#define ZX279133_PON_HW_TX_IDLE		0x080003ffU

/*
 * Optional NPU/IDM/UOPC register snapshot returned by the Ethernet driver for
 * ZTE_PON_IOC_GET_EPON_INFO and ZTE_PON_IOC_GET_DIAG_SNAP diagnostics.
 */
struct zx279133_pon_hw_npu_diag {
	u32 uopc_tcont_cmd;
	u32 uopc_fifo_sel0;
	u32 uopc_pre_gap;
	u32 uopc_gap_mode;
	u32 red_fec_en;
	u32 idm_tx_done0;
	u32 idm_cfg40;
	u32 idm_cfg44;
	u32 idm_cfg50;
	u32 idm_cfg5c0;
};

/*
 * Callbacks registered by the ZX279133 NPU/Ethernet driver (zx279133-main.c)
 * so the standalone 0x17000000 PON MAC driver can transmit OMCI/EPON OAM,
 * synchronize UOPC/USCH/RED WAN mode, read shared opsd-gpios without GPIO
 * contention, flush ACL #164 offloads on link loss, and notify carrier/O5.
 */
struct zx279133_pon_hw_ops {
	void *ctx;
	struct net_device *ndev;

	/* Returns true when NPPT/IDM hardware datapath is prepared. */
	bool (*is_hw_prepared)(void *ctx);

	/* Transmit OMCI PDU on IDM Queue 0 (metadata[4] = 0x1e070000 | gem_id). */
	int (*omci_xmit)(void *ctx, const void *data, size_t len,
			 u16 gem_id, bool raw_flag);

	/* Transmit IEEE 802.3ah / CTC 0x8809 EPON OAM frame on IDM Queue 8. */
	int (*epon_oam_xmit)(void *ctx, const void *data, size_t len, u16 llid);

	/*
	 * Synchronize NPPT UOPC FIFO/gap layout, USCH T-CONT0 queue map,
	 * RED 10G US FEC register (0x20080), and NP PON mode for @pon_mode.
	 * Must preserve C-12b (never call ssch_*_set for ports 1..5 in ONU mode).
	 */
	int (*sync_wan_mode)(void *ctx, u8 pon_mode, bool epon_10g_us);

	/* Optional: quiesce/restore EPON LLID data queues in USCH across offline hold. */
	void (*epon_usch_quiesce)(void *ctx, bool quiesce, u8 llid);

	/* Optional: update NPPT 0x20080 RED 10G US FEC overhead toggle. */
	int (*set_red_fec)(void *ctx, bool enable);

	/* Notify NPU/WAN netdev of O5 / EPON-registered activation state. */
	void (*set_o5_state)(void *ctx, bool o5_ready, u8 pon_mode);

	/* Flush hardware ACL #164 offload entries on O5 drop / reinit / flow change. */
	void (*flush_offload)(void *ctx);

	/*
	 * Optional: read board opsd-gpios owned by &nppt (gpio2 1):
	 *   1 = optical RX signal detected (no LOS),
	 *   0 = optical LOS,
	 *  <0 = unavailable.
	 */
	int (*get_opsd_state)(void *ctx);

	/* Optional: populate UOPC/RED/IDM diagnostic scalars. */
	void (*read_npu_diag)(void *ctx, struct zx279133_pon_hw_npu_diag *diag);
};

#if IS_REACHABLE(CONFIG_ZTE_ZX279133_PON_HW)
int zx279133_pon_hw_register_ops(const struct zx279133_pon_hw_ops *ops);
void zx279133_pon_hw_unregister_ops(const struct zx279133_pon_hw_ops *ops);

/* True when the 0x17000000 optical PON MAC driver is active and owns WAN port 0. */
bool zx279133_pon_hw_is_active(void);

/* True when the active PON mode is IEEE EPON (1G or 10G asym/sym). */
bool zx279133_pon_hw_is_epon(void);

/* Select metadata[4] TX control word for a CPU-transmitted WAN frame on PON0. */
u32 zx279133_pon_hw_select_tx_ctrl(const struct sk_buff *skb);

/* Optional upstream VLAN TRANSLATE/PUSH_ANI fixup before IDM TX submission. */
int zx279133_pon_hw_tx_vlan_fixup(struct sk_buff **pskb);

/* Ingest an IDM RX management frame (word1 & BIT(15): OMCI or 0x8809 EPON OAM). */
void zx279133_pon_hw_rx_omci(const u8 *data, unsigned int len, u32 word1);

/* Optional downstream VLAN TRANSLATE/PUSH_ANI pop on source_port == 0 frames. */
void zx279133_pon_hw_rx_fixup(struct sk_buff *skb);

/*
 * Resolve hardware ACL #164 offload target for WAN egress on PON0:
 *  - Returns 0 with (*gem_id, *tcont_or_llid, *is_epon):
 *      ITU (GPON/XG-PON1/XGS-PON): *is_epon=false, *tcont_or_llid=tcont (1..16),
 *          caller packs spec.out_que = ((u16)tcont << 3) | (pcp & 7).
 *      IEEE (EPON/10G-EPON):       *is_epon=true,  *tcont_or_llid=llid (0..7),
 *          caller packs spec.out_que = ((u16)llid << 4) | (pcp & 7).
 *  - Returns -EAGAIN before O5 / service_ready / EPON TX ready.
 *  - Returns -EOPNOTSUPP when SW-only VLAN rewrite or non-offloadable GEM applies.
 */
int zx279133_pon_hw_flow_gem(u16 vlan_id, u8 pcp, u16 *gem_id,
			     u8 *tcont_or_llid, bool *is_epon);
#else
static inline int
zx279133_pon_hw_register_ops(const struct zx279133_pon_hw_ops *ops)
{
	return 0;
}

static inline void
zx279133_pon_hw_unregister_ops(const struct zx279133_pon_hw_ops *ops)
{
}

static inline bool zx279133_pon_hw_is_active(void)
{
	return false;
}

static inline bool zx279133_pon_hw_is_epon(void)
{
	return false;
}

static inline u32 zx279133_pon_hw_select_tx_ctrl(const struct sk_buff *skb)
{
	return ZX279133_PON_HW_TX_IDLE;
}

static inline int zx279133_pon_hw_tx_vlan_fixup(struct sk_buff **pskb)
{
	return 0;
}

static inline void zx279133_pon_hw_rx_omci(const u8 *data, unsigned int len,
					   u32 word1)
{
}

static inline void zx279133_pon_hw_rx_fixup(struct sk_buff *skb)
{
}

static inline int zx279133_pon_hw_flow_gem(u16 vlan_id, u8 pcp, u16 *gem_id,
					   u8 *tcont_or_llid, bool *is_epon)
{
	return -EOPNOTSUPP;
}
#endif

#endif /* _LINUX_ZX279133_PON_HW_H */
