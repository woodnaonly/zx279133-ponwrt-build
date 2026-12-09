// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279133 Standalone Hardware Optical PON MAC Driver (ABI v2.0)
 *
 * Ported cleanly for ZX279133 (SK-D840N) from ZWRT's native 0x17000000 PON MAC:
 *  - All 6 optical modes: GPON, XG-PON1, XGS-PON, 1G-EPON, 10G-EPON asym & sym
 *  - Top-level GIC_SPI 6 storm-guarded IRQ + high-priority workqueue
 *  - TOPCRM 0x1fd7 + 0x0c|=0x77 clock/reset bring-up & SerDes ownership guard
 *  - ITU-T G.987.3 / G.9807.1 O1->O5 PLOAM & IEEE 802.3ah MPCP state machines
 *  - T-CONT / Alloc-ID / GEM CAM / UGEM / LLID / AES / Churning / PON_LP
 *  - /dev/zte-pon ABI v2 character device (O_RDWR master / O_RDONLY readers)
 *  - Strict eye-safe default (defer_tx_until_configured=1, txp-gpios OFF,
 *    BOSA SOFT_TX_DIS=1 unless explicitly configured AND optical RX present)
 *  - /sys/kernel/debug/zx279133-pon-hw/ no-fiber verification endpoints:
 *    status, inject_rx, test_o5, hw_regs, control
 */

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/build_bug.h>
#include <linux/capability.h>
#include <linux/clk.h>
#include <linux/compat.h>
#include <linux/ctype.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/lockdep.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/phy/phy-zx279133-pon.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/random.h>
#include <linux/rcupdate.h>
#include <linux/reset.h>
#include <linux/rwsem.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/srcu.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/zx279133-bosa.h>
#include <linux/zx279133-pon-hw.h>
#include <uapi/linux/zte_pon.h>

static_assert(sizeof(struct zte_pon_info) == 132);

#define ZX279133_PON_REGID_TEXT_LEN	76
#define ZX279133_PON_RX_RING_SIZE	64U
#define ZX279133_PON_NUM_GATE_CLKS	12U
#define ZX279133_PON_TX_IDLE		ZX279133_PON_HW_TX_IDLE
#define ZX279133_PON_REINIT_LOCK_LLID	0xffU

/* Top-level PON interrupt bits at pon_base + 0x0040 / 0x0044 (1 = masked) */
#define ZX279133_PON_IRQ_GPON		BIT(0)
#define ZX279133_PON_IRQ_DYING_GASP	BIT(5)
#define ZX279133_PON_IRQ_XGMAC		BIT(7)
#define ZX279133_PON_IRQ_EPON		BIT(8)
#define ZX279133_PON_IRQ_XEUMAC		BIT(9)
#define ZX279133_PON_IRQ_XEDMAC		BIT(10)
#define ZX279133_PON_IRQ_PON_LP		BIT(11)

struct zx279133_pon_rx_slot {
	u16 len;
	u8 data[ZTE_PON_OMCI_MAX_PDU];
};

struct zx279133_pon_flow_entry {
	u16 alloc_id;
	u16 gem_id;
	u16 uni_vid;
	u16 ani_vid;
	u8 pbit_mask;
	u8 vlan_act;
	u8 tcont_idx;
	bool multicast;
	bool aes_enable;
};

struct zx279133_pon_file_priv {
	u32 seen_state_seq;
	bool is_master;
};

struct zx279133_pon {
	struct device *dev;
	struct miscdevice miscdev;
	bool misc_registered;
	struct gpio_desc *txp;
	bool stopping;
#ifdef CONFIG_DEBUG_FS
	struct dentry *pon_debugfs;
#endif
	void __iomem *pon_base;
	void __iomem *pon_serdes_base;
	void __iomem *serdes_pll_base;

	struct clk_bulk_data gate_clks[ZX279133_PON_NUM_GATE_CLKS];
	struct clk *wclk0_mux;
	struct clk *wclk1_mux;
	struct clk *serdes_mode_mux;
	struct clk *pll_sel_mux;
	struct clk *clk_pon_125m;
	struct reset_control *rst_mac;
	struct reset_control *rst_serdes;
	struct reset_control *rst_serdes_apb;
	bool clks_enabled;
	bool serdes_resets_deasserted;

	struct mutex config_lock;
	struct mutex hw_lock;
	struct workqueue_struct *wq;
	struct delayed_work pon_work;
	int irq;
	bool irq_requested;
	bool reinit_in_progress;
	spinlock_t irq_lock;
	u32 irq_enable_mask;
	u64 irq_cnt;

	atomic_t master_open;
	u32 state_seq;

	spinlock_t omci_rx_q_lock;
	struct zx279133_pon_rx_slot *rx_ring;
	u16 rx_head;
	u16 rx_tail;
	u16 rx_count;
	u32 rx_ring_drops;

	struct zte_pon_omci_cap_entry cap_ring[ZTE_PON_OMCI_CAP_RING_SIZE];
	u32 cap_head;
	u32 cap_count;
	u32 cap_total;

	u8 pon_mode;
	bool pon_initialized;
	bool disabled;
	bool keep_txp_gpio_mux;
	bool defer_tx_until_configured;
	bool user_configured;
	bool loopback_o5;
	bool has_gpon_serdes_a0;
	u32 gpon_serdes_a0;
	bool tx_enabled;
	bool tx_power_configured;
	bool emergency_stop;
	bool sf_cnt_primed;
	u32 last_sf_cnt;
	const char *init_stage;
	const char *serdes_sequence;
	int init_errno;
	u32 init_attempts;
	u32 first_pll_status;
	unsigned long ranging_deadline;
	unsigned long next_o5_wd_jiffies;
	u32 ranging_timeouts;
	u8 pon_onu_state;
	u16 pon_onu_id;
	u16 omcc_gem_id;
	u32 tx_pon_control;
	u8 pon_sn_bytes[8];
	u8 pon_regid_bytes[36];
	u8 alt_regid_bytes[36];
	bool regid_hw_sync_pending;
	u32 pon_eqd;
	u32 pon_ploam_rx_cnt;
	u32 pon_ploam_tx_cnt;
	u8 pon_last_ploam_id;
	bool sn_burst_armed;
	u32 sn_burst_tx_cnt;
	u8 pon_tag[8];
	u8 custom_msk[16];
	bool has_custom_msk;
	u8 omci_ik[16];
	u8 prev_omci_ik[16];
	u8 pending_omci_ik[16];
	bool has_prev_omci_ik;
	u8 omci_ik_defer_pkts;
	u8 ploam_ik[16];
	u8 alt_ploam_ik[16];
	u8 kek[16];
	u8 alt_omci_ik[16];
	u8 alt_ploam_ik_init[16];
	u8 alt_kek[16];
	bool has_alt_msk;
	u8 uc_key[4][16];
	u8 uc_key_seq[4];
	bool uc_key_valid[4];
	u32 key_ctrl_rx_cnt;
	u32 key_report_tx_cnt;
	bool keys_derived;
	bool omci_mic_verified;
	bool service_ready;
	bool has_vlan_rewrite;
	bool o5_notified;
	u16 last_assigned_alloc_id;
	u16 ploam_alloc_ids[15];
	u16 omci_configured_onu_id;
	u32 omci_rx_cnt;
	u32 idm_omci_rx_cnt;
	u32 idm_omci_cb_cnt;
	u32 idm_omci_last_word1;
	u16 idm_omci_last_len;
	u8 idm_omci_last_hdr[8];
	u32 omci_tx_cnt;
	u32 last_tx_ctrl;
	u8 omci_active_tx_path;
	u32 o5_last_5949c;
	bool o5_5949c_primed;
	u32 o5_stall_recoveries;
	u32 deactivate_cnt;
	u32 disable_sn_cnt;
	u8 last_loid_auth_status;
	u16 last_omcc_onu_id;
	u32 last_ugem_c4;
	u32 last_ugem_c8;
	struct zx279133_pon_flow_entry flows[ZTE_PON_MAX_FLOWS];
	unsigned int flow_count;
	u32 omci_fifo_recoveries;
	spinlock_t path_lock;
	spinlock_t omci_tx_lock;
	spinlock_t omci_fifo_lock;
	u8 omci_rx_scratch[ZTE_PON_OMCI_MAX_PDU + 16];
	char pon_sn[20];
	char pon_loid[28];
	char pon_loid_passwd[16];
	char pon_regid[ZX279133_PON_REGID_TEXT_LEN];
	u32 pon_reg_triggers;
	/* EPON / 10G-EPON runtime state & diagnostic counters */
	u16 epon_assigned_llid;
	bool epon_connected;
	bool epon_fec_rx_en;
	bool epon_fec_tx_en;
	bool epon_churning_active;
	u8 epon_churning_key_idx;
	unsigned long epon_silence_until;
	unsigned long epon_last_rand_jiffies;
	u32 epon_eop_err_cnt;
	u32 epon_eop_err_total;
	bool epon_eop_err_wedged;
	u32 epon_mpcp_nack_cnt;
	u32 epon_mpcp_dereg_cnt;
	u32 epon_oam_rx_cnt;
	u32 epon_oam_tx_cnt;
	u32 epon_churning_keys_set;
	u32 epon_last_event;
	u32 epon_last_alarm;
	u32 epon_last_xed_sta;
	bool epon_usch_quiesced;
	u8 epon_usch_quiesced_llid;
	bool epon_irq_offline;
	bool epon_last_reg_ack_valid;
	u32 epon_last_reg_ack;
	u32 epon_stall_last_rx;
	u32 epon_stall_last_reg_req;
	u32 epon_stall_last_disgate;
	unsigned long epon_stall_since_jiffies;
	u8 epon_recov_stage;
	u32 epon_l1_recov_cnt;
	u32 epon_l2_recov_cnt;
};

static inline bool zx279133_pon_mode_is_epon(u8 mode)
{
	return mode == ZTE_PON_MODE_EPON ||
	       mode == ZTE_PON_MODE_10GEPON_ASYM ||
	       mode == ZTE_PON_MODE_10GEPON_SYM;
}

static struct zx279133_pon __rcu *g_zx279133_pon;
static DECLARE_RWSEM(g_zte_pon_rwsem);
static DECLARE_WAIT_QUEUE_HEAD(g_zte_pon_waitq);

DEFINE_STATIC_SRCU(g_pon_ops_srcu);
static DEFINE_SPINLOCK(g_pon_ops_lock);
static struct zx279133_pon_hw_ops g_pon_ops;
static bool g_pon_ops_registered;

/* Strict eye-safe default: keep laser OFF until configured AND optical RX present. */
static bool defer_tx_until_configured = true;
module_param(defer_tx_until_configured, bool, 0644);
MODULE_PARM_DESC(defer_tx_until_configured,
		 "Eye-safety gate: keep laser TX off until configured and optical RX detected (default true)");

static uint lp_gem_shift = 17;
module_param(lp_gem_shift, uint, 0644);
MODULE_PARM_DESC(lp_gem_shift, "PON_LP 0x28007c GEM shift for custom mode");

static uint omci_tx_mode = 0;
module_param(omci_tx_mode, uint, 0644);
MODULE_PARM_DESC(omci_tx_mode,
		 "Upstream OMCI mode: 0=idm48 (default), 1=idm64, 2=lp_flag, 3=lp_oem, 4=lp_shift17");

static uint omci_rx_mode;
module_param(omci_rx_mode, uint, 0644);
MODULE_PARM_DESC(omci_rx_mode,
		 "Downstream OMCI RX path: 0=idm_native (normal, PON_LP down_en=0), 1=pon_lp_legacy");

static uint omci_ik_mode = 1;
module_param(omci_ik_mode, uint, 0644);
MODULE_PARM_DESC(omci_ik_mode,
		 "ME 332 OMCI_IK switch timing: 0=immediate, 1=after_next_tx, 2=after_two_tx");

static bool pon_tx_pcp_queue;
module_param(pon_tx_pcp_queue, bool, 0644);
MODULE_PARM_DESC(pon_tx_pcp_queue,
		 "Map 802.1p PCP into USCH TX queue [18:16] on slowpath (default false)");

static int initial_mode = -1;
module_param(initial_mode, int, 0444);
MODULE_PARM_DESC(initial_mode,
		 "Initial PON mode at probe (-1=default xgpon, 0=epon, 1=10gepon_asym, 4=10gepon_sym, 6=gpon, 7=xgpon, 8=xgspon)");

static bool zx279133_pon_get_ops(struct zx279133_pon_hw_ops *out)
{
	unsigned long flags;
	bool valid;

	spin_lock_irqsave(&g_pon_ops_lock, flags);
	valid = g_pon_ops_registered;
	if (valid)
		*out = g_pon_ops;
	else
		memset(out, 0, sizeof(*out));
	spin_unlock_irqrestore(&g_pon_ops_lock, flags);
	return valid;
}

static void zx279133_pon_ops_sync_wan_mode(u8 pon_mode);
static void zx279133_pon_ops_set_o5_state(bool o5_ready, u8 pon_mode);
static bool zx279133_pon_data_carrier_ready(struct zx279133_pon *pon);

int zx279133_pon_hw_register_ops(const struct zx279133_pon_hw_ops *ops)
{
	struct zx279133_pon *pon;
	unsigned long flags;

	if (!ops)
		return -EINVAL;

	down_read(&g_zte_pon_rwsem);
	pon = rcu_dereference_protected(g_zx279133_pon,
					lockdep_is_held(&g_zte_pon_rwsem));
	if (pon && !READ_ONCE(pon->stopping)) {
		bool o5_ready;
		u8 mode;

		mutex_lock(&pon->hw_lock);
		spin_lock_irqsave(&g_pon_ops_lock, flags);
		g_pon_ops = *ops;
		g_pon_ops_registered = true;
		spin_unlock_irqrestore(&g_pon_ops_lock, flags);

		if (!READ_ONCE(pon->stopping)) {
			mode = pon->pon_mode;
			o5_ready = zx279133_pon_data_carrier_ready(pon);
			zx279133_pon_ops_sync_wan_mode(mode);
			zx279133_pon_ops_set_o5_state(o5_ready, mode);
		}
		mutex_unlock(&pon->hw_lock);
	} else {
		spin_lock_irqsave(&g_pon_ops_lock, flags);
		g_pon_ops = *ops;
		g_pon_ops_registered = true;
		spin_unlock_irqrestore(&g_pon_ops_lock, flags);
	}
	up_read(&g_zte_pon_rwsem);
	return 0;
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_register_ops);

void zx279133_pon_hw_unregister_ops(const struct zx279133_pon_hw_ops *ops)
{
	unsigned long flags;
	bool unregistered = false;

	spin_lock_irqsave(&g_pon_ops_lock, flags);
	if (!ops || g_pon_ops.ctx == ops->ctx) {
		memset(&g_pon_ops, 0, sizeof(g_pon_ops));
		g_pon_ops_registered = false;
		unregistered = true;
	}
	spin_unlock_irqrestore(&g_pon_ops_lock, flags);
	if (unregistered)
		synchronize_srcu(&g_pon_ops_srcu);
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_unregister_ops);

static bool zx279133_pon_host_consumes_vid(struct net_device *ndev,
					   __be16 proto, u16 vid);

static bool zx279133_pon_ops_hw_prepared(void)
{
	struct zx279133_pon_hw_ops ops;
	bool prepared = false;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.is_hw_prepared)
		prepared = ops.is_hw_prepared(ops.ctx);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
	return prepared;
}

static bool zx279133_pon_ops_copy_mac(u8 mac[ETH_ALEN])
{
	struct zx279133_pon_hw_ops ops;
	bool copied = false;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.ndev) {
		memcpy(mac, ops.ndev->dev_addr, ETH_ALEN);
		copied = true;
	}
	srcu_read_unlock(&g_pon_ops_srcu, idx);
	return copied;
}

static bool zx279133_pon_ops_host_consumes_vid(__be16 proto, u16 vid)
{
	struct zx279133_pon_hw_ops ops;
	bool used = false;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.ndev)
		used = zx279133_pon_host_consumes_vid(ops.ndev, proto, vid);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
	return used;
}

static int zx279133_pon_ops_omci_xmit(const void *data, size_t len,
				      u16 gem_id, bool raw_flag)
{
	struct zx279133_pon_hw_ops ops;
	int ret = -ENODEV;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.omci_xmit)
		ret = ops.omci_xmit(ops.ctx, data, len, gem_id, raw_flag);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
	return ret;
}

static int zx279133_pon_ops_epon_oam_xmit(const void *data, size_t len, u16 llid)
{
	struct zx279133_pon_hw_ops ops;
	int ret = -ENODEV;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.epon_oam_xmit)
		ret = ops.epon_oam_xmit(ops.ctx, data, len, llid);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
	return ret;
}

static void zx279133_pon_ops_sync_wan_mode(u8 pon_mode)
{
	struct zx279133_pon_hw_ops ops;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.sync_wan_mode)
		(void)ops.sync_wan_mode(ops.ctx, pon_mode,
					pon_mode == ZTE_PON_MODE_10GEPON_SYM);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
}

static void zx279133_pon_ops_set_red_fec(bool enable)
{
	struct zx279133_pon_hw_ops ops;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.set_red_fec)
		(void)ops.set_red_fec(ops.ctx, enable);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
}

static void zx279133_pon_ops_epon_usch_quiesce(bool quiesce, u8 llid)
{
	struct zx279133_pon_hw_ops ops;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.epon_usch_quiesce)
		ops.epon_usch_quiesce(ops.ctx, quiesce, llid);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
}

struct zx279133_pon_reinit_guard {
	struct zx279133_pon_hw_ops ops;
	int srcu_idx;
	bool locked;
};

/*
 * Serialize PON SerDes/PLL/MAC/UOPC hardware reinitialization against NPU
 * eth0 open/stop, topology reset, and flow-offload callbacks by acquiring
 * np->access -> eth->datapath_lock across the entire reset window while
 * keeping the SRCU read section pinned so unregister_ops() drains cleanly.
 */
static void zx279133_pon_ops_reinit_begin(struct zx279133_pon_reinit_guard *g)
{
	memset(g, 0, sizeof(*g));
	g->srcu_idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&g->ops) && g->ops.epon_usch_quiesce) {
		g->ops.epon_usch_quiesce(g->ops.ctx, true,
					 ZX279133_PON_REINIT_LOCK_LLID);
		g->locked = true;
	}
}

static void zx279133_pon_ops_reinit_end(struct zx279133_pon_reinit_guard *g)
{
	if (g->locked) {
		g->ops.epon_usch_quiesce(g->ops.ctx, false,
					 ZX279133_PON_REINIT_LOCK_LLID);
		g->locked = false;
	}
	srcu_read_unlock(&g_pon_ops_srcu, g->srcu_idx);
}

static void zx279133_pon_ops_set_o5_state(bool o5_ready, u8 pon_mode)
{
	struct zx279133_pon_hw_ops ops;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.set_o5_state)
		ops.set_o5_state(ops.ctx, o5_ready, pon_mode);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
}

static void zx279133_pon_ops_flush_offload(void)
{
	struct zx279133_pon_hw_ops ops;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.flush_offload)
		ops.flush_offload(ops.ctx);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
}

static int zx279133_pon_ops_get_opsd(void)
{
	struct zx279133_pon_hw_ops ops;
	int ret = -ENODEV;
	int idx;

	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.get_opsd_state)
		ret = ops.get_opsd_state(ops.ctx);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
	return ret;
}

static void zx279133_pon_ops_read_npu_diag(struct zx279133_pon_hw_npu_diag *diag)
{
	struct zx279133_pon_hw_ops ops;
	int idx;

	memset(diag, 0, sizeof(*diag));
	idx = srcu_read_lock(&g_pon_ops_srcu);
	if (zx279133_pon_get_ops(&ops) && ops.read_npu_diag)
		ops.read_npu_diag(ops.ctx, diag);
	srcu_read_unlock(&g_pon_ops_srcu, idx);
}

static void zx279133_pon_init_omci_fifo(struct zx279133_pon *pon);
static void zx279133_pon_sync_carriers(struct zx279133_pon *pon);
static bool zx279133_pon_mmio_ready(struct zx279133_pon *pon);
static void zx279133_pon_epon_usch_quiesce(struct zx279133_pon *pon, bool quiesce);
static void zx279133_pon_epon_random_delay(struct zx279133_pon *pon);
static void zx279133_pon_epon_soft_reset(struct zx279133_pon *pon);
static void zx279133_pon_apply_credentials(struct zx279133_pon *pon);
static void zx279133_pon_apply_irq_mask(struct zx279133_pon *pon);
static void zx279133_pon_set_tx_power(struct zx279133_pon *pon, bool on);
static int zx279133_pon_apply_flows_locked(struct zx279133_pon *pon,
					   const struct zte_pon_flow *uflows,
					   unsigned int count);
static int zx279133_pon_run_hw_init(struct zx279133_pon *pon, u8 target_mode,
				    bool force);

static inline bool zx279133_pon_epon_tx_ready(const struct zx279133_pon *pon)
{
	return pon && READ_ONCE(pon->pon_onu_state) == 5 &&
	       READ_ONCE(pon->pon_onu_id) < 8U &&
	       !READ_ONCE(pon->epon_irq_offline) &&
	       !READ_ONCE(pon->epon_usch_quiesced);
}

static __maybe_unused const char *zx279133_pon_rx_mode_name(uint mode)
{
	return mode ? "pon_lp_legacy" : "idm_native";
}

/*
 * Vendor PON SerDes 49-word profiles recovered from SG351 np_133.ko (cputype=8):
 * - mode 0: EPON (1.25G/1.25G)
 * - mode 1: 10G-EPON Asymmetric (10.3125G/1.25G)
 * - mode 4: 10G-EPON Symmetric (10.3125G/10.3125G)
 * - mode 6: GPON (2.488G/1.244G)
 * - mode 7: 10G XG-PON1 Asymmetric (9.953G/2.488G)
 * - mode 8: 10G XGS-PON Symmetric (9.953G/9.953G)
 */
static const u32 zx279133_pon_gpon_profile[49] = {
	0xe0000004, 0x50a840a1, 0x013e860f, 0x0210c073,
	0x00000048, 0x00000000, 0x00ff8000, 0x00238720,
	0x80000300, 0x00070000, 0x0c633830, 0x00000e46,
	0x00000020, 0x00002000, 0x00000000, 0x00ff0000,
	0x85a85100, 0x00000000, 0x03006b2a, 0x64002200,
	0x34000003, 0x00000100, 0x00000080, 0x00000000,
	0x200554a8, 0x63f48091, 0x01000000, 0x10cb3f00,
	0xa9404000, 0x10670002, 0x000000da, 0xf20000c8,
	0x103f103f, 0x01000200, 0x00020001, 0x10000000,
	0x0000001c, 0x8028c000, 0x000000ff, 0x55555500,
	0x55555500, 0x00555555, 0x30000818, 0x40002000,
	0x0000000c, 0x01000000, 0x00000080, 0x00010000,
	0x00000000,
};

static const u32 zx279133_pon_epon_profile[49] = {
	0xe0000004, 0x4fa840a1, 0x013e860f, 0x0210c073,
	0x00000048, 0x00000000, 0x00ff8000, 0x00238720,
	0x80000000, 0x00020000, 0x0c633830, 0x00000007,
	0x00000020, 0x00002000, 0x00000000, 0x00ff0000,
	0xc5a85100, 0x00000000, 0x01002a2a, 0x66002200,
	0x34000003, 0x00000100, 0x00000080, 0x00000000,
	0x200554a8, 0x00648091, 0x01000000, 0x00003700,
	0xa9404000, 0x10640002, 0x000000da, 0xf20000c8,
	0x103f103f, 0x01000200, 0x00020001, 0x10000000,
	0x0000001c, 0x80000007, 0x000000ff, 0x55555500,
	0x55555555, 0x00555555, 0x30000818, 0x40002000,
	0x0000000c, 0x01000000, 0x00000080, 0x00010000,
	0x00000000,
};

static const u32 zx279133_pon_xgpon_profile[49] = {
	0xe0000004, 0x50a840a1, 0x013e860f, 0x0210c073,
	0x00000048, 0x00000000, 0x00ff8000, 0x00238520,
	0x80000200, 0x00030000, 0x0c633830, 0x00000007,
	0x00000020, 0x00002000, 0x00000000, 0x00ff0000,
	0x05a85100, 0x00000000, 0x0f002b2a, 0x60002200,
	0x34000003, 0x00000100, 0x00000080, 0x00000000,
	0x200554a8, 0x63f48091, 0x01000000, 0x10cb3f00,
	0xa9404000, 0x10670002, 0x000000da, 0xf20000c8,
	0x103f103f, 0x01000200, 0x00020001, 0x10000000,
	0x0000001c, 0x802dc100, 0x000000ff, 0x55555500,
	0x55555500, 0x00555555, 0x30000818, 0x40002000,
	0x0000000c, 0x01000000, 0x00000080, 0x00010000,
	0x00000000,
};

static const u32 zx279133_pon_xgspon_profile[49] = {
	0xe0000004, 0x50a840a1, 0x013e860f, 0x0210c073,
	0x00000048, 0x00000000, 0x00ff8000, 0x00238120,
	0x80001000, 0x00020000, 0x0c633830, 0x00000e46,
	0x00000020, 0x00002000, 0x00000000, 0x00ff0000,
	0x05a85100, 0x00000000, 0x0f002b2a, 0x60002200,
	0x34000003, 0x00000100, 0x00000080, 0x00000000,
	0x200554a8, 0x63f48091, 0x01000000, 0x10cb3f00,
	0xa9404000, 0x10670002, 0x000000da, 0xf20000c8,
	0x103f103f, 0x01000200, 0x00020001, 0x10000000,
	0x0000001c, 0x802dc500, 0x000000ff, 0x55555555,
	0x55555555, 0x00555555, 0x30000818, 0x40002000,
	0x0000000c, 0x01000000, 0x00000080, 0x00010000,
	0x00000000,
};

static const u32 zx279133_pon_10gepon_asym_profile[49] = {
	0xe0000004, 0x50a840a1, 0x013e864f, 0x0418c1f3,
	0x0000004c, 0x00290000, 0x00ff8000, 0x00238220,
	0x80000100, 0x00050000, 0x0c633830, 0x00000e46,
	0x00000020, 0x00002000, 0x00000000, 0x00ff0000,
	0x05a85100, 0x02000000, 0x4f002b2a, 0x60002220,
	0x34000003, 0x00000d00, 0x00000080, 0x00000000,
	0x200574a8, 0x67748093, 0x01000000, 0x40003f00,
	0xa9404000, 0x10108002, 0x000000da, 0xf20000c8,
	0x103f103f, 0x01000200, 0x00020001, 0x10000000,
	0x0000201c, 0x8028e100, 0x000000ff, 0x55555500,
	0x55555555, 0x00555555, 0x30000818, 0x40002000,
	0x0000000c, 0x01000000, 0x00000080, 0x00010000,
	0x00000000,
};

static const u32 zx279133_pon_10gepon_sym_profile[49] = {
	0xe0000004, 0x50a840a1, 0x013e864f, 0x0210c073,
	0x00000048, 0x00000000, 0x00ff8000, 0x00238120,
	0x80001000, 0x00020000, 0x0c633830, 0x00000e46,
	0x00000020, 0x00002000, 0x00000000, 0x00ff0000,
	0x05a85100, 0x00000000, 0x4f002b2a, 0x60002200,
	0x34000003, 0x00000100, 0x00000080, 0x00000000,
	0x200554a8, 0x67748091, 0x01000000, 0x40003f00,
	0xa9404000, 0x10670002, 0x000000da, 0xf20000c8,
	0x103f103f, 0x01000200, 0x00020001, 0x10000000,
	0x0000001c, 0x802dc500, 0x000000ff, 0x55555500,
	0x55555555, 0x00555555, 0x30000818, 0x40002000,
	0x0000000c, 0x01000000, 0x00000080, 0x00010000,
	0x00000000,
};


static const u32 *zx279133_pon_profile_for_mode(u8 mode)
{
	switch (mode) {
	case ZTE_PON_MODE_EPON:
		return zx279133_pon_epon_profile;
	case ZTE_PON_MODE_10GEPON_ASYM:
		return zx279133_pon_10gepon_asym_profile;
	case ZTE_PON_MODE_10GEPON_SYM:
		return zx279133_pon_10gepon_sym_profile;
	case ZTE_PON_MODE_GPON:
		return zx279133_pon_gpon_profile;
	case ZTE_PON_MODE_XGSPON:
		return zx279133_pon_xgspon_profile;
	case ZTE_PON_MODE_XGPON:
	default:
		return zx279133_pon_xgpon_profile;
	}
}

static u32 zx279133_pon_mac_mode_for_mode(u8 mode)
{
	switch (mode) {
	case ZTE_PON_MODE_EPON:
		return 1;
	case ZTE_PON_MODE_10GEPON_ASYM:
		return 4;
	case ZTE_PON_MODE_10GEPON_SYM:
		return 6;
	case ZTE_PON_MODE_GPON:
		return 0;
	case ZTE_PON_MODE_XGSPON:
		return 7;
	case ZTE_PON_MODE_XGPON:
	default:
		return 3;
	}
}

static unsigned int zx279133_pon_serdes_count_diffs(struct zx279133_pon *pon,
						    u8 mode)
{
	const u32 *profile = zx279133_pon_profile_for_mode(mode);
	bool is_epon = zx279133_pon_mode_is_epon(mode);
	unsigned int i, diffs = 0;

	if (!pon || !pon->pon_serdes_base || !profile)
		return 49;

	for (i = 0; i < 49; i++) {
		u32 expected = profile[i];
		u32 got = readl(pon->pon_serdes_base + i * 4);

		if (i == 0x54 / 4) {
			expected |= BIT(0);
		} else if (i == 0x40 / 4) {
			if (is_epon)
				expected &= ~BIT(15);
			else
				expected |= BIT(15);
		} else if (i == 0x90 / 4) {
			expected &= ~GENMASK(14, 13);
			if (!is_epon)
				expected |= BIT(14);
		}
		if (got != expected)
			diffs++;
	}
	return diffs;
}

static const u8 zx279133_aes_sbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5,
	0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
	0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc,
	0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a,
	0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
	0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b,
	0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85,
	0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
	0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17,
	0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
	0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
	0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9,
	0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6,
	0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
	0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94,
	0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68,
	0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static inline u8 zx279133_aes_xtime(u8 x)
{
	return (x << 1) ^ ((x & 0x80) ? 0x1b : 0x00);
}

static void zx279133_aes128_encrypt_block(const u8 key[16], const u8 in[16],
					  u8 out[16])
{
	static const u8 rcon[10] = {
		0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
	};
	u8 rk[176];
	u8 state[16];
	unsigned int i, r, c;

	memcpy(rk, key, 16);
	for (i = 4; i < 44; i++) {
		u8 t[4];

		memcpy(t, &rk[(i - 1) * 4], 4);
		if ((i & 3) == 0) {
			u8 tmp = t[0];

			t[0] = zx279133_aes_sbox[t[1]] ^ rcon[(i / 4) - 1];
			t[1] = zx279133_aes_sbox[t[2]];
			t[2] = zx279133_aes_sbox[t[3]];
			t[3] = zx279133_aes_sbox[tmp];
		}
		rk[i * 4 + 0] = rk[(i - 4) * 4 + 0] ^ t[0];
		rk[i * 4 + 1] = rk[(i - 4) * 4 + 1] ^ t[1];
		rk[i * 4 + 2] = rk[(i - 4) * 4 + 2] ^ t[2];
		rk[i * 4 + 3] = rk[(i - 4) * 4 + 3] ^ t[3];
	}

	for (i = 0; i < 16; i++)
		state[i] = in[i] ^ rk[i];

	for (r = 1; r <= 10; r++) {
		u8 t;

		for (i = 0; i < 16; i++)
			state[i] = zx279133_aes_sbox[state[i]];

		t = state[1];
		state[1] = state[5];
		state[5] = state[9];
		state[9] = state[13];
		state[13] = t;

		t = state[2];
		state[2] = state[10];
		state[10] = t;
		t = state[6];
		state[6] = state[14];
		state[14] = t;

		t = state[15];
		state[15] = state[11];
		state[11] = state[7];
		state[7] = state[3];
		state[3] = t;

		if (r < 10) {
			for (c = 0; c < 4; c++) {
				u8 *col = &state[c * 4];
				u8 a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
				u8 tm = a0 ^ a1 ^ a2 ^ a3;

				col[0] ^= tm ^ zx279133_aes_xtime(a0 ^ a1);
				col[1] ^= tm ^ zx279133_aes_xtime(a1 ^ a2);
				col[2] ^= tm ^ zx279133_aes_xtime(a2 ^ a3);
				col[3] ^= tm ^ zx279133_aes_xtime(a3 ^ a0);
			}
		}

		for (i = 0; i < 16; i++)
			state[i] ^= rk[r * 16 + i];
	}

	memcpy(out, state, 16);
	memzero_explicit(rk, sizeof(rk));
	memzero_explicit(state, sizeof(state));
}

static void zx279133_aes_cmac_subkey(const u8 in[16], u8 out[16])
{
	u8 carry = 0;
	int i;

	for (i = 15; i >= 0; i--) {
		u8 next = (in[i] & 0x80) ? 1 : 0;

		out[i] = (in[i] << 1) | carry;
		carry = next;
	}
	if (in[0] & 0x80)
		out[15] ^= 0x87;
}

static void zx279133_pon_aes_cmac(const u8 key[16], const u8 *msg,
				  size_t len, u8 mac[16])
{
	u8 zero[16] = { 0 };
	u8 l[16], k1[16], k2[16];
	u8 x[16] = { 0 }, y[16], m_last[16];
	size_t n, i, j, rem;
	bool complete;

	zx279133_aes128_encrypt_block(key, zero, l);
	zx279133_aes_cmac_subkey(l, k1);
	zx279133_aes_cmac_subkey(k1, k2);

	n = (len + 15) / 16;
	if (n == 0) {
		n = 1;
		complete = false;
	} else {
		complete = (len % 16) == 0;
	}

	if (complete) {
		for (i = 0; i < 16; i++)
			m_last[i] = msg[(n - 1) * 16 + i] ^ k1[i];
	} else {
		rem = len % 16;
		memset(m_last, 0, 16);
		for (i = 0; i < rem; i++)
			m_last[i] = msg[(n - 1) * 16 + i];
		m_last[rem] = 0x80;
		for (i = 0; i < 16; i++)
			m_last[i] ^= k2[i];
	}

	for (i = 0; i < n - 1; i++) {
		for (j = 0; j < 16; j++)
			y[j] = x[j] ^ msg[i * 16 + j];
		zx279133_aes128_encrypt_block(key, y, x);
	}
	for (j = 0; j < 16; j++)
		y[j] = x[j] ^ m_last[j];
	zx279133_aes128_encrypt_block(key, y, mac);

	memzero_explicit(l, sizeof(l));
	memzero_explicit(k1, sizeof(k1));
	memzero_explicit(k2, sizeof(k2));
	memzero_explicit(x, sizeof(x));
	memzero_explicit(y, sizeof(y));
	memzero_explicit(m_last, sizeof(m_last));
}

static void zx279133_pon_calc_ploam_mic_key(const u8 key[16],
					    const u8 ploam40[40], u8 dir,
					    u8 mic8[8])
{
	u8 buf[41], full_mac[16];

	buf[0] = dir;
	memcpy(&buf[1], ploam40, 40);
	zx279133_pon_aes_cmac(key, buf, 41, full_mac);
	memcpy(mic8, full_mac, 8);
	memzero_explicit(full_mac, sizeof(full_mac));
}

static void zx279133_pon_calc_ploam_mic(const u8 ploam40[40], u8 dir, u8 mic8[8])
{
	static const u8 def_key[16] = {
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	};

	zx279133_pon_calc_ploam_mic_key(def_key, ploam40, dir, mic8);
}

static void zx279133_pon_derive_keys_from_msk(struct zx279133_pon *pon,
					      const u8 msk[16],
					      bool from_omci_msk)
{
	static const u8 session_str[8] __nonstring = "SessionK";
	static const u8 omci_ik_str[16] __nonstring = "OMCIIntegrityKey";
	/* ITU-T G.987.3 §15.2 / OEM zte_xgpon.ko <generate_key>: omits second 'i' */
	static const u8 ploam_ik_str[16] __nonstring = "PLOAMIntegrtyKey";
	static const u8 kek_str[16] __nonstring = "KeyEncryptionKey";
	u8 sk[16], sk_in[24], new_oik[16], new_pik[16];
	uint ik_mode = READ_ONCE(omci_ik_mode);

	memcpy(&sk_in[0], pon->pon_sn_bytes, 8);
	memcpy(&sk_in[8], pon->pon_tag, 8);
	memcpy(&sk_in[16], session_str, 8);
	zx279133_pon_aes_cmac(msk, sk_in, 24, sk);

	zx279133_pon_aes_cmac(sk, omci_ik_str, 16, new_oik);
	zx279133_pon_aes_cmac(sk, ploam_ik_str, 16, new_pik);
	zx279133_pon_aes_cmac(sk, kek_str, 16, pon->kek);

	spin_lock_bh(&pon->omci_tx_lock);
	if (from_omci_msk && pon->keys_derived) {
		memcpy(pon->prev_omci_ik, pon->omci_ik, 16);
		pon->has_prev_omci_ik = true;
		memcpy(pon->alt_ploam_ik, new_pik, 16);
		if (ik_mode == ZTE_PON_IK_AFTER_NEXT_TX) {
			memcpy(pon->pending_omci_ik, new_oik, 16);
			pon->omci_ik_defer_pkts = 1;
		} else if (ik_mode == ZTE_PON_IK_AFTER_TWO_TX) {
			memcpy(pon->pending_omci_ik, new_oik, 16);
			pon->omci_ik_defer_pkts = 2;
		} else {
			memcpy(pon->omci_ik, new_oik, 16);
			memcpy(pon->ploam_ik, new_pik, 16);
			pon->omci_ik_defer_pkts = 0;
		}
	} else {
		memcpy(pon->omci_ik, new_oik, 16);
		memcpy(pon->ploam_ik, new_pik, 16);
		memcpy(pon->alt_ploam_ik, new_pik, 16);
		pon->has_prev_omci_ik = false;
		pon->omci_ik_defer_pkts = 0;
	}
	pon->keys_derived = true;
	spin_unlock_bh(&pon->omci_tx_lock);

	memzero_explicit(sk, sizeof(sk));
	memzero_explicit(sk_in, sizeof(sk_in));
	memzero_explicit(new_oik, sizeof(new_oik));
	memzero_explicit(new_pik, sizeof(new_pik));
}

static void zx279133_pon_derive_keys(struct zx279133_pon *pon)
{
	static const u8 def_key[16] = {
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	};
	static const u8 session_str[8] __nonstring = "SessionK";
	static const u8 omci_ik_str[16] __nonstring = "OMCIIntegrityKey";
	/* ITU-T G.987.3 §15.2 / OEM zte_xgpon.ko <generate_key>: omits second 'i' */
	static const u8 ploam_ik_str[16] __nonstring = "PLOAMIntegrtyKey";
	static const u8 kek_str[16] __nonstring = "KeyEncryptionKey";
	u8 msk[16], alt_msk[16], sk[16], sk_in[24];

	if (pon->has_custom_msk) {
		zx279133_pon_derive_keys_from_msk(pon, pon->custom_msk, true);
		return;
	}

	zx279133_pon_aes_cmac(def_key, pon->pon_regid_bytes, 36, msk);
	zx279133_pon_derive_keys_from_msk(pon, msk, false);

	if (pon->has_alt_msk) {
		zx279133_pon_aes_cmac(def_key, pon->alt_regid_bytes, 36,
				      alt_msk);
		memcpy(&sk_in[0], pon->pon_sn_bytes, 8);
		memcpy(&sk_in[8], pon->pon_tag, 8);
		memcpy(&sk_in[16], session_str, 8);
		zx279133_pon_aes_cmac(alt_msk, sk_in, 24, sk);
		zx279133_pon_aes_cmac(sk, omci_ik_str, 16, pon->alt_omci_ik);
		zx279133_pon_aes_cmac(sk, ploam_ik_str, 16,
				      pon->alt_ploam_ik_init);
		zx279133_pon_aes_cmac(sk, kek_str, 16, pon->alt_kek);
		memzero_explicit(alt_msk, sizeof(alt_msk));
		memzero_explicit(sk, sizeof(sk));
		memzero_explicit(sk_in, sizeof(sk_in));
	}

	memzero_explicit(msk, sizeof(msk));
}

static void zx279133_pon_calc_omci_mic_var(const u8 omci_ik[16], const u8 *pdu,
					   size_t pdu_len, u8 dir, u8 mic4[4])
{
	u8 zero[16] = { 0 };
	u8 l[16], k1[16], k2[16];
	u8 x[16] = { 0 }, y[16], m_last[16];
	size_t total_len = 1 + pdu_len;
	size_t n, i, j, rem;
	bool complete;

	zx279133_aes128_encrypt_block(omci_ik, zero, l);
	zx279133_aes_cmac_subkey(l, k1);
	zx279133_aes_cmac_subkey(k1, k2);

	n = (total_len + 15) / 16;
	complete = (total_len % 16) == 0;

	if (complete) {
		for (i = 0; i < 16; i++) {
			size_t idx = (n - 1) * 16 + i;
			u8 b = (idx == 0) ? dir : pdu[idx - 1];

			m_last[i] = b ^ k1[i];
		}
	} else {
		rem = total_len % 16;
		memset(m_last, 0, 16);
		for (i = 0; i < rem; i++) {
			size_t idx = (n - 1) * 16 + i;

			m_last[i] = (idx == 0) ? dir : pdu[idx - 1];
		}
		m_last[rem] = 0x80;
		for (i = 0; i < 16; i++)
			m_last[i] ^= k2[i];
	}

	for (i = 0; i < n - 1; i++) {
		for (j = 0; j < 16; j++) {
			size_t idx = i * 16 + j;
			u8 b = (idx == 0) ? dir : pdu[idx - 1];

			y[j] = x[j] ^ b;
		}
		zx279133_aes128_encrypt_block(omci_ik, y, x);
	}
	for (j = 0; j < 16; j++)
		y[j] = x[j] ^ m_last[j];
	zx279133_aes128_encrypt_block(omci_ik, y, l);
	memcpy(mic4, l, 4);

	memzero_explicit(l, sizeof(l));
	memzero_explicit(k1, sizeof(k1));
	memzero_explicit(k2, sizeof(k2));
	memzero_explicit(x, sizeof(x));
	memzero_explicit(y, sizeof(y));
	memzero_explicit(m_last, sizeof(m_last));
}

static u8 zx279133_hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return 0;
}

static void zx279133_pon_bump_state_seq(struct zx279133_pon *pon)
{
	WRITE_ONCE(pon->state_seq, READ_ONCE(pon->state_seq) + 1U);
	wake_up_interruptible_all(&g_zte_pon_waitq);
}

static const char *const zx279133_pon_gate_clk_names[ZX279133_PON_NUM_GATE_CLKS] = {
	"serdes-pclk",
	"idm-aclk",
	"tm-aclk",
	"pclk",
	"gate-b4",
	"gate-b6",
	"smac-wclk",
	"gate-b8",
	"gate-b9",
	"woe1-wclk",
	"gate-b11",
	"mac-wclk",
};

static bool zx279133_pon_serdes_mmio_ready(struct zx279133_pon *pon)
{
	return pon && pon->pon_serdes_base &&
	       READ_ONCE(pon->clks_enabled) &&
	       READ_ONCE(pon->serdes_resets_deasserted);
}

static int zx279133_pon_serdes_resets_deassert(struct zx279133_pon *pon)
{
	int ret;

	ret = reset_control_acquire(pon->rst_serdes);
	if (ret)
		return ret;
	ret = reset_control_acquire(pon->rst_serdes_apb);
	if (ret) {
		reset_control_release(pon->rst_serdes);
		return ret;
	}
	ret = reset_control_deassert(pon->rst_serdes);
	if (!ret)
		ret = reset_control_deassert(pon->rst_serdes_apb);
	reset_control_release(pon->rst_serdes_apb);
	reset_control_release(pon->rst_serdes);
	if (!ret)
		WRITE_ONCE(pon->serdes_resets_deasserted, true);
	return ret;
}

static int zx279133_pon_serdes_resets_pulse(struct zx279133_pon *pon,
					    unsigned long min_us,
					    unsigned long max_us)
{
	int ret;

	ret = reset_control_acquire(pon->rst_serdes);
	if (ret)
		return ret;
	ret = reset_control_acquire(pon->rst_serdes_apb);
	if (ret) {
		reset_control_release(pon->rst_serdes);
		return ret;
	}
	WRITE_ONCE(pon->serdes_resets_deasserted, false);
	ret = reset_control_assert(pon->rst_serdes);
	if (!ret)
		ret = reset_control_assert(pon->rst_serdes_apb);
	if (ret)
		goto out_release;
	usleep_range(min_us, max_us);
	ret = reset_control_deassert(pon->rst_serdes);
	if (!ret)
		ret = reset_control_deassert(pon->rst_serdes_apb);
	if (!ret) {
		WRITE_ONCE(pon->serdes_resets_deasserted, true);
		usleep_range(min_us, max_us);
	}
out_release:
	reset_control_release(pon->rst_serdes_apb);
	reset_control_release(pon->rst_serdes);
	return ret;
}

static bool zx279133_pon_optical_rx_present(struct zx279133_pon *pon)
{
	int opsd;

	if (!pon)
		return false;

	opsd = zx279133_pon_ops_get_opsd();
	if (opsd >= 0)
		return opsd > 0;

	if (zx279133_pon_serdes_mmio_ready(pon)) {
		u32 rx_stat = readl(pon->pon_serdes_base + 0xe4);

		return rx_stat != 0xffffffffU && !(rx_stat & BIT(0));
	}
	return false;
}

static bool zx279133_pon_activation_allowed(const struct zx279133_pon *pon)
{
	if (!pon || pon->disabled || pon->stopping)
		return false;
	if (!pon->defer_tx_until_configured)
		return true;
	if (pon->user_configured)
		return true;
	if (zx279133_pon_mode_is_epon(pon->pon_mode))
		return pon->pon_initialized;
	return pon->pon_sn[0] != '\0';
}

static u32 zx279133_pon_target_irq_mask(const struct zx279133_pon *pon)
{
	u32 mask = 0;

	if (!pon || pon->stopping || pon->disabled || pon->reinit_in_progress ||
	    !pon->pon_initialized || pon->loopback_o5 ||
	    !zx279133_pon_activation_allowed(pon))
		return 0;

	switch (pon->pon_mode) {
	case ZTE_PON_MODE_XGPON:
	case ZTE_PON_MODE_XGSPON:
		mask = ZX279133_PON_IRQ_XGMAC;
		if (READ_ONCE(omci_rx_mode))
			mask |= ZX279133_PON_IRQ_PON_LP;
		break;
	case ZTE_PON_MODE_GPON:
		mask = ZX279133_PON_IRQ_GPON;
		if (READ_ONCE(omci_rx_mode))
			mask |= ZX279133_PON_IRQ_PON_LP;
		break;
	case ZTE_PON_MODE_10GEPON_SYM:
		mask = ZX279133_PON_IRQ_XEUMAC | ZX279133_PON_IRQ_XEDMAC;
		break;
	case ZTE_PON_MODE_10GEPON_ASYM:
		mask = ZX279133_PON_IRQ_EPON | ZX279133_PON_IRQ_XEDMAC;
		break;
	case ZTE_PON_MODE_EPON:
		mask = ZX279133_PON_IRQ_EPON;
		break;
	default:
		break;
	}
	return mask;
}

static void zx279133_pon_apply_irq_mask(struct zx279133_pon *pon)
{
	unsigned long flags;
	u32 enable_bits;

	if (!pon || !pon->pon_base)
		return;

	spin_lock_irqsave(&pon->irq_lock, flags);
	enable_bits = zx279133_pon_target_irq_mask(pon);
	pon->irq_enable_mask = enable_bits;
	writel(~enable_bits, pon->pon_base + 0x44);
	spin_unlock_irqrestore(&pon->irq_lock, flags);
}

static void zx279133_pon_record_omci_cap(struct zx279133_pon *pon,
					 const u8 *pdu, size_t len,
					 u8 dir, u8 mic_ok)
{
	struct zte_pon_omci_cap_entry *ent;
	unsigned long flags;
	size_t copy_len = min_t(size_t, len, sizeof(ent->pdu));

	spin_lock_irqsave(&pon->omci_rx_q_lock, flags);
	ent = &pon->cap_ring[pon->cap_head];
	memset(ent, 0, sizeof(*ent));
	ent->mono_ns = ktime_get_ns();
	ent->len = (u16)min_t(size_t, len, 0xffffU);
	ent->dir = dir;
	ent->mic_ok = mic_ok;
	memcpy(ent->pdu, pdu, copy_len);
	pon->cap_head = (pon->cap_head + 1U) % ZTE_PON_OMCI_CAP_RING_SIZE;
	if (pon->cap_count < ZTE_PON_OMCI_CAP_RING_SIZE)
		pon->cap_count++;
	pon->cap_total++;
	spin_unlock_irqrestore(&pon->omci_rx_q_lock, flags);
}

static void zx279133_pon_flush_rx_ring(struct zx279133_pon *pon)
{
	unsigned long flags;

	spin_lock_irqsave(&pon->omci_rx_q_lock, flags);
	pon->rx_head = 0;
	pon->rx_tail = 0;
	pon->rx_count = 0;
	spin_unlock_irqrestore(&pon->omci_rx_q_lock, flags);
}

/*
 * Strict eye-safe laser power gate:
 * NEVER enables txp-gpios or clears BOSA SOFT_TX_DIS unless:
 *   1. caller requests enable == true,
 *   2. PON MAC is initialized and NOT disabled / emergency_stop / loopback_o5,
 *   3. defer_tx_until_configured is satisfied (explicitly configured), AND
 *   4. real optical RX signal is detected (no emission into open fiber port!).
 */
static void zx279133_pon_set_tx_power(struct zx279133_pon *pon, bool enable)
{
	if (!pon)
		return;

	if (enable) {
		if (!pon->pon_initialized || pon->disabled ||
		    pon->emergency_stop || pon->loopback_o5)
			enable = false;
		else if (pon->defer_tx_until_configured &&
			 !zx279133_pon_activation_allowed(pon))
			enable = false;
		else if (!zx279133_pon_optical_rx_present(pon))
			enable = false;
	}

	if (pon->tx_power_configured && pon->tx_enabled == enable)
		return;

	if (!pon->keep_txp_gpio_mux)
		(void)pinctrl_select_default_state(pon->dev);

	if (!enable) {
		(void)zx279133_bosa_set_tx_enable(false);
		if (pon->txp)
			gpiod_set_value_cansleep(pon->txp, 0);
	} else {
		if (pon->txp)
			gpiod_set_value_cansleep(pon->txp, 1);
		(void)zx279133_bosa_set_tx_enable(true);
	}

	pon->tx_enabled = enable;
	pon->tx_power_configured = true;
}

static int zx279133_pon_clk_enable(struct zx279133_pon *pon, bool enable_tx)
{
	int ret;

	if (enable_tx && !pon->disabled && !pon->emergency_stop && !pon->tx_enabled)
		zx279133_pon_set_tx_power(pon, true);

	ret = clk_set_parent(pon->wclk0_mux, pon->clk_pon_125m);
	if (ret)
		dev_warn(pon->dev, "failed to select wclk0_mux parent: %d\n", ret);
	ret = clk_set_parent(pon->wclk1_mux, pon->clk_pon_125m);
	if (ret)
		dev_warn(pon->dev, "failed to select wclk1_mux parent: %d\n", ret);

	if (!pon->clks_enabled) {
		ret = clk_bulk_prepare_enable(ZX279133_PON_NUM_GATE_CLKS,
					      pon->gate_clks);
		if (ret) {
			dev_err(pon->dev, "failed to enable PON gate clocks: %d\n",
				ret);
			return ret;
		}
		WRITE_ONCE(pon->clks_enabled, true);
	}

	ret = reset_control_deassert(pon->rst_mac);
	if (ret)
		dev_warn(pon->dev, "failed to deassert PON MAC reset: %d\n", ret);

	ret = zx279133_pon_serdes_resets_deassert(pon);
	if (ret)
		dev_warn(pon->dev, "failed to deassert PON SerDes resets: %d\n", ret);

	usleep_range(20, 40);
	return 0;
}

static void zx279133_pon_update_sn_mic(struct zx279133_pon *pon)
{
	u8 msg[40];
	u8 mic[8];
	u32 val, delay = get_random_u32_below(0x1d28f);
	u8 extension = (pon->pon_mode == ZTE_PON_MODE_XGSPON) ? 3 : 0;

	writel(delay, pon->pon_base + 0x5940c);
	writel((pon->pon_mode == ZTE_PON_MODE_XGPON) ? 0x2a86 : 0xaa18,
	       pon->pon_base + 0x59408);
	writel((pon->pon_mode == ZTE_PON_MODE_XGPON) ? 0x20 : 0x05,
	       pon->pon_base + 0x5a238);

	if (pon->pon_mode == ZTE_PON_MODE_XGSPON) {
		u32 cor4 = readl(pon->pon_base + 0x58430);

		writel(cor4, pon->pon_base + 0x598e4);
		writel(0, pon->pon_base + 0x598e8);
	}

	memset(msg, 0, sizeof(msg));
	msg[0] = 0x03;
	msg[1] = 0xff;
	msg[2] = 0x01;
	msg[3] = 0x00;
	memcpy(&msg[4], pon->pon_sn_bytes, 8);
	put_unaligned_be32(delay, &msg[12]);
	msg[36] = extension;

	zx279133_pon_calc_ploam_mic(msg, 0x02, mic);
	writel(get_unaligned_be32(&mic[0]), pon->pon_base + 0x598f8);
	writel(get_unaligned_be32(&mic[4]), pon->pon_base + 0x598fc);

	val = readl(pon->pon_base + 0x598f4);
	val = (val & 0x00ffffff) | ((u32)extension << 24);
	writel(val, pon->pon_base + 0x598f4);

	val = readl(pon->pon_base + 0x59844);
	writel(val | BIT(0), pon->pon_base + 0x59844);
	pon->sn_burst_armed = true;
}

static void zx279133_pon_update_reg_mic(struct zx279133_pon *pon, u8 seq_no)
{
	u8 msg[40];
	u8 mic[8];

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->pon_onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x02;
	msg[3] = seq_no;
	memcpy(&msg[4], pon->pon_regid_bytes, 36);

	zx279133_pon_calc_ploam_mic(msg, 0x02, mic);
	writel(get_unaligned_be32(&mic[0]), pon->pon_base + 0x59878);
	writel(get_unaligned_be32(&mic[4]), pon->pon_base + 0x5987c);
}

static void zx279133_pon_update_ack_mic(struct zx279133_pon *pon, u8 seq_no)
{
	u8 msg[40];
	u8 mic[8];
	u32 val;

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->pon_onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x09;
	msg[3] = seq_no;

	if (pon->keys_derived)
		zx279133_pon_calc_ploam_mic_key(pon->ploam_ik, msg, 0x02, mic);
	else
		zx279133_pon_calc_ploam_mic(msg, 0x02, mic);
	writel(get_unaligned_be32(&mic[0]), pon->pon_base + 0x5984c);
	writel(get_unaligned_be32(&mic[4]), pon->pon_base + 0x59850);

	val = readl(pon->pon_base + 0x59844);
	writel(val | BIT(1), pon->pon_base + 0x59844);
}

static void zx279133_pon_send_ploam(struct zx279133_pon *pon, u8 msg[48])
{
	unsigned int i;
	u32 busy = 0;

	if (msg[2] != 0x01 && msg[2] != 0x02 && pon->keys_derived)
		zx279133_pon_calc_ploam_mic_key(pon->ploam_ik, msg, 0x02, &msg[40]);
	else
		zx279133_pon_calc_ploam_mic(msg, 0x02, &msg[40]);
	if (readl_poll_timeout_atomic(pon->pon_base + 0x59908, busy,
				      !(busy & BIT(0)), 2, 200))
		return;
	for (i = 0; i < 12; i++)
		writel(get_unaligned_be32(&msg[i * 4]),
		       pon->pon_base + 0x59b08 + i * 4);
	writel(1, pon->pon_base + 0x59908);
	pon->pon_ploam_tx_cnt++;
}

static void zx279133_pon_send_ack(struct zx279133_pon *pon, u8 seq_no)
{
	u8 msg[48];

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->pon_onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x09;
	msg[3] = seq_no;
	zx279133_pon_send_ploam(pon, msg);
}

static void zx279133_pon_send_registration(struct zx279133_pon *pon, u8 seq_no)
{
	u8 msg[48];

	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->pon_onu_id & 0x3ff, &msg[0]);
	msg[2] = 0x02;
	msg[3] = seq_no;
	memcpy(&msg[4], pon->pon_regid_bytes, 36);
	zx279133_pon_send_ploam(pon, msg);
	memzero_explicit(msg, sizeof(msg));
}

static void zx279133_pon_write_uc_key(struct zx279133_pon *pon,
				      u8 key_idx, const u8 key[16])
{
	unsigned int i;
	u32 ctrl = 0;

	readl_poll_timeout_atomic(pon->pon_base + 0x58c60, ctrl,
				  !(ctrl & BIT(29)), 2, 200);
	for (i = 0; i < 4; i++)
		writel(get_unaligned_be32(&key[i * 4]),
		       pon->pon_base + 0x58c50 + i * 4);
	ctrl = (ctrl & ~GENMASK(31, 30)) | (((u32)(key_idx & 0x3)) << 30) | BIT(29);
	writel(ctrl, pon->pon_base + 0x58c60);
	readl_poll_timeout_atomic(pon->pon_base + 0x58c60, ctrl,
				  !(ctrl & (BIT(29) | BIT(0))), 2, 200);
}

static void zx279133_pon_write_ugem_key(struct zx279133_pon *pon,
					u8 key_idx, const u8 key[16])
{
	static const u32 offs[4] = { 0x5a0ac, 0x5a0a8, 0x5a0a4, 0x5a0a0 };
	unsigned int i;
	u32 ctrl;

	ctrl = readl(pon->pon_base + 0x5a040) & ~BIT(2);
	writel(ctrl, pon->pon_base + 0x5a040);
	for (i = 0; i < 4; i++)
		writel(get_unaligned_be32(&key[i * 4]), pon->pon_base + offs[i]);
	ctrl = (ctrl & ~0x3U) | BIT(2) | (key_idx & 0x3U);
	writel(ctrl, pon->pon_base + 0x5a040);
}

static void zx279133_pon_ugem_write(struct zx279133_pon *pon, u16 gem_port,
				    bool aes_en);

static void zx279133_pon_handle_key_control(struct zx279133_pon *pon,
					    const u8 req[48])
{
	/*
	 * ITU-T G.987.3 §13.3.3.1 & OEM zte_xgpon.ko send_key_confirm @ 0xdb20:
	 * 16-byte ASCII "3141592653589793" (0x33313431353932363533353839373933).
	 */
	static const u8 key_name_pad[16] = {
		'3', '1', '4', '1', '5', '9', '2', '6',
		'5', '3', '5', '8', '9', '7', '9', '3',
	};
	u8 seq_no = req[3];
	u8 ctrl_flag = req[5];
	u8 key_idx = req[6] & 0x3;
	u8 rep[48];

	pon->key_ctrl_rx_cnt++;
	dev_info_ratelimited(pon->dev,
			     "SG351 PON: PLOAM Key_Control flag=%u key_idx=%u seq=%u\n",
			     ctrl_flag, key_idx, seq_no);
	if (key_idx == 0)
		key_idx = 1;

	memset(rep, 0, sizeof(rep));
	put_unaligned_be16(pon->pon_onu_id & 0x3ff, &rep[0]);
	rep[2] = 0x05; /* Key_Report */
	rep[3] = seq_no;
	rep[5] = key_idx;

	if (ctrl_flag == 0) {
		if (!pon->uc_key_valid[key_idx] ||
		    pon->uc_key_seq[key_idx] != seq_no) {
			get_random_bytes(pon->uc_key[key_idx], 16);
			pon->uc_key_seq[key_idx] = seq_no;
			pon->uc_key_valid[key_idx] = true;
			zx279133_pon_write_uc_key(pon, key_idx,
						  pon->uc_key[key_idx]);
		}
		rep[4] = 0x00;
		if (pon->keys_derived)
			zx279133_aes128_encrypt_block(pon->kek,
						      pon->uc_key[key_idx],
						      &rep[8]);
		else
			memcpy(&rep[8], pon->uc_key[key_idx], 16);
		zx279133_pon_send_ploam(pon, rep);
		pon->key_report_tx_cnt++;
	} else if (ctrl_flag == 1) {
		unsigned int i;
		u8 name_in[32];

		if (!pon->uc_key_valid[key_idx]) {
			get_random_bytes(pon->uc_key[key_idx], 16);
			pon->uc_key_seq[key_idx] = seq_no;
			pon->uc_key_valid[key_idx] = true;
			zx279133_pon_write_uc_key(pon, key_idx,
						  pon->uc_key[key_idx]);
		}
		zx279133_pon_write_ugem_key(pon, key_idx, pon->uc_key[key_idx]);
		for (i = 0; i < pon->flow_count; i++) {
			if (!pon->flows[i].multicast && pon->flows[i].aes_enable)
				zx279133_pon_ugem_write(pon,
							pon->flows[i].gem_id,
							true);
		}
		rep[4] = 0x01;
		memcpy(&name_in[0], pon->uc_key[key_idx], 16);
		memcpy(&name_in[16], key_name_pad, 16);
		if (pon->keys_derived)
			zx279133_pon_aes_cmac(pon->kek, name_in, 32, &rep[8]);
		else
			memcpy(&rep[8], pon->uc_key[key_idx], 16);
		memzero_explicit(name_in, sizeof(name_in));
		zx279133_pon_send_ploam(pon, rep);
		pon->key_report_tx_cnt++;
	}
	memzero_explicit(rep, sizeof(rep));
}

static void zx279133_pon_set_eqd(struct zx279133_pon *pon, u32 eqd, u8 flag)
{
	u32 mac_mode = readl(pon->pon_base + 0x18) & 0x7;
	u32 reg;

	if (!(flag & BIT(0))) {
		if (flag & BIT(1))
			eqd = (pon->pon_eqd > eqd) ? (pon->pon_eqd - eqd) : 0;
		else
			eqd = pon->pon_eqd + eqd;
	}
	pon->pon_eqd = eqd;

	if (mac_mode == 3) {
		u32 w3 = eqd >> 3;
		u32 word_off = w3 % 0x97e0;
		u32 frame_off = eqd / 0x4bf00;
		u32 bit_off = eqd & 0x7;

		reg = (word_off & 0x3ffff) |
		      ((frame_off & 0x1f) << 18) |
		      ((bit_off & 0x7) << 23);
	} else {
		u32 w0 = eqd << 2;
		u32 w4 = w0 >> 3;
		u32 word_off = w4 % 0x25f80;
		u32 frame_off = w0 / 0x12fc00;
		u32 bit_off = (eqd & 0x1) << 2;

		reg = (word_off & 0x3ffff) |
		      ((frame_off & 0x1f) << 18) |
		      ((bit_off & 0x7) << 23);
	}
	writel(reg, pon->pon_base + 0x59410);
}

static void zx279133_pon_set_profile(struct zx279133_pon *pon, const u8 msg[48])
{
	u8 prof_idx = msg[4] & 0x3;
	u8 fec_ind = msg[5] & 0x1;
	u8 delim_len = msg[6] & 0xf;
	u8 pream_len = msg[15] & 0xf;
	u8 pream_rep = msg[16];
	u8 pream[8] = { 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa };
	u8 delim[8] = { 0xa5, 0x66, 0x79, 0xe0, 0xa5, 0x66, 0x79, 0xe0 };
	u32 val, ctrl, base_off;
	unsigned int shift = prof_idx * 2;

	if (pream_len == 0 || pream_len > 8 || delim_len > 8)
		return;

	if (pon->pon_mode == ZTE_PON_MODE_XGPON)
		pream_rep &= 0x1f;

	memcpy(delim, &msg[7], min_t(size_t, delim_len, 8));
	memcpy(pream, &msg[17], min_t(size_t, pream_len, 8));
	memcpy(pon->pon_tag, &msg[25], 8);
	zx279133_pon_derive_keys(pon);

	val = readl(pon->pon_base + 0x59428);
	val &= ~(3U << shift);
	val |= (1U | ((u32)fec_ind << 1)) << shift;
	writel(val, pon->pon_base + 0x59428);

	ctrl = (pream_len & 0xf) | ((u32)(delim_len & 0xf) << 8) |
	       ((u32)pream_rep << 16);
	base_off = 0x59880 + (u32)prof_idx * 0x14;
	writel(ctrl, pon->pon_base + base_off);
	writel(get_unaligned_be32(&pream[0]), pon->pon_base + base_off + 0x04);
	writel(get_unaligned_be32(&pream[4]), pon->pon_base + base_off + 0x08);
	writel(get_unaligned_be32(&delim[0]), pon->pon_base + base_off + 0x0c);
	writel(get_unaligned_be32(&delim[4]), pon->pon_base + base_off + 0x10);
}

static void zx279133_pon_set_sn_alloc_en(struct zx279133_pon *pon, bool en)
{
	u32 val;

	if (pon->pon_mode == ZTE_PON_MODE_XGSPON) {
		val = readl(pon->pon_base + 0x594b4);
		val = (val & 0x0000ffff) | ((en ? (BIT(14) | 0x3fe) : 0x3fe) << 16);
		writel(val, pon->pon_base + 0x594b4);

		val = readl(pon->pon_base + 0x594b8);
		val = (val & 0x0000ffff) | ((en ? (BIT(14) | 0x3fe) : 0x3fe) << 16);
		writel(val, pon->pon_base + 0x594b8);
	} else {
		val = readl(pon->pon_base + 0x594b4);
		val = (val & 0x0000ffff) | ((en ? (BIT(14) | 0x3ff) : 0x3ff) << 16);
		writel(val, pon->pon_base + 0x594b4);
	}
}

static void zx279133_pon_set_upstream(struct zx279133_pon *pon, bool enable)
{
	u32 val = readl(pon->pon_base + 0x59800);

	if (enable)
		val = (val | BIT(1)) & ~(BIT(0) | BIT(3));
	else
		val = (val | BIT(0)) & ~BIT(1);
	writel(val, pon->pon_base + 0x59800);
}

static void zx279133_pon_set_state(struct zx279133_pon *pon, u8 state, u16 onu_id)
{
	bool o5_ready = (state >= 4 && state <= 5 &&
			 !pon->disabled && !pon->emergency_stop);
	u16 clean_id = onu_id & 0x3ffU;
	bool id_changed = (pon->pon_onu_id != clean_id);
	bool changed = (pon->pon_onu_state != state || id_changed);
	bool o5_flipped = false;
	u32 val;

	pon->pon_onu_state = state;
	pon->pon_onu_id = clean_id;
	if (READ_ONCE(pon->o5_notified) != o5_ready) {
		WRITE_ONCE(pon->o5_notified, o5_ready);
		o5_flipped = true;
	}

	if (pon->pon_mode == ZTE_PON_MODE_XGPON ||
	    pon->pon_mode == ZTE_PON_MODE_XGSPON) {
		val = readl(pon->pon_base + 0x59400);
		val &= ~((0x3ffU << 16) | 0x1fU);
		val |= ((u32)clean_id << 16) | (state & 0x1fU);
		writel(val, pon->pon_base + 0x59400);
	} else if (pon->pon_mode == ZTE_PON_MODE_GPON) {
		u32 gpon_id = clean_id < 0xfeU ? clean_id : 0xffU;

		val = readl(pon->pon_base + 0x94000);
		val &= ~((0xffU << 16) | 0x7U);
		val |= (gpon_id << 16) | (state & 0x7U);
		writel(val, pon->pon_base + 0x94000);
	}

	if (state == 5) {
		val = readl(pon->pon_base + 0x24);
		writel((val & ~BIT(0)) | BIT(16), pon->pon_base + 0x24);
		pon->next_o5_wd_jiffies = jiffies + msecs_to_jiffies(200);
	} else if (!zx279133_pon_mode_is_epon(pon->pon_mode)) {
		/*
		 * OEM zte_xeaspon.ko / zte_epon.ko / zte_xespon.ko write
		 * pon_base+0x24 = 0xc9/0xc8 once at cold init and 0x100c8 on
		 * online, and NEVER clear BIT(16) on EPON offline (clearing
		 * BIT(16) after BIT(0) is 0 leaves illegal 0x000000c8 and
		 * freezes 10G-EPON Asym EMAC MPCP RegReq).
		 */
		val = readl(pon->pon_base + 0x24);
		writel(val & ~BIT(16), pon->pon_base + 0x24);
	}

	zx279133_pon_apply_irq_mask(pon);
	zx279133_pon_sync_carriers(pon);
	if (((id_changed && !o5_flipped && o5_ready) ||
	     (o5_flipped && !o5_ready)) && zx279133_pon_ops_hw_prepared())
		zx279133_pon_ops_flush_offload();
	if (changed)
		zx279133_pon_bump_state_seq(pon);
}

static void zx279133_pon_cam_write(struct zx279133_pon *pon, u16 gem_port,
				   u32 attr);
static void zx279133_pon_write_tcont(struct zx279133_pon *pon,
				     unsigned int tcont_idx,
				     u16 alloc_id, bool enable);
static void zx279133_pon_read_ugem_tx_cnt(struct zx279133_pon *pon,
					  u16 gem_port, u32 *bytes, u32 *pkts);

static inline bool zx279133_pon_mode_is_lp(uint mode)
{
	return mode == 2 || mode == 3 || mode == 4;
}

static inline unsigned int zx279133_pon_max_data_tconts(u8 mode)
{
	switch (mode) {
	case ZTE_PON_MODE_10GEPON_ASYM:
	case ZTE_PON_MODE_10GEPON_SYM:
	case ZTE_PON_MODE_XGPON:
	case ZTE_PON_MODE_XGSPON:
		return 7U;
	default:
		return 15U;
	}
}

static void zx279133_pon_reset_activation(struct zx279133_pon *pon)
{
	bool xgmac = (pon->pon_mode == ZTE_PON_MODE_XGPON ||
		      pon->pon_mode == ZTE_PON_MODE_XGSPON);
	unsigned int idx;

	if (!pon->defer_tx_until_configured || pon->tx_enabled)
		zx279133_pon_set_tx_power(pon, !pon->disabled && !pon->emergency_stop);
	if (xgmac) {
		zx279133_pon_set_upstream(pon, false);
		zx279133_pon_set_sn_alloc_en(pon, !pon->emergency_stop &&
					     !!pon->pon_sn[0]);
	}
	if (pon->pon_onu_id < 0x3fe) {
		pon->last_omcc_onu_id = pon->pon_onu_id;
		if (xgmac)
			zx279133_pon_read_ugem_tx_cnt(pon, pon->pon_onu_id,
						      &pon->last_ugem_c4,
						      &pon->last_ugem_c8);
		zx279133_pon_cam_write(pon, pon->pon_onu_id, 0);
		zx279133_pon_ugem_write(pon, pon->pon_onu_id, false);
	}
	for (idx = 0; idx < pon->flow_count; idx++) {
		u16 old_gem = pon->flows[idx].gem_id;

		if (!xgmac || (old_gem != 0x3fe && old_gem != 0x3ff)) {
			zx279133_pon_cam_write(pon, old_gem, 0);
			zx279133_pon_ugem_write(pon, old_gem, false);
		}
	}
	if (xgmac) {
		writel(0, pon->pon_base + 0x59200);
		writel(readl(pon->pon_base + 0x5a040) & ~BIT(2),
		       pon->pon_base + 0x5a040);
		writel(0, pon->pon_base + 0x59410);
	} else if (pon->pon_mode == ZTE_PON_MODE_GPON) {
		writel(0, pon->pon_base + 0x90000);
		writel(0, pon->pon_base + 0x94014);
	} else if (zx279133_pon_mode_is_epon(pon->pon_mode) && pon->pon_base) {
		u32 llid_reg_off = (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM) ?
				   0x1c0008U : 0x180004U;
		unsigned int wait_i;

		/*
		 * OEM zte_xeaspon.ko / zte_epon.ko / zte_xespon.ko:
		 * Hardware LLID0 deregistration requires clearing the LLID0
		 * enable bit (0x180004 BIT(0) for 1G/10G-Asym, 0x1c0008 BIT(0)
		 * for 10G-Sym). On 10G-Asym, quiesce USCH Q0..Q7 & flush flows
		 * before asserting 0x180370 = 1 so active upstream traffic
		 * cannot wedge UOPC FIFO 0 -> EMAC TX.
		 */
		if (pon->pon_mode == ZTE_PON_MODE_10GEPON_ASYM &&
		    (pon->pon_onu_state > 1 || READ_ONCE(pon->service_ready))) {
			zx279133_pon_epon_usch_quiesce(pon, true);
			if (zx279133_pon_ops_hw_prepared())
				zx279133_pon_ops_flush_offload();
			writel(1U, pon->pon_base + 0x180370);
			writel(0x50U, pon->pon_base + 0x180368);
		}
		writel(readl(pon->pon_base + llid_reg_off) & ~BIT(0),
		       pon->pon_base + llid_reg_off);
		for (wait_i = 0; wait_i < 40; wait_i++) {
			if (!((readl(pon->pon_base + llid_reg_off) >> 8) & 0xffU))
				break;
			udelay(500);
		}
		zx279133_pon_epon_random_delay(pon);
		if (zx279133_pon_ops_hw_prepared())
			zx279133_pon_ops_flush_offload();
	}
	for (idx = 0; idx <= 15; idx++)
		zx279133_pon_write_tcont(pon, idx, 0, false);
	pon->pon_eqd = 0;
	pon->ranging_deadline = 0;
	pon->omci_configured_onu_id = 0x3ff;
	pon->omci_mic_verified = false;
	pon->has_custom_msk = false;
	pon->has_prev_omci_ik = false;
	pon->omci_ik_defer_pkts = 0;
	spin_lock_bh(&pon->omci_tx_lock);
	pon->regid_hw_sync_pending = false;
	spin_unlock_bh(&pon->omci_tx_lock);
	if (pon->keys_derived)
		zx279133_pon_derive_keys(pon);
	pon->omci_active_tx_path = 0;
	pon->o5_5949c_primed = false;
	WRITE_ONCE(pon->last_loid_auth_status, 0xff);
	memset(pon->uc_key_valid, 0, sizeof(pon->uc_key_valid));
	WRITE_ONCE(pon->service_ready, false);
	pon->last_assigned_alloc_id = 0;
	memset(pon->ploam_alloc_ids, 0, sizeof(pon->ploam_alloc_ids));
	WRITE_ONCE(pon->last_tx_ctrl, 0);
	pon->epon_assigned_llid = 0xffffU;
	pon->epon_churning_active = false;
	pon->epon_silence_until = 0;
	pon->epon_eop_err_cnt = 0;
	WRITE_ONCE(pon->epon_irq_offline, false);
	pon->epon_last_reg_ack_valid = false;
	pon->epon_last_reg_ack = 0;
	pon->epon_stall_last_rx = 0;
	pon->epon_stall_last_reg_req = 0;
	pon->epon_stall_last_disgate = 0;
	pon->epon_stall_since_jiffies = 0;
	if (pon->pon_base && !zx279133_pon_mode_is_epon(pon->pon_mode)) {
		void __iomem *lp = pon->pon_base + 0x280000;
		int i;

		spin_lock_bh(&pon->omci_fifo_lock);
		for (i = 0; i < 100; i++) {
			if ((readl(lp + 0x98) & 0xfff) == 0xaaa)
				break;
			udelay(2);
		}
		writel(zx279133_pon_mode_is_lp(READ_ONCE(omci_tx_mode)) ?
		       0x00000001 : 0x00000000, lp + 0x58);
		spin_unlock_bh(&pon->omci_fifo_lock);
	}
	spin_lock_bh(&pon->path_lock);
	pon->flow_count = 0;
	WRITE_ONCE(pon->has_vlan_rewrite, false);
	spin_unlock_bh(&pon->path_lock);
	zx279133_pon_flush_rx_ring(pon);
	WRITE_ONCE(pon->omcc_gem_id, 0x3ff);
	WRITE_ONCE(pon->tx_pon_control, ZX279133_PON_TX_IDLE);
	zx279133_pon_set_state(pon, pon->emergency_stop ? 7 : 1, 0x3ff);
}

static bool zx279133_pon_ds_synced(struct zx279133_pon *pon,
				   u32 *sync_reg_out, u32 rx_stat)
{
	u32 sync_reg, sf, fifo_stat;
	bool opt_ok = (rx_stat & (BIT(1) | BIT(0))) == BIT(1);
	bool sf_progressed;

	sync_reg = readl(pon->pon_base + 0x58414);
	if (sync_reg & BIT(4)) {
		writel(BIT(4), pon->pon_base + 0x58414);
		udelay(2);
		sync_reg = readl(pon->pon_base + 0x58414);
	}
	if (sync_reg_out)
		*sync_reg_out = sync_reg;

	sf = readl(pon->pon_base + 0x58424);
	sf_progressed = pon->sf_cnt_primed && (sf != pon->last_sf_cnt);
	pon->last_sf_cnt = sf;
	pon->sf_cnt_primed = true;

	if (!opt_ok)
		return false;
	if (!(sync_reg & BIT(4)))
		return true;

	fifo_stat = readl(pon->pon_base + 0x5851c);
	return sf_progressed || (fifo_stat & BIT(0));
}

static void zx279133_pon_poll_xgmac(struct zx279133_pon *pon)
{
	u32 sync_reg = 0, fifo_stat, val, rx_stat, irq_stat;
	bool ds_synced;
	int budget = 32;

	if (!pon->pon_initialized || !pon->pon_base || !pon->pon_serdes_base)
		return;
	if (pon->pon_mode != ZTE_PON_MODE_XGPON &&
	    pon->pon_mode != ZTE_PON_MODE_XGSPON)
		return;

	zx279133_pon_clk_enable(pon, true);
	rx_stat = readl(pon->pon_serdes_base + 0xe4);
	ds_synced = zx279133_pon_ds_synced(pon, &sync_reg, rx_stat);

	if (!ds_synced) {
		if (pon->pon_onu_state > 1 && !pon->emergency_stop)
			zx279133_pon_reset_activation(pon);
		return;
	}

	irq_stat = readl(pon->pon_base + 0x58010);
	if (irq_stat) {
		writel(irq_stat, pon->pon_base + 0x58010);
		if (irq_stat & BIT(3)) {
			pon->sn_burst_tx_cnt++;
			pon->pon_ploam_tx_cnt++;
			dev_info_ratelimited(pon->dev,
				"SG351 PON: Serial_Number_ONU burst transmitted (cnt=%u, irq=%#x)\n",
				pon->sn_burst_tx_cnt, irq_stat);
		} else if (irq_stat & BIT(4)) {
			pon->pon_ploam_tx_cnt++;
		}
	}

	if (pon->pon_onu_state == 4 && time_after_eq(jiffies, pon->ranging_deadline)) {
		pon->ranging_timeouts++;
		zx279133_pon_reset_activation(pon);
	}

	/*
	 * Wall-clock 200ms O5 stall recovery (zte_xgpon.ko @ 0x2680):
	 * sample 0x5949c every 200ms in O5; never false-trigger on rapid IRQ wakes.
	 */
	if (pon->pon_onu_state == 5) {
		if (time_after_eq(jiffies, pon->next_o5_wd_jiffies)) {
			u32 cur_5949c = readl(pon->pon_base + 0x5949c);

			pon->next_o5_wd_jiffies = jiffies + msecs_to_jiffies(200);
			if (pon->o5_5949c_primed &&
			    cur_5949c == pon->o5_last_5949c) {
				u32 up_v = readl(pon->pon_base + 0x59800);
				u32 dn_v = readl(pon->pon_base + 0x58400);

				writel(up_v & ~BIT(1), pon->pon_base + 0x59800);
				writel(up_v | BIT(1), pon->pon_base + 0x59800);
				writel(dn_v & ~BIT(0), pon->pon_base + 0x58400);
				writel(dn_v | BIT(0), pon->pon_base + 0x58400);
				pon->o5_stall_recoveries++;
			}
			pon->o5_last_5949c = cur_5949c;
			pon->o5_5949c_primed = true;
		}
	} else {
		pon->o5_5949c_primed = false;
	}

	if (pon->pon_onu_state == 1) {
		val = readl(pon->pon_base + 0x58400);
		writel(val | BIT(0), pon->pon_base + 0x58400);
		zx279133_pon_set_state(pon, 3, 0x3ff);
		zx279133_pon_update_sn_mic(pon);
		if (pon->pon_sn[0]) {
			zx279133_pon_set_tx_power(pon, true);
			zx279133_pon_set_upstream(pon, true);
			zx279133_pon_set_sn_alloc_en(pon, true);
		}
	}

	while (budget-- > 0) {
		u8 msg[48];
		u16 msg_onu_id;
		u8 msg_id, seq_no;
		unsigned int i;

		fifo_stat = readl(pon->pon_base + 0x5851c);
		if (!(fifo_stat & BIT(0)))
			break;

		for (i = 0; i < 12; i++) {
			u32 w = readl(pon->pon_base + 0x58520 + i * 4);

			put_unaligned_be32(w, &msg[i * 4]);
		}
		writel(0, pon->pon_base + 0x5851c);

		msg_onu_id = get_unaligned_be16(&msg[0]) & 0x3ff;
		msg_id = msg[2];
		seq_no = msg[3];
		pon->pon_ploam_rx_cnt++;
		pon->pon_last_ploam_id = msg_id;

		if (pon->emergency_stop && msg_id != 0x06)
			continue;

		switch (msg_id) {
		case 0x01: /* Burst_Profile */
			if (msg_onu_id != 0x3ff && msg_onu_id != 0x3fe &&
			    msg_onu_id != pon->pon_onu_id)
				break;
			zx279133_pon_set_profile(pon, msg);
			if (pon->pon_onu_state < 3) {
				zx279133_pon_set_state(pon, 3, 0x3ff);
				zx279133_pon_update_sn_mic(pon);
			} else if (pon->pon_onu_state == 3) {
				zx279133_pon_update_sn_mic(pon);
			} else if (pon->pon_onu_state == 5 &&
				   msg_onu_id == pon->pon_onu_id) {
				zx279133_pon_send_ack(pon, seq_no);
			}
			break;

		case 0x03: /* Assign_ONU-ID */
			if (pon->pon_onu_state == 3 && pon->tx_enabled &&
			    pon->pon_sn[0] &&
			    (msg_onu_id == 0x3ff || msg_onu_id == 0x3fe) &&
			    !memcmp(&msg[6], pon->pon_sn_bytes, 8)) {
				u16 new_id = get_unaligned_be16(&msg[4]);

				if (new_id >= 0x3fe)
					break;
				pon->pon_onu_id = new_id;
				zx279133_pon_update_reg_mic(pon, 0);
				zx279133_pon_update_ack_mic(pon, 0);

				zx279133_pon_write_tcont(pon, 0, new_id, true);
				zx279133_pon_cam_write(pon, new_id, 2);
				zx279133_pon_ugem_write(pon, new_id, false);
				writel(new_id, pon->pon_base + 0x59200);
				WRITE_ONCE(pon->omcc_gem_id, new_id);

				zx279133_pon_set_sn_alloc_en(pon, false);
				zx279133_pon_set_state(pon, 4, new_id);
				pon->ranging_deadline = jiffies + msecs_to_jiffies(10000);
				dev_info(pon->dev,
					 "SG351 PON: Assigned ONU-ID %u, state -> O4\n",
					 new_id);
			}
			break;

		case 0x04: /* Ranging_Time */
			if ((pon->pon_onu_state == 5 ||
			     (pon->pon_onu_state == 4 && (msg[4] & BIT(0)))) &&
			    msg_onu_id == pon->pon_onu_id) {
				u32 eqd = get_unaligned_be32(&msg[5]);

				zx279133_pon_set_eqd(pon, eqd, msg[4]);
				zx279133_pon_update_ack_mic(pon, seq_no);
				zx279133_pon_send_ack(pon, seq_no);
				if (pon->pon_onu_state != 5) {
					zx279133_pon_init_omci_fifo(pon);
					zx279133_pon_set_state(pon, 5,
							       pon->pon_onu_id);
					dev_info(pon->dev,
						 "SG351 PON: Ranging EqD=%u complete, state -> O5\n",
						 eqd);
				}
			}
			break;

		case 0x09: /* Request_Registration */
			if (pon->pon_onu_state == 5 && msg_onu_id == pon->pon_onu_id) {
				zx279133_pon_update_reg_mic(pon, seq_no);
				zx279133_pon_send_registration(pon, seq_no);
			}
			break;

		case 0x0a: /* Assign_Alloc-ID */
			if (pon->pon_onu_state == 5 && msg_onu_id == pon->pon_onu_id) {
				u16 alloc_id = get_unaligned_be16(&msg[4]) & 0x3fff;
				u8 alloc_flag = msg[6];
				unsigned int max_slots =
					zx279133_pon_max_data_tconts(pon->pon_mode);
				unsigned int slot, free_slot = 0, match_slot = 0;

				for (slot = 1; slot <= max_slots; slot++) {
					u16 cur = pon->ploam_alloc_ids[slot - 1];

					if (cur == alloc_id && alloc_id != 0) {
						match_slot = slot;
						break;
					}
					if (!free_slot && !cur)
						free_slot = slot;
				}

				if (alloc_flag == 1 || alloc_flag == 0) {
					slot = match_slot ? match_slot : free_slot;
					if (slot) {
						pon->ploam_alloc_ids[slot - 1] = alloc_id;
						zx279133_pon_write_tcont(pon, slot,
									 alloc_id, true);
						pon->last_assigned_alloc_id = alloc_id;
						dev_info_ratelimited(pon->dev,
							"SG351 PON: PLOAM Assign_Alloc-ID alloc=%u slot=%u flag=%#x\n",
							alloc_id, slot, alloc_flag);
					} else {
						dev_warn_ratelimited(pon->dev,
							"SG351 PON: PLOAM Assign_Alloc-ID %u exceeds %u UOPC T-CONT slots\n",
							alloc_id, max_slots);
					}
				} else if (alloc_flag == 0xff) {
					if (match_slot) {
						pon->ploam_alloc_ids[match_slot - 1] = 0;
						zx279133_pon_write_tcont(pon, match_slot,
									 0, false);
					}
					if (pon->last_assigned_alloc_id == alloc_id)
						pon->last_assigned_alloc_id = 0;
					dev_info_ratelimited(pon->dev,
						"SG351 PON: PLOAM Deassign_Alloc-ID alloc=%u slot=%u\n",
						alloc_id, match_slot);
				} else {
					break;
				}
				zx279133_pon_update_ack_mic(pon, seq_no);
				zx279133_pon_send_ack(pon, seq_no);
			}
			break;

		case 0x0d: /* Key_Control */
			if (pon->pon_onu_state == 5 && msg_onu_id == pon->pon_onu_id)
				zx279133_pon_handle_key_control(pon, msg);
			break;

		case 0x05: /* Deactivate_ONU-ID */
			if (msg_onu_id == pon->pon_onu_id || msg_onu_id == 0x3ff) {
				pon->deactivate_cnt++;
				dev_warn_ratelimited(pon->dev,
					"SG351 PON: OLT Deactivate_ONU-ID (onu_id=%u, cnt=%u, omci_rx=%u, omci_tx=%u, loid_auth=0x%02x)\n",
					msg_onu_id, pon->deactivate_cnt,
					pon->omci_rx_cnt, pon->omci_tx_cnt,
					READ_ONCE(pon->last_loid_auth_status));
				zx279133_pon_reset_activation(pon);
			}
			break;

		case 0x06: { /* Disable_Serial_Number */
			u8 mic[8];

			if (msg_onu_id != 0x3ff || !pon->pon_sn[0])
				break;
			zx279133_pon_calc_ploam_mic(msg, 0x01, mic);
			if (memcmp(mic, &msg[40], sizeof(mic)))
				break;
			if (msg[4] == 0x0f ||
			    (msg[4] == 0xff && !memcmp(&msg[5], pon->pon_sn_bytes, 8))) {
				pon->disable_sn_cnt++;
				pon->emergency_stop = true;
				dev_warn_ratelimited(pon->dev,
					"SG351 PON: OLT Disable_Serial_Number emergency stop (ctrl=0x%02x, cnt=%u)\n",
					msg[4], pon->disable_sn_cnt);
				zx279133_pon_reset_activation(pon);
			} else if (pon->emergency_stop &&
				   (msg[4] == 0xf0 ||
				    (msg[4] == 0x00 && !memcmp(&msg[5], pon->pon_sn_bytes, 8)))) {
				pon->emergency_stop = false;
				dev_info_ratelimited(pon->dev,
					"SG351 PON: OLT re-enabled Serial_Number (ctrl=0x%02x)\n",
					msg[4]);
				zx279133_pon_reset_activation(pon);
			}
			break;
		}

		default:
			break;
		}
	}
}

static void zx279133_pon_apply_credentials(struct zx279133_pon *pon)
{
	u8 sn_bytes[8] = {};
	u8 regid_bytes[36];
	u32 sn_hi, sn_lo, val;
	size_t sn_len;
	unsigned int i;

	sn_len = strlen(pon->pon_sn);
	if (sn_len == 16 &&
	    strspn(pon->pon_sn, "0123456789abcdefABCDEF") == 16) {
		for (i = 0; i < 8; i++) {
			sn_bytes[i] =
				(zx279133_hex_nibble(pon->pon_sn[i * 2]) << 4) |
				zx279133_hex_nibble(pon->pon_sn[i * 2 + 1]);
		}
	} else if (sn_len >= 12) {
		sn_bytes[0] = pon->pon_sn[0];
		sn_bytes[1] = pon->pon_sn[1];
		sn_bytes[2] = pon->pon_sn[2];
		sn_bytes[3] = pon->pon_sn[3];
		for (i = 0; i < 4; i++) {
			sn_bytes[4 + i] =
				(zx279133_hex_nibble(pon->pon_sn[4 + i * 2]) << 4) |
				zx279133_hex_nibble(pon->pon_sn[5 + i * 2]);
		}
	}

	sn_hi = ((u32)sn_bytes[0] << 24) | ((u32)sn_bytes[1] << 16) |
		((u32)sn_bytes[2] << 8) | (u32)sn_bytes[3];
	sn_lo = ((u32)sn_bytes[4] << 24) | ((u32)sn_bytes[5] << 16) |
		((u32)sn_bytes[6] << 8) | (u32)sn_bytes[7];

	memcpy(pon->pon_sn_bytes, sn_bytes, sizeof(pon->pon_sn_bytes));

	if (pon->pon_mode == ZTE_PON_MODE_GPON) {
		writel(sn_hi, pon->pon_base + 0x98040);
		writel(sn_lo, pon->pon_base + 0x98044);
		zx279133_pon_bump_state_seq(pon);
		return;
	}
	if (zx279133_pon_mode_is_epon(pon->pon_mode)) {
		u8 mac[ETH_ALEN];

		if (zx279133_pon_ops_copy_mac(mac) &&
		    is_valid_ether_addr(mac) && pon->pon_base) {
			u32 mac_reg0 = (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM) ?
				       0x1c0080U : 0x180048U;
			u32 r0 = (readl(pon->pon_base + mac_reg0) & 0x0000ffffU) |
				 ((u32)mac[0] << 24) | ((u32)mac[1] << 16);
			u32 r1 = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
				 ((u32)mac[4] << 8) | (u32)mac[5];

			writel(r0, pon->pon_base + mac_reg0);
			writel(r1, pon->pon_base + mac_reg0 + 4U);
		}
		zx279133_pon_bump_state_seq(pon);
		return;
	}
	if (pon->pon_mode != ZTE_PON_MODE_XGPON &&
	    pon->pon_mode != ZTE_PON_MODE_XGSPON) {
		zx279133_pon_bump_state_seq(pon);
		return;
	}

	memset(regid_bytes, 0, sizeof(regid_bytes));
	if (pon->pon_regid[0]) {
		const char *rstr = pon->pon_regid;
		size_t rlen = strlen(rstr);
		bool is_hex = false;

		if (rlen >= 2 && rstr[0] == '0' &&
		    (rstr[1] == 'x' || rstr[1] == 'X')) {
			rstr += 2;
			rlen -= 2;
			is_hex = true;
		} else if (rlen == 72) {
			is_hex = true;
			for (i = 0; i < rlen; i++) {
				if (!isxdigit(rstr[i])) {
					is_hex = false;
					break;
				}
			}
		}

		if (is_hex) {
			size_t pairs = min_t(size_t, rlen / 2, sizeof(regid_bytes));

			for (i = 0; i < pairs; i++) {
				regid_bytes[i] =
					(zx279133_hex_nibble(rstr[i * 2]) << 4) |
					zx279133_hex_nibble(rstr[i * 2 + 1]);
			}
		} else {
			rlen = min_t(size_t, rlen, sizeof(regid_bytes));
			memcpy(regid_bytes, rstr, rlen);
		}
		memset(pon->alt_regid_bytes, 0, sizeof(pon->alt_regid_bytes));
		pon->has_alt_msk = true;
	} else {
		/*
		 * ITU-T G.987.3 §11.3.4.1: when Registration_ID is unset, keep
		 * primary regid_bytes as 36 x 0x00 while precomputing LOID||PWD
		 * as alt_regid_bytes for first-frame O5 OMCI-MIC auto-lock.
		 */
		memset(pon->alt_regid_bytes, 0, sizeof(pon->alt_regid_bytes));
		if (pon->pon_loid[0]) {
			size_t llen = min_t(size_t, strlen(pon->pon_loid), 24);

			memcpy(pon->alt_regid_bytes, pon->pon_loid, llen);
			if (pon->pon_loid_passwd[0]) {
				size_t plen = min_t(size_t,
						    strlen(pon->pon_loid_passwd),
						    12);

				memcpy(pon->alt_regid_bytes + 24,
				       pon->pon_loid_passwd, plen);
			}
			pon->has_alt_msk = true;
		} else {
			pon->has_alt_msk = false;
		}
	}

	spin_lock_bh(&pon->omci_tx_lock);
	memcpy(pon->pon_regid_bytes, regid_bytes, sizeof(pon->pon_regid_bytes));
	pon->regid_hw_sync_pending = false;
	spin_unlock_bh(&pon->omci_tx_lock);
	if (pon->keys_derived)
		zx279133_pon_derive_keys(pon);

	writel(sn_hi, pon->pon_base + 0x598d8);
	writel(sn_lo, pon->pon_base + 0x598dc);

	for (i = 0; i < 9; i++) {
		u32 word = ((u32)regid_bytes[i * 4] << 24) |
			   ((u32)regid_bytes[i * 4 + 1] << 16) |
			   ((u32)regid_bytes[i * 4 + 2] << 8) |
			   (u32)regid_bytes[i * 4 + 3];
		writel(word, pon->pon_base + 0x59854 + i * 4);
	}
	memzero_explicit(regid_bytes, sizeof(regid_bytes));

	zx279133_pon_set_sn_alloc_en(pon, !pon->emergency_stop && !!pon->pon_sn[0]);
	zx279133_pon_set_state(pon, pon->emergency_stop ? 7 : 1, 0x3ff);
	val = readl(pon->pon_base + 0x58400);
	writel(val | BIT(0), pon->pon_base + 0x58400);
	zx279133_pon_update_sn_mic(pon);
	zx279133_pon_update_reg_mic(pon, 0);

	pon->pon_reg_triggers++;
}

static void zx279133_pon_epon_write_mac(struct zx279133_pon *pon, u8 llid_idx,
					const u8 *mac)
{
	u32 reg0, reg1, r0, r1;

	if (!pon || !pon->pon_base || !mac || llid_idx >= 8 ||
	    !zx279133_pon_mode_is_epon(pon->pon_mode))
		return;

	reg0 = (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM) ?
	       (0x1c0080U + (u32)llid_idx * 8U) :
	       (0x180048U + (u32)llid_idx * 8U);
	reg1 = reg0 + 4U;

	/* Preserve HW-assigned 16-bit LLID in low half of reg0 */
	r0 = (readl(pon->pon_base + reg0) & 0x0000ffffU) |
	     ((u32)mac[0] << 24) | ((u32)mac[1] << 16);
	r1 = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
	     ((u32)mac[4] << 8) | (u32)mac[5];
	writel(r0, pon->pon_base + reg0);
	writel(r1, pon->pon_base + reg1);
}

static u16 zx279133_pon_epon_read_assigned_llid(struct zx279133_pon *pon,
						u8 llid_idx)
{
	u32 reg0;

	if (!pon || !pon->pon_base || llid_idx >= 8)
		return 0xffffU;
	reg0 = (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM) ?
	       (0x1c0080U + (u32)llid_idx * 8U) :
	       (0x180048U + (u32)llid_idx * 8U);
	return (u16)(readl(pon->pon_base + reg0) & 0xffffU);
}

static void zx279133_pon_epon_random_delay(struct zx279133_pon *pon)
{
	u32 val;

	if (!pon || !pon->pon_base)
		return;

	if (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM) {
		val = readl(pon->pon_base + 0x1c006c);
		val = (val & ~0x03ff0000U) |
		      ((get_random_u32() & 0x3ffU) << 16);
		writel(val, pon->pon_base + 0x1c006c);
	} else {
		/*
		 * OEM zte_xeaspon.ko:zte_api_ep_set_random_delay (@ 0x50d0):
		 * BIT(23) is random_delay_enable (must stay 1), and [22:16]
		 * is strictly bounded to 0..0x7e (0..126; 0x7f is rejected).
		 */
		val = readl(pon->pon_base + 0x180024);
		val = (val & ~0x00ff0000U) | BIT(23) |
		      ((get_random_u32() % 127U) << 16);
		writel(val, pon->pon_base + 0x180024);
	}
	pon->epon_last_rand_jiffies = jiffies;
}

static void zx279133_pon_epon_usch_quiesce(struct zx279133_pon *pon,
					   bool quiesce)
{
	u8 llid;

	if (!pon)
		return;
	if (quiesce) {
		if (pon->epon_usch_quiesced)
			return;
		llid = (pon->pon_onu_id < 8U) ? (u8)pon->pon_onu_id : 0U;
		WRITE_ONCE(pon->epon_usch_quiesced, true);
		pon->epon_usch_quiesced_llid = llid;
		zx279133_pon_ops_epon_usch_quiesce(true, llid);
	} else {
		if (!pon->epon_usch_quiesced)
			return;
		llid = pon->epon_usch_quiesced_llid;
		zx279133_pon_ops_epon_usch_quiesce(false, llid);
		WRITE_ONCE(pon->epon_usch_quiesced, false);
	}
}

static void zx279133_pon_epon_wait_llid_down(struct zx279133_pon *pon,
					     u32 llid_reg_off)
{
	int i;

	for (i = 0; i < 40; i++) {
		if (!((readl(pon->pon_base + llid_reg_off) >> 8) & 0xffU))
			break;
		usleep_range(500, 1000);
	}
}

static void zx279133_pon_epon_set_connect(struct zx279133_pon *pon, bool enable)
{
	u32 val;

	if (!pon || !pon->pon_base || !zx279133_pon_mode_is_epon(pon->pon_mode))
		return;

	{
		u8 mac[ETH_ALEN];

		if (enable && zx279133_pon_ops_copy_mac(mac) &&
		    is_valid_ether_addr(mac))
			zx279133_pon_epon_write_mac(pon, 0, mac);
	}

	if (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM) {
		if (enable) {
			zx279133_pon_epon_usch_quiesce(pon, false);
			WRITE_ONCE(pon->epon_irq_offline, false);
			/* Enable LLID0, force normal burst laser (0b11->0b10), TX+RX on */
			writel(readl(pon->pon_base + 0x1c0008) | BIT(0),
			       pon->pon_base + 0x1c0008);
			val = readl(pon->pon_base + 0x1c0a44) & ~0x3U;
			writel(val | 0x3U, pon->pon_base + 0x1c0a44);
			writel(val | 0x2U, pon->pon_base + 0x1c0a44);
			writel(readl(pon->pon_base + 0x1c0004) | BIT(0),
			       pon->pon_base + 0x1c0004);
			writel(readl(pon->pon_base + 0x200880) | BIT(0),
			       pon->pon_base + 0x200880);
		} else {
			zx279133_pon_epon_usch_quiesce(pon, true);
			if (zx279133_pon_ops_hw_prepared())
				zx279133_pon_ops_flush_offload();
			writel(readl(pon->pon_base + 0x1c0008) & ~BIT(0),
			       pon->pon_base + 0x1c0008);
			zx279133_pon_epon_wait_llid_down(pon, 0x1c0008);
			writel(readl(pon->pon_base + 0x1c0004) & ~BIT(0),
			       pon->pon_base + 0x1c0004);
			writel(readl(pon->pon_base + 0x200880) & ~BIT(0),
			       pon->pon_base + 0x200880);
		}
	} else if (pon->pon_mode == ZTE_PON_MODE_10GEPON_ASYM) {
		if (enable) {
			/* Release offline hold & USCH quiesce cleanly before reconnect */
			writel(0U, pon->pon_base + 0x180370);
			zx279133_pon_epon_usch_quiesce(pon, false);
			WRITE_ONCE(pon->epon_irq_offline, false);
			writel(readl(pon->pon_base + 0x180004) | BIT(0),
			       pon->pon_base + 0x180004);
			writel(readl(pon->pon_base + 0x180034) & ~BIT(31),
			       pon->pon_base + 0x180034);
			writel(readl(pon->pon_base + 0x180000) | BIT(1),
			       pon->pon_base + 0x180000);
			writel(1U, pon->pon_base + 0x200880);
		} else {
			zx279133_pon_epon_usch_quiesce(pon, true);
			if (zx279133_pon_ops_hw_prepared())
				zx279133_pon_ops_flush_offload();
			writel(1U, pon->pon_base + 0x180370);
			writel(readl(pon->pon_base + 0x180004) & ~BIT(0),
			       pon->pon_base + 0x180004);
			zx279133_pon_epon_wait_llid_down(pon, 0x180004);
			writel(readl(pon->pon_base + 0x180000) & ~BIT(1),
			       pon->pon_base + 0x180000);
			writel(0U, pon->pon_base + 0x200880);
			writel(0x50U, pon->pon_base + 0x180368);
		}
	} else {
		if (enable) {
			zx279133_pon_epon_usch_quiesce(pon, false);
			WRITE_ONCE(pon->epon_irq_offline, false);
			writel(readl(pon->pon_base + 0x180004) | BIT(0),
			       pon->pon_base + 0x180004);
			writel(readl(pon->pon_base + 0x180034) & ~BIT(31),
			       pon->pon_base + 0x180034);
			writel(readl(pon->pon_base + 0x180000) | BIT(1) | BIT(0),
			       pon->pon_base + 0x180000);
		} else {
			zx279133_pon_epon_usch_quiesce(pon, true);
			if (zx279133_pon_ops_hw_prepared())
				zx279133_pon_ops_flush_offload();
			writel(readl(pon->pon_base + 0x180004) & ~BIT(0),
			       pon->pon_base + 0x180004);
			zx279133_pon_epon_wait_llid_down(pon, 0x180004);
			writel(readl(pon->pon_base + 0x180000) &
			       ~(BIT(1) | BIT(0)), pon->pon_base + 0x180000);
		}
	}
	pon->epon_connected = enable;
}

static void zx279133_pon_epon_set_fec(struct zx279133_pon *pon, bool set_rx,
				      bool fec_rx, bool set_tx, bool fec_tx)
{
	u32 val;

	if (!pon || !pon->pon_base || !zx279133_pon_mode_is_epon(pon->pon_mode))
		return;

	if (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM ||
	    pon->pon_mode == ZTE_PON_MODE_10GEPON_ASYM) {
		if (set_rx) {
			bool rx_was_on = !!(readl(pon->pon_base + 0x200880) & BIT(0));

			writel(0U, pon->pon_base + 0x200880);
			writel(fec_rx ? 0U : 1U, pon->pon_base + 0x2008c0);
			writel(fec_rx ? 1U : 0U, pon->pon_base + 0x200888);
			if (rx_was_on)
				writel(1U, pon->pon_base + 0x200880);
			pon->epon_fec_rx_en = fec_rx;
		}
		if (set_tx) {
			if (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM) {
				bool tx_was_on = !!(readl(pon->pon_base + 0x1c0004) & BIT(0));

				writel(0U, pon->pon_base + 0x1c0004);
				writel(fec_tx ? 0x3U : 0x5U,
				       pon->pon_base + 0x1c064c);
				writel(fec_tx ? 0x001b300cU : 0x0000300cU,
				       pon->pon_base + 0x1c0074);
				zx279133_pon_ops_set_red_fec(fec_tx);
				val = BIT(1) | (fec_tx ? BIT(2) : 0U) |
				      (tx_was_on ? BIT(0) : 0U);
				writel(val, pon->pon_base + 0x1c0004);
			} else {
				/*
				 * OEM zte_xeaspon.ko (both 133 and 132):
				 * zte_api_ep_set_up_fec() only programs
				 * NPPT RED 0x20080 and leaves 0x180000 intact.
				 */
				zx279133_pon_ops_set_red_fec(fec_tx);
			}
			pon->epon_fec_tx_en = fec_tx;
		}
	} else if (set_rx || set_tx) {
		bool en = set_tx ? fec_tx : fec_rx;

		val = readl(pon->pon_base + 0x180000);
		writel(en ? (val | BIT(3)) : (val & ~BIT(3)),
		       pon->pon_base + 0x180000);
		pon->epon_fec_rx_en = en;
		pon->epon_fec_tx_en = en;
	}
}

static int zx279133_pon_epon_set_churning(struct zx279133_pon *pon,
					  const struct zte_pon_epon_churning *ch)
{
	int i;

	if (!pon || !pon->pon_base || !ch || ch->llid_idx >= 8 ||
	    ch->key_idx > 1)
		return -EINVAL;
	if (!zx279133_pon_mode_is_epon(pon->pon_mode))
		return -EOPNOTSUPP;
	if (!zx279133_pon_mmio_ready(pon))
		return -EAGAIN;

	if (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM ||
	    pon->pon_mode == ZTE_PON_MODE_10GEPON_ASYM) {
		u32 cmd = ((u32)ch->llid_idx << 1) | (ch->key_idx & 1U);

		if (ch->key_len != 9 && ch->key_len != 16)
			return -EINVAL;

		for (i = 0; i < 40; i++) {
			if (readl(pon->pon_base + 0x200818) != 0)
				break;
			udelay(5);
		}
		if (readl(pon->pon_base + 0x200818) == 0)
			return -ETIMEDOUT;

		writel(cmd, pon->pon_base + 0x200814);

		for (i = 0; i < 40; i++) {
			if (readl(pon->pon_base + 0x200818) != 0)
				break;
			udelay(5);
		}
		if (readl(pon->pon_base + 0x200818) == 0)
			return -ETIMEDOUT;

		if (ch->key_len == 9) {
			/* OEM zte_xespon/xeaspon: 9B Triple Churning, write 0x20081c LAST */
			writel((u32)ch->key[0], pon->pon_base + 0x200824);
			writel(get_unaligned_be32(&ch->key[1]),
			       pon->pon_base + 0x200820);
			writel(get_unaligned_be32(&ch->key[5]),
			       pon->pon_base + 0x20081c);
		} else {
			writel(get_unaligned_be32(&ch->key[12]),
			       pon->pon_base + 0x200828);
			writel(get_unaligned_be32(&ch->key[8]),
			       pon->pon_base + 0x200824);
			writel(get_unaligned_be32(&ch->key[4]),
			       pon->pon_base + 0x200820);
			writel(get_unaligned_be32(&ch->key[0]),
			       pon->pon_base + 0x20081c);
		}
	} else {
		u32 key24, r88;

		if (ch->key_len != 3)
			return -EINVAL;
		key24 = ((u32)ch->key[0] << 16) | ((u32)ch->key[1] << 8) |
			(u32)ch->key[2];
		r88 = readl(pon->pon_base + 0x180088);
		writel((r88 & 0xff000000U) | key24, pon->pon_base + 0x180088);
		writel(BIT(31) | (((u32)(ch->key_idx & 1U)) << 8) |
		       BIT(ch->llid_idx & 7U), pon->pon_base + 0x1800ac);
	}

	pon->epon_churning_active = true;
	pon->epon_churning_key_idx = ch->key_idx;
	pon->epon_churning_keys_set++;
	return 0;
}

static void zx279133_pon_epon_hw_init(struct zx279133_pon *pon, u8 mode)
{

	writel(1U, pon->pon_base + 0x80);
	pon->epon_assigned_llid = 0xffffU;
	pon->epon_connected = false;
	pon->epon_churning_active = false;
	pon->epon_silence_until = 0;
	pon->epon_eop_err_cnt = 0;

	if (mode == ZTE_PON_MODE_10GEPON_SYM) {
		/* OEM zte_xespon.ko::xemac_init (ZX279133 & ZX279132) */
		writel(0x00000106U, pon->pon_base + 0x18);
		writel(0x00000006U, pon->pon_base + 0x1c0004);
		writel(0x00000000U, pon->pon_base + 0x200880);
		writel(0x00000001U, pon->pon_base + 0x1c0084);
		writel(0x000000c9U, pon->pon_base + 0x24);
		writel(0x80000003U, pon->pon_base + 0x1c0110);
		writel(0x00000000U, pon->pon_base + 0x1c0014);
		writel(0x00000000U, pon->pon_base + 0x1c0018);
		writel(0x6f00100bU, pon->pon_base + 0x1c0a48);
		writel(0x00000002U, pon->pon_base + 0x1c0a40);
		writel(0x34U, pon->pon_base + 0x1c0048);
		writel(0xffffff00U, pon->pon_base + 0x2009fc);
		writel(0xffffff7eU, pon->pon_base + 0x200a00);
		writel(0xc1900000U, pon->pon_base + 0x1c005c);
		writel(0x61a88158U, pon->pon_base + 0x68);
		writel(0x00000002U, pon->pon_base + 0x1c0064);
		writel(0x00000003U, pon->pon_base + 0x1c064c);
		writel(0x001b300cU, pon->pon_base + 0x1c0074);
		writel(0x0000070cU, pon->pon_base + 0x1c00dc);
		zx279133_pon_epon_random_delay(pon);
		/* Release soft reset BIT(8), keep 10G-EPON Sym mode 0x6 */
		writel(0x00000006U, pon->pon_base + 0x18);
		/* OEM mandatory SerDes post-init clear */
		writel(readl(pon->pon_serdes_base + 0x90) & ~GENMASK(14, 13),
		       pon->pon_serdes_base + 0x90);
		writel(readl(pon->pon_serdes_base + 0x40) & ~BIT(15),
		       pon->pon_serdes_base + 0x40);

		/* Enable 10G DS RS(255,223) FEC before RX enable */
		writel(0U, pon->pon_base + 0x2008c0);
		writel(1U, pon->pon_base + 0x200888);
		pon->epon_fec_rx_en = true;
		pon->epon_fec_tx_en = true;
	} else if (mode == ZTE_PON_MODE_10GEPON_ASYM) {
		/* OEM zte_xeaspon.ko::xemac_init (10G DS XEDMAC + 1G US EMAC) */
		writel(0x00000104U, pon->pon_base + 0x18);
		writel(0U, pon->pon_base + 0x200880);
		udelay(50);
		writel(0U, pon->pon_base + 0x180370);
		writel(0x50U, pon->pon_base + 0x180368);
		WRITE_ONCE(pon->epon_irq_offline, false);
		writel(0x000000c9U, pon->pon_base + 0x24);
		writel(0x61a88158U, pon->pon_base + 0x68);
		writel(0x00000bd8U, pon->pon_base + 0x6c);
		writel(0x00000300U, pon->pon_base + 0x20);
		writel(0x00000001U, pon->pon_base + 0x18004c);
		writel(0x000003e8U, pon->pon_base + 0x18001c);
		writel(0x2b200000U, pon->pon_base + 0x180028);
		writel(0x01010101U, pon->pon_base + 0x180100);
		writel(0x010041cbU, pon->pon_base + 0x180000);
		writel(0x00000006U, pon->pon_base + 0x180030);
		writel(0x003c0001U, pon->pon_base + 0x180004);
		writel(0x41900000U, pon->pon_base + 0x180008);
		writel(0x00000000U, pon->pon_base + 0x180014);
		writel(0x0000ff00U, pon->pon_base + 0x180018);
		writel(0xffffff7eU, pon->pon_base + 0x2001fc);
		writel(0x00000001U, pon->pon_base + 0x24000c);
		writel(readl(pon->pon_base + 0x180374) | BIT(13),
		       pon->pon_base + 0x180374);
		writel(0x80000003U, pon->pon_base + 0x1800f0);
		writel(0x00000004U, pon->pon_base + 0x18);
		writel(readl(pon->pon_serdes_base + 0x90) & ~GENMASK(14, 13),
		       pon->pon_serdes_base + 0x90);
		writel(readl(pon->pon_serdes_base + 0x40) & ~BIT(15),
		       pon->pon_serdes_base + 0x40);
		zx279133_pon_epon_random_delay(pon);
		writel(0x00000000U, pon->pon_base + 0x200898);
		writel(0x0000007cU, pon->pon_base + 0x20089c);
		writel(readl(pon->pon_base + 0x140100) | BIT(2),
		       pon->pon_base + 0x140100);
		writel(0U, pon->pon_base + 0x2008c0);
		writel(1U, pon->pon_base + 0x200888);
		pon->epon_fec_rx_en = true;
		pon->epon_fec_tx_en = false;
	} else {
		/* OEM zte_epon.ko::epm_init_eponmac (1G-EPON EMAC) */
		writel(0x00000101U, pon->pon_base + 0x18);
		writel(0x000000c8U, pon->pon_base + 0x24);
		writel(0x61a88158U, pon->pon_base + 0x68);
		writel(0x00000bd8U, pon->pon_base + 0x6c);
		writel(0x00000300U, pon->pon_base + 0x20);
		writel(0x00000001U, pon->pon_base + 0x18004c);
		writel(0x000003e8U, pon->pon_base + 0x18001c);
		writel(0x26202020U, pon->pon_base + 0x180028);
		writel(0x01010101U, pon->pon_base + 0x180100);
		writel(0x01004088U, pon->pon_base + 0x180000);
		writel(0x00000006U, pon->pon_base + 0x180030);
		writel(0x003c0001U, pon->pon_base + 0x180004);
		writel(0x41900000U, pon->pon_base + 0x180008);
		writel(readl(pon->pon_base + 0x180374) | BIT(13),
		       pon->pon_base + 0x180374);
		writel(0x00000000U, pon->pon_base + 0x180014);
		writel(0x00000000U, pon->pon_base + 0x180018);
		writel(0x80000003U, pon->pon_base + 0x1800f0);
		zx279133_pon_epon_random_delay(pon);
		writel(0x00000001U, pon->pon_base + 0x18);
		writel(readl(pon->pon_serdes_base + 0x90) & ~GENMASK(14, 13),
		       pon->pon_serdes_base + 0x90);
		writel(readl(pon->pon_serdes_base + 0x40) & ~BIT(15),
		       pon->pon_serdes_base + 0x40);
		pon->epon_fec_rx_en = false;
		pon->epon_fec_tx_en = false;
	}
}

/*
 * Lossless EMAC/XEDMAC soft reset (pon_base+0x18 BIT(8) + 0x24=0xc9 + UOPC
 * FIFO re-init) without disturbing SerDes/PLL/BOSA calibration. Used by both
 * the L2 offline stall watchdog and `zte-ponctl reregister` to break EMAC
 * EOP ERR / MPCP TX wedges that 0x200880 pulse alone cannot recover.
 */
static void zx279133_pon_epon_soft_reset(struct zx279133_pon *pon)
{
	struct zx279133_pon_reinit_guard reinit_guard;
	unsigned long flags;
	u8 mode;

	if (!pon || !pon->pon_base ||
	    !zx279133_pon_mode_is_epon(pon->pon_mode) ||
	    READ_ONCE(pon->stopping) || READ_ONCE(pon->reinit_in_progress))
		return;
	mode = pon->pon_mode;
	lockdep_assert_held(&pon->hw_lock);

	zx279133_pon_ops_reinit_begin(&reinit_guard);
	WRITE_ONCE(pon->service_ready, false);
	WRITE_ONCE(pon->tx_pon_control, ZX279133_PON_TX_IDLE);
	zx279133_pon_ops_set_o5_state(false, mode);
	pon->epon_silence_until = 0;
	pon->epon_stall_since_jiffies = 0;
	pon->epon_stall_last_reg_req = 0;
	pon->epon_stall_last_rx = 0;

	spin_lock_irqsave(&pon->irq_lock, flags);
	WRITE_ONCE(pon->reinit_in_progress, true);
	writel(0xffffffffU, pon->pon_base + 0x44);
	spin_unlock_irqrestore(&pon->irq_lock, flags);

	zx279133_pon_epon_set_connect(pon, false);
	zx279133_pon_reset_activation(pon);
	zx279133_pon_flush_rx_ring(pon);
	if (zx279133_pon_ops_hw_prepared()) {
		zx279133_pon_ops_flush_offload();
		zx279133_pon_ops_sync_wan_mode(mode);
	}
	msleep(20);

	zx279133_pon_epon_hw_init(pon, mode);
	pon->epon_eop_err_wedged = false;
	zx279133_pon_apply_credentials(pon);
	if (!pon->emergency_stop && !pon->disabled) {
		zx279133_pon_set_tx_power(pon, true);
		zx279133_pon_epon_set_connect(pon, true);
	}

	spin_lock_irqsave(&pon->irq_lock, flags);
	WRITE_ONCE(pon->reinit_in_progress, false);
	spin_unlock_irqrestore(&pon->irq_lock, flags);
	zx279133_pon_apply_irq_mask(pon);
	zx279133_pon_ops_reinit_end(&reinit_guard);
}

static void zx279133_pon_epon_fill_info(struct zx279133_pon *pon,
					struct zte_pon_epon_info *ei)
{
	u8 mode = READ_ONCE(pon->pon_mode);

	memset(ei, 0, sizeof(*ei));
	ei->version = ZTE_PON_EPON_INFO_VERSION;
	ei->pon_mode = mode;
	ei->assigned_llid = 0xffffU;
	ei->fec_rx_en = pon->epon_fec_rx_en ? 1 : 0;
	ei->fec_tx_en = pon->epon_fec_tx_en ? 1 : 0;
	ei->churning_active = pon->epon_churning_active ? 1 : 0;
	ei->churning_key_idx = pon->epon_churning_key_idx;
	ei->rx_oam_cnt = pon->epon_oam_rx_cnt;
	ei->tx_oam_cnt = pon->epon_oam_tx_cnt;
	ei->mpcp_nack_cnt = pon->epon_mpcp_nack_cnt;
	ei->mpcp_dereg_cnt = pon->epon_mpcp_dereg_cnt;
	ei->churning_keys_set = pon->epon_churning_keys_set;
	ei->eop_err_cnt = pon->epon_eop_err_total;
	ei->l1_recov_cnt = pon->epon_l1_recov_cnt;
	ei->l2_recov_cnt = pon->epon_l2_recov_cnt;
	{
		struct zx279133_pon_hw_npu_diag ndiag;

		zx279133_pon_ops_read_npu_diag(&ndiag);
		ei->uopc_pre_gap = ndiag.uopc_pre_gap;
		ei->uopc_fifo_sel0 = ndiag.uopc_fifo_sel0;
		ei->red_fec_en = ndiag.red_fec_en;
		(void)zx279133_pon_ops_copy_mac(ei->mac_addr);
	}

	if (!zx279133_pon_mode_is_epon(mode) || !zx279133_pon_mmio_ready(pon))
		return;

	if (mode == ZTE_PON_MODE_10GEPON_SYM) {
		u32 r8 = readl(pon->pon_base + 0x1c0008);
		u32 mask = (r8 >> 8) & 0xffU;

		ei->reg_state_reg = r8;
		ei->dn_sync_reg = readl(pon->pon_base + 0x200804);
		ei->los_reg = readl(pon->pon_base + 0x20083c);
		ei->ds_sync = ei->dn_sync_reg ? 1 : 0;
		if (mask) {
			ei->registered = 1;
			ei->llid_idx = (u8)__ffs(mask);
			ei->assigned_llid =
				zx279133_pon_epon_read_assigned_llid(pon, ei->llid_idx);
		}
		ei->mpcp_rx_disgate = readl(pon->pon_base + 0x1c0148);
		ei->mpcp_rx_norgate = readl(pon->pon_base + 0x1c014c);
		ei->mpcp_rx_register = readl(pon->pon_base + 0x1c0150);
		ei->mpcp_tx_reg_req = readl(pon->pon_base + 0x1c01c0);
		ei->mpcp_tx_reg_ack = readl(pon->pon_base + 0x1c01c4);
		ei->mpcp_tx_report = readl(pon->pon_base + 0x1c01c8);
		ei->fec_ok_blocks = readl(pon->pon_base + 0x200904);
		ei->fec_corr_cwds = readl(pon->pon_base + 0x200908);
		ei->fec_uncorr_blks = readl(pon->pon_base + 0x20090c);
		ei->rx_crc32_errs = readl(pon->pon_base + 0x200088);
	} else if (mode == ZTE_PON_MODE_10GEPON_ASYM) {
		u32 r4 = readl(pon->pon_base + 0x180004);
		u32 mask = (r4 >> 8) & 0xffU;

		ei->reg_state_reg = r4;
		ei->dn_sync_reg = readl(pon->pon_base + 0x200804);
		ei->los_reg = readl(pon->pon_base + 0x180034);
		ei->ds_sync = ei->dn_sync_reg ? 1 : 0;
		if (mask) {
			ei->registered = 1;
			ei->llid_idx = (u8)__ffs(mask);
			ei->assigned_llid =
				zx279133_pon_epon_read_assigned_llid(pon, ei->llid_idx);
		}
		ei->mpcp_rx_register = readl(pon->pon_base + 0x180148);
		ei->mpcp_rx_disgate = readl(pon->pon_base + 0x18014c);
		ei->mpcp_rx_norgate = readl(pon->pon_base + 0x180150);
		ei->mpcp_tx_reg_req = readl(pon->pon_base + 0x180154);
		ei->mpcp_tx_reg_ack = readl(pon->pon_base + 0x180158);
		ei->mpcp_tx_report = readl(pon->pon_base + 0x18015c);
		ei->fec_ok_blocks = readl(pon->pon_base + 0x200904);
		ei->fec_corr_cwds = readl(pon->pon_base + 0x200908);
		ei->fec_uncorr_blks = readl(pon->pon_base + 0x20090c);
		ei->rx_crc32_errs = readl(pon->pon_base + 0x200088);
	} else {
		u32 r4 = readl(pon->pon_base + 0x180004);
		u32 mask = (r4 >> 8) & 0xffU;
		u32 rx_stat = pon->pon_serdes_base ?
			      readl(pon->pon_serdes_base + 0xe4) : 0U;

		ei->reg_state_reg = r4;
		ei->dn_sync_reg = readl(pon->pon_base + 0x180160);
		ei->los_reg = readl(pon->pon_base + 0x0c4014);
		ei->ds_sync = ((rx_stat & (BIT(1) | BIT(0))) == BIT(1)) ? 1 : 0;
		if (mask) {
			ei->registered = 1;
			ei->llid_idx = (u8)__ffs(mask);
			ei->assigned_llid =
				zx279133_pon_epon_read_assigned_llid(pon, ei->llid_idx);
		}
		ei->mpcp_rx_register = readl(pon->pon_base + 0x180148);
		ei->mpcp_rx_disgate = readl(pon->pon_base + 0x18014c);
		ei->mpcp_rx_norgate = readl(pon->pon_base + 0x180150);
		ei->mpcp_tx_reg_req = readl(pon->pon_base + 0x180154);
		ei->mpcp_tx_reg_ack = readl(pon->pon_base + 0x180158);
		ei->mpcp_tx_report = readl(pon->pon_base + 0x18015c);
	}
}

static void zx279133_pon_write_serdes_profile(struct zx279133_pon *pon,
					      const u32 *profile,
					      bool override_a0)
{
	unsigned int i;

	for (i = 0; i < 49; i++) {
		u32 reg_val = profile[i];

		if (override_a0 && i == 40)
			reg_val = pon->gpon_serdes_a0;
		writel(reg_val, pon->pon_serdes_base + i * 4);
	}
}

static void zx279133_pon_clear_pending_irqs(struct zx279133_pon *pon, u8 mode)
{
	if (!pon || !pon->pon_base)
		return;

	if (mode == ZTE_PON_MODE_XGPON || mode == ZTE_PON_MODE_XGSPON) {
		writel(0xffffffffU, pon->pon_base + 0x58010);
	} else if (mode == ZTE_PON_MODE_10GEPON_SYM) {
		(void)readl(pon->pon_base + 0x1c000c);
		(void)readl(pon->pon_base + 0x1c0010);
		(void)readl(pon->pon_base + 0x200a04);
		(void)readl(pon->pon_base + 0x200a08);
	} else if (mode == ZTE_PON_MODE_10GEPON_ASYM) {
		(void)readl(pon->pon_base + 0x18000c);
		(void)readl(pon->pon_base + 0x180010);
		(void)readl(pon->pon_base + 0x200204);
		(void)readl(pon->pon_base + 0x200200);
	} else if (mode == ZTE_PON_MODE_EPON) {
		(void)readl(pon->pon_base + 0x18000c);
		(void)readl(pon->pon_base + 0x180010);
		(void)readl(pon->pon_base + 0x180360);
		(void)readl(pon->pon_base + 0x180364);
	}
}

static int zx279133_pon_hw_init(struct zx279133_pon *pon, u8 mode, bool force)
{
	struct zx279133_pon_reinit_guard reinit_guard;
	const u32 *profile;
	struct clk *saved_serdes_mux_parent;
	u32 cfg0, cfg1, val, mac_mode, saved_cfg0;
	u8 prev_mode = pon->pon_mode;
	bool was_init = pon->pon_initialized;
	bool runtime_reinit = was_init || pon->init_attempts > 0;
	bool from_epon = zx279133_pon_mode_is_epon(prev_mode);
	bool keep_profile;
	bool factory_gpon = pon->has_gpon_serdes_a0 && mode == ZTE_PON_MODE_GPON;
	unsigned int attempt, i;
	int ret = 0;

	zx279133_pon_ops_reinit_begin(&reinit_guard);

	pon->init_attempts++;
	pon->init_stage = "pll";
	pon->init_errno = 0;
	pon->first_pll_status = 0;
	if (pon->defer_tx_until_configured || runtime_reinit)
		zx279133_pon_set_tx_power(pon, false);
	if ((was_init || runtime_reinit) && zx279133_pon_mmio_ready(pon)) {
		if (prev_mode == ZTE_PON_MODE_XGPON ||
		    prev_mode == ZTE_PON_MODE_XGSPON) {
			val = readl(pon->pon_base + 0x58400);
			writel(val & ~BIT(0), pon->pon_base + 0x58400);
			writel(0U, pon->pon_base + 0x5800c);
			writel(0xffffffffU, pon->pon_base + 0x58010);
			zx279133_pon_reset_activation(pon);
		} else if (zx279133_pon_mode_is_epon(prev_mode)) {
			zx279133_pon_epon_set_connect(pon, false);
			zx279133_pon_reset_activation(pon);
		} else {
			zx279133_pon_reset_activation(pon);
		}
	}
	if (runtime_reinit && zx279133_pon_ops_hw_prepared()) {
		if (!pon->epon_usch_quiesced) {
			zx279133_pon_epon_usch_quiesce(pon, true);
			zx279133_pon_ops_flush_offload();
		}
		usleep_range(5000, 6000);
	} else {
		zx279133_pon_epon_usch_quiesce(pon, false);
	}
	WRITE_ONCE(pon->pon_initialized, false);
	zx279133_pon_apply_irq_mask(pon);
	ret = zx279133_pon_clk_enable(pon, !pon->defer_tx_until_configured &&
				      !runtime_reinit);
	if (ret) {
		pon->init_errno = ret;
		goto out_reinit_end;
	}
	saved_serdes_mux_parent = clk_get_parent(pon->serdes_mode_mux);
	saved_cfg0 = readl(pon->serdes_pll_base + 0x0);

	switch (mode) {
	case ZTE_PON_MODE_EPON:
		profile = zx279133_pon_epon_profile;
		cfg0 = 0x20101054;
		cfg1 = 0x04000000;
		mac_mode = 1;
		break;
	case ZTE_PON_MODE_10GEPON_ASYM:
		profile = zx279133_pon_10gepon_asym_profile;
		cfg0 = 0x20101054;
		cfg1 = 0x04000000;
		mac_mode = 4;
		break;
	case ZTE_PON_MODE_10GEPON_SYM:
		profile = zx279133_pon_10gepon_sym_profile;
		cfg0 = 0x20101054;
		cfg1 = 0x04000000;
		mac_mode = 6;
		break;
	case ZTE_PON_MODE_GPON:
		profile = zx279133_pon_gpon_profile;
		cfg0 = 0x00202054;
		cfg1 = 0x042673e2;
		mac_mode = 0;
		break;
	case ZTE_PON_MODE_XGSPON:
		profile = zx279133_pon_xgspon_profile;
		cfg0 = 0x00202054;
		cfg1 = 0x042673e2;
		mac_mode = 7;
		break;
	case ZTE_PON_MODE_XGPON:
	default:
		mode = ZTE_PON_MODE_XGPON;
		profile = zx279133_pon_xgpon_profile;
		cfg0 = 0x00202054;
		cfg1 = 0x042673e2;
		mac_mode = 3;
		break;
	}

	WRITE_ONCE(pon->pon_mode, mode);

	if (zx279133_pon_mode_is_epon(mode)) {
		/*
		 * OEM f7005mv3/plat_132.ko (cputype==1): ZX279133 PON PLL
		 * BIT(28) is active-high reset/power-down; must assert BIT(28)
		 * BEFORE writing cfg0 (without BIT(30)) and cfg1 (BIT(28)=0),
		 * select serdes-mode-mux = pon-125m, and pulse SerDes resets
		 * 10ms/10ms via TOPCRM clk/reset providers.
		 */
		(void)clk_set_parent(pon->pll_sel_mux, pon->clk_pon_125m);

		val = readl(pon->serdes_pll_base + 0x4);
		writel(val | BIT(28), pon->serdes_pll_base + 0x4);
		(void)readl(pon->serdes_pll_base + 0x4);
		udelay(20);
		writel(cfg0, pon->serdes_pll_base + 0x0);
		writel(cfg1, pon->serdes_pll_base + 0x4);
		(void)readl(pon->serdes_pll_base + 0x4);
		udelay(50);

		(void)clk_set_parent(pon->serdes_mode_mux, pon->clk_pon_125m);
		udelay(20);

		(void)zx279133_pon_serdes_resets_pulse(pon, 10000, 11000);

		for (i = 0; i < 49; i++)
			writel(profile[i], pon->pon_serdes_base + i * 4);

		val = readl(pon->pon_serdes_base + 0x90);
		writel((val & ~GENMASK(14, 13)) | BIT(14),
		       pon->pon_serdes_base + 0x90);
		val = readl(pon->pon_serdes_base + 0x40);
		writel(val | BIT(15), pon->pon_serdes_base + 0x40);
		val = readl(pon->pon_serdes_base + 0x54);
		writel(val | BIT(0), pon->pon_serdes_base + 0x54);

		ret = readl_poll_timeout(pon->pon_serdes_base + 0xd0, val,
					 val & BIT(0), 2000, 500000);
		pon->first_pll_status = val;
		pon->serdes_sequence = ret ? "oem-epon-pending" : "oem-epon";
		if (ret) {
			dev_warn(pon->dev,
				 "EPON SerDes PLL lock pending (%s, pll=%#x, rx=%#x), continuing EPON MAC init\n",
				 pon->serdes_sequence, val,
				 readl(pon->pon_serdes_base + 0xe4));
			ret = 0;
		}
	} else {
		unsigned int max_attempts =
			(mode == ZTE_PON_MODE_XGPON || from_epon) ? 2U : 1U;

		keep_profile = !force && mode == ZTE_PON_MODE_XGPON &&
			(readl(pon->pon_serdes_base + 0xd0) & BIT(0)) &&
			clk_is_match(clk_get_parent(pon->pll_sel_mux),
				     pon->clk_pon_125m) &&
			(saved_cfg0 & ~BIT(30)) == cfg0 &&
			readl(pon->serdes_pll_base + 0x4) == cfg1 &&
			readl(pon->pon_serdes_base + 0x1c) == profile[0x1c / 4] &&
			readl(pon->pon_serdes_base + 0x20) == profile[0x20 / 4] &&
			readl(pon->pon_serdes_base + 0x24) == profile[0x24 / 4] &&
			readl(pon->pon_serdes_base + 0x94) == profile[0x94 / 4];
		pon->serdes_sequence = keep_profile ? "retained" : "primary";
		for (attempt = 0; !keep_profile && attempt < max_attempts;
		     attempt++) {
			bool legacy = !factory_gpon &&
				      (from_epon ? (attempt == 1) :
						   (attempt == 0));

			(void)clk_set_parent(pon->pll_sel_mux, pon->clk_pon_125m);

			if (legacy) {
				pon->serdes_sequence = "uboot-preserve";
				writel(BIT(30) | cfg0, pon->serdes_pll_base + 0x0);
				writel(cfg1, pon->serdes_pll_base + 0x4);
				(void)readl(pon->serdes_pll_base + 0x4);
				udelay(50);

				if (saved_serdes_mux_parent)
					(void)clk_set_parent(pon->serdes_mode_mux,
							     saved_serdes_mux_parent);
				udelay(20);
				(void)zx279133_pon_serdes_resets_pulse(pon, 4300,
								       4800);
			} else {
				pon->serdes_sequence = factory_gpon ?
					"dt-gpon-a0" : "cputype8-retry";
				val = readl(pon->serdes_pll_base + 0x4);
				writel(val | BIT(28), pon->serdes_pll_base + 0x4);
				(void)readl(pon->serdes_pll_base + 0x4);
				udelay(20);
				writel(cfg0, pon->serdes_pll_base + 0x0);
				writel(cfg1, pon->serdes_pll_base + 0x4);
				(void)readl(pon->serdes_pll_base + 0x4);
				udelay(50);

				(void)clk_set_parent(pon->serdes_mode_mux,
						     pon->clk_pon_125m);
				udelay(20);

				(void)zx279133_pon_serdes_resets_pulse(pon, 10000,
								       11000);
			}

			zx279133_pon_write_serdes_profile(pon, profile, factory_gpon);

			val = readl(pon->pon_serdes_base + 0x90);
			writel((val & ~GENMASK(14, 13)) | BIT(14), pon->pon_serdes_base + 0x90);
			val = readl(pon->pon_serdes_base + 0x40);
			writel(val | BIT(15), pon->pon_serdes_base + 0x40);
			val = readl(pon->pon_serdes_base + 0x54);
			writel(val | BIT(0), pon->pon_serdes_base + 0x54);

			ret = readl_poll_timeout(pon->pon_serdes_base + 0xd0, val,
						 val & BIT(0), 1000,
						 factory_gpon ? 2000000 : 250000);
			if (!attempt)
				pon->first_pll_status = val;
			if (!ret)
				break;
		}
		if (ret) {
			writel(BIT(30) | cfg0, pon->serdes_pll_base + 0x0);
			writel(cfg1, pon->serdes_pll_base + 0x4);
			(void)readl(pon->serdes_pll_base + 0x4);
			udelay(50);
			if (saved_serdes_mux_parent)
				(void)clk_set_parent(pon->serdes_mode_mux,
						     saved_serdes_mux_parent);
			(void)zx279133_pon_serdes_resets_deassert(pon);
			usleep_range(4300, 4800);
			zx279133_pon_write_serdes_profile(pon, profile, factory_gpon);
			val = readl(pon->pon_serdes_base + 0x90);
			writel((val & ~GENMASK(14, 13)) | BIT(14), pon->pon_serdes_base + 0x90);
			val = readl(pon->pon_serdes_base + 0x40);
			writel(val | BIT(15), pon->pon_serdes_base + 0x40);
			val = readl(pon->pon_serdes_base + 0x54);
			writel(val | BIT(0), pon->pon_serdes_base + 0x54);
			ret = readl_poll_timeout(pon->pon_serdes_base + 0xd0, val,
						 val & BIT(0), 2000, 250000);
			pon->serdes_sequence = ret ? "uboot-fallback-pending" :
						     "uboot-fallback";
			if (ret) {
				dev_warn(pon->dev,
					 "PON SerDes PLL lock bit pending (%s, pll=%#x, rx=%#x), continuing XGMAC init\n",
					 pon->serdes_sequence, val,
					 readl(pon->pon_serdes_base + 0xe4));
				ret = 0;
			}
		}
	}

	if (mode == ZTE_PON_MODE_XGPON || mode == ZTE_PON_MODE_XGSPON) {
		u16 sn_alloc = (mode == ZTE_PON_MODE_XGSPON) ? 0x3fe : 0x3ff;

		val = readl(pon->pon_base + 0x58000);
		writel(val | 0x1f, pon->pon_base + 0x58000);
		udelay(200);

		val = readl(pon->pon_base + 0x18);
		writel((val & ~0x10fU) | (mac_mode & 0xf), pon->pon_base + 0x18);

		writel((mode == ZTE_PON_MODE_XGPON) ? 0x20 : 0x05,
		       pon->pon_base + 0x5a238);
		writel((mode == ZTE_PON_MODE_XGPON) ? 0x2a86 : 0xaa18,
		       pon->pon_base + 0x59408);

		if (mode == ZTE_PON_MODE_XGSPON) {
			val = readl(pon->pon_base + 0x594b4);
			writel((val & 0x0000ffff) | (0x3ffU << 16),
			       pon->pon_base + 0x594b4);
		}

		val = readl(pon->pon_base + 0x58474);
		val = (val & ~0xfffffU) | sn_alloc | (0x3ffU << 10);
		writel(val, pon->pon_base + 0x58474);

		val = readl(pon->pon_base + 0x5800c);
		writel((val & ~0x601U) | 0x9feU, pon->pon_base + 0x5800c);
		writel(0x9feU, pon->pon_base + 0x58010);

		val = readl(pon->pon_base + 0x5842c);
		writel(val | BIT(19), pon->pon_base + 0x5842c);

		val = readl(pon->pon_base + 0x58400);
		writel(val | BIT(3) | BIT(5), pon->pon_base + 0x58400);

		val = readl(pon->pon_base + 0x59910);
		val = (val & ~0xffffU) |
		      ((mode == ZTE_PON_MODE_XGSPON) ? 0x1301U : 0x1b01U);
		writel(val, pon->pon_base + 0x59910);

		zx279133_pon_set_upstream(pon, false);
		val = readl(pon->pon_base + 0x59800);
		writel(val | BIT(4), pon->pon_base + 0x59800);

		val = readl(pon->pon_base + 0x5a27c);
		writel(val | BIT(0), pon->pon_base + 0x5a27c);

		val = readl(pon->pon_base + 0x68);
		writel(val & ~0xcU, pon->pon_base + 0x68);

		val = readl(pon->pon_base + 0x24);
		writel(val & ~(BIT(16) | BIT(0)), pon->pon_base + 0x24);

		val = readl(pon->pon_base + 0x58004);
		writel(val | BIT(0), pon->pon_base + 0x58004);

		val = readl(pon->pon_base + 0x59404);
		writel((val | BIT(16)) & ~BIT(17), pon->pon_base + 0x59404);

		val = readl(pon->pon_base + 0x59008);
		writel((val & ~0x3fffU) | 8U, pon->pon_base + 0x59008);

		val = readl(pon->pon_base + 0xc0028);
		writel(val | BIT(0), pon->pon_base + 0xc0028);

		val = readl(pon->pon_base + 0x598d4);
		writel(val | BIT(0), pon->pon_base + 0x598d4);

		val = readl(pon->pon_base + 0x84000);
		writel(val | BIT(16), pon->pon_base + 0x84000);

		val = readl(pon->pon_base + 0x59428);
		writel(val & ~0xfffU, pon->pon_base + 0x59428);
		for (i = 0; i < 4; i++) {
			u32 pbase = 0x59880 + i * 0x14;

			writel(0x00190808, pon->pon_base + pbase + 0x00);
			writel(0xaaaaaaaa, pon->pon_base + pbase + 0x04);
			writel(0xaaaaaaaa, pon->pon_base + pbase + 0x08);
			writel(0xa56679e0, pon->pon_base + pbase + 0x0c);
			writel(0xa56679e0, pon->pon_base + pbase + 0x10);
		}

		writel(0, pon->pon_base + 0x59200);
		writel(0, pon->pon_base + 0x59410);
		pon->pon_eqd = 0;
	} else if (mode == ZTE_PON_MODE_GPON) {
		val = readl(pon->pon_base + 0x18);
		writel((val & ~0x10fU) | (mac_mode & 0xfU), pon->pon_base + 0x18);
		writel(1, pon->pon_base + 0x80);
		writel(readl(pon->pon_base + 0x68) & ~0xcU, pon->pon_base + 0x68);
		writel(readl(pon->pon_base + 0x24) & ~(BIT(16) | BIT(0)),
		       pon->pon_base + 0x24);
		writel(readl(pon->pon_base + 0x84000) | BIT(16) | BIT(1) | BIT(0),
		       pon->pon_base + 0x84000);
		writel(readl(pon->pon_base + 0x84024) | 0x9U,
		       pon->pon_base + 0x84024);
		writel(0, pon->pon_base + 0x84094);
		writel(0, pon->pon_base + 0x90000);
		writel((0xffU << 16) | 1U, pon->pon_base + 0x94000);
		writel(0, pon->pon_base + 0x94014);
		writel(0, pon->pon_base + 0x9407c);
		for (i = 0; i < 16; i++)
			writel(0, pon->pon_base + 0x94080 + i * 4);
		for (i = 0; i < 8; i++) {
			u32 bw = 0;
			unsigned int s;

			for (s = 0; s < 5; s++)
				bw |= ((i * 5U + s) & 0x3fU) << (s * 6U);
			writel(bw, pon->pon_base + 0x94180 + i * 4);
		}
		for (i = 0; i < 4096; i++)
			writel(0, pon->pon_base + 0x8c000 + i * 4);
		writel(readl(pon->pon_base + 0x98000) | 0x3U,
		       pon->pon_base + 0x98000);
	} else {
		zx279133_pon_epon_hw_init(pon, mode);
	}

	zx279133_pon_ops_sync_wan_mode(mode);
	zx279133_pon_epon_usch_quiesce(pon, false);
	zx279133_pon_reset_activation(pon);
	zx279133_pon_apply_credentials(pon);
	zx279133_pon_clear_pending_irqs(pon, mode);
	pon->sf_cnt_primed = false;
	pon->init_stage = "ready";
	WRITE_ONCE(pon->pon_initialized, true);
	if (!pon->emergency_stop && !pon->disabled) {
		zx279133_pon_set_tx_power(pon, true);
		if (zx279133_pon_mode_is_epon(mode))
			zx279133_pon_epon_set_connect(pon, true);
	}
	dev_info(pon->dev,
		 "ZX279133 PON HW initialized (mode=%u, mac_mode=%u, irq=%d, seq=%s, pll_stat=%#x, rx_stat=%#x, tx_en=%u)\n",
		 mode, mac_mode, pon->irq, pon->serdes_sequence,
		 readl(pon->pon_serdes_base + 0xd0),
		 readl(pon->pon_serdes_base + 0xe4),
		 pon->tx_enabled ? 1U : 0U);
	zx279133_pon_apply_irq_mask(pon);
	zx279133_pon_bump_state_seq(pon);

out_reinit_end:
	zx279133_pon_ops_reinit_end(&reinit_guard);
	if (ret)
		return ret;
	if (!pon->disabled && !pon->stopping && pon->wq &&
	    zx279133_pon_activation_allowed(pon))
		mod_delayed_work(pon->wq, &pon->pon_work,
				 msecs_to_jiffies(runtime_reinit ? 100 : 0));
	return 0;
}

static u8 zx279133_pon_hw_onu_state(struct zx279133_pon *pon)
{
	u8 mode = READ_ONCE(pon->pon_mode);

	if (mode == ZTE_PON_MODE_GPON)
		return readl(pon->pon_base + 0x94000) & 0x7;
	if (mode == ZTE_PON_MODE_XGPON || mode == ZTE_PON_MODE_XGSPON)
		return readl(pon->pon_base + 0x59400) & 0x7;
	if (mode == ZTE_PON_MODE_10GEPON_SYM)
		return ((readl(pon->pon_base + 0x1c0008) >> 8) & 0xff) ? 5 : 1;
	if (mode == ZTE_PON_MODE_10GEPON_ASYM || mode == ZTE_PON_MODE_EPON)
		return ((readl(pon->pon_base + 0x180004) >> 8) & 0xff) ? 5 : 1;
	return ((readl(pon->pon_base + 0x180004) >> 8) & 0xff) ? 5 : 1;
}

static bool zx279133_pon_is_online(struct zx279133_pon *pon)
{
	u32 rx_stat;

	if (READ_ONCE(pon->stopping) || READ_ONCE(pon->reinit_in_progress))
		return false;
	if (READ_ONCE(pon->loopback_o5))
		return READ_ONCE(pon->pon_onu_state) == 5;
	if (!READ_ONCE(pon->pon_initialized))
		return false;

	rx_stat = readl(pon->pon_serdes_base + 0xe4);
	if ((rx_stat & BIT(0)) || !(rx_stat & BIT(1)))
		return false;

	return zx279133_pon_hw_onu_state(pon) == 5;
}

static bool zx279133_pon_data_carrier_ready(struct zx279133_pon *pon)
{
	if (!pon || !zx279133_pon_is_online(pon))
		return false;
	if (zx279133_pon_mode_is_epon(READ_ONCE(pon->pon_mode)))
		return zx279133_pon_epon_tx_ready(pon) &&
		       READ_ONCE(pon->service_ready);
	return READ_ONCE(pon->service_ready);
}

static void zx279133_pon_sync_carriers(struct zx279133_pon *pon)
{
	bool data_ready;

	if (!pon)
		return;

	data_ready = zx279133_pon_data_carrier_ready(pon);
	zx279133_pon_ops_set_o5_state(data_ready, pon->pon_mode);
}

static bool zx279133_pon_mmio_ready(struct zx279133_pon *pon)
{
	return pon && pon->pon_base &&
	       READ_ONCE(pon->clks_enabled) &&
	       READ_ONCE(pon->pon_initialized);
}

static void zx279133_pon_cam_write(struct zx279133_pon *pon, u16 gem_port, u32 attr)
{
	u32 cur, next;
	int i;

	if (!pon || !pon->pon_base)
		return;

	if (pon->pon_mode == ZTE_PON_MODE_GPON) {
		if (gem_port >= 4096U)
			return;
		cur = readl(pon->pon_base + 0x8c000 + 4U * gem_port);
		next = attr ? ((cur & BIT(1)) | BIT(0)) : 0U;
		writel(next, pon->pon_base + 0x8c000 + 4U * gem_port);
		return;
	}
	if (pon->pon_mode != ZTE_PON_MODE_XGPON &&
	    pon->pon_mode != ZTE_PON_MODE_XGSPON)
		return;

	writel((gem_port & 0xffff) | BIT(27), pon->pon_base + 0x58814);
	for (i = 0; i < 100; i++) {
		if (readl(pon->pon_base + 0x58818))
			break;
		udelay(10);
	}

	cur = readl(pon->pon_base + 0x5881c);
	next = attr ? ((cur & ~0x3U) | (attr & 0x3U)) : (cur & ~0x3U);

	writel(gem_port & 0xffff, pon->pon_base + 0x58814);
	writel(next, pon->pon_base + 0x5881c);
	for (i = 0; i < 100; i++) {
		if (readl(pon->pon_base + 0x58818))
			break;
		udelay(10);
	}
}

static void zx279133_pon_ugem_write(struct zx279133_pon *pon, u16 gem_port,
				    bool aes_en)
{
	int i;

	if (!pon || !pon->pon_base)
		return;

	if (pon->pon_mode == ZTE_PON_MODE_GPON) {
		u32 cur;

		if (gem_port >= 4096U)
			return;
		cur = readl(pon->pon_base + 0x8c000 + 4U * gem_port);
		if (cur & BIT(0))
			writel((cur & ~BIT(1)) | (aes_en ? BIT(1) : 0U),
			       pon->pon_base + 0x8c000 + 4U * gem_port);
		return;
	}
	if (pon->pon_mode != ZTE_PON_MODE_XGPON &&
	    pon->pon_mode != ZTE_PON_MODE_XGSPON)
		return;

	writel(gem_port & 0xffff, pon->pon_base + 0x5a014);
	writel(aes_en ? 1U : 0U, pon->pon_base + 0x5a01c);
	for (i = 0; i < 100; i++) {
		if (readl(pon->pon_base + 0x5a018))
			break;
		udelay(10);
	}
}

static void zx279133_pon_read_ugem_tx_cnt(struct zx279133_pon *pon, u16 gem_port,
					  u32 *bytes, u32 *pkts)
{
	(void)gem_port;
	if (!pon || !pon->pon_base) {
		if (bytes)
			*bytes = 0;
		if (pkts)
			*pkts = 0;
		return;
	}

	if (bytes)
		*bytes = readl(pon->pon_base + 0x5a2c4);
	if (pkts)
		*pkts = readl(pon->pon_base + 0x5a2c8);
}

static void zx279133_pon_mon_select_idempotent(void __iomem *reg,
					       u32 mask, u32 val)
{
	if ((readl(reg) & mask) != (val & mask))
		writel(val & mask, reg);
}

/*
 * Idempotently bind OEM XGMAC hardware monitor slots (zte_xgpon.ko
 * PrintMacUgemtTcontStatics / PrintMacUgemtGemportStatics /
 * PrintMacDrsmtGemStatics):
 * Hardware implements 2 active monitor slots (0..1):
 *  - UGEM T-CONT slots 0..1 : select 0x5a23c + s*4, counters 0x5a400 + s*16
 *  - UGEM GEM    slots 0..1 : select 0x5a25c + s*4, counters 0x5a480 + s*16
 *  - DRSMT GEM   slots 0..1 : select 0x59040 + s*4, counters 0x59100 + s*4
 */
static void zx279133_pon_bind_stat_monitors(struct zx279133_pon *pon)
{
	u16 gems[2];
	u8 tconts[2];
	unsigned int ngem = 0, ntcont = 0, i;

	if (!zx279133_pon_mmio_ready(pon) ||
	    zx279133_pon_mode_is_epon(pon->pon_mode))
		return;

	tconts[ntcont++] = 0;
	tconts[ntcont++] = 1;
	if (tconts[1] == 1) {
		for (i = 0; i < pon->flow_count; i++) {
			if (!pon->flows[i].multicast &&
			    pon->flows[i].tcont_idx) {
				tconts[1] = pon->flows[i].tcont_idx;
				break;
			}
		}
	}
	for (i = 0; i < ntcont; i++)
		zx279133_pon_mon_select_idempotent(pon->pon_base + 0x5a23c + i * 4,
						   0x1fU, tconts[i]);

	if (pon->pon_onu_id < 0x3fe)
		gems[ngem++] = pon->pon_onu_id;

	/* Prefer primary service data GEM (non-TR069/1031 unicast) in slot 1 */
	for (i = 0; i < pon->flow_count && ngem < ARRAY_SIZE(gems); i++) {
		u16 gid = pon->flows[i].gem_id;

		if (pon->flows[i].multicast || pon->flows[i].uni_vid == 1031 ||
		    (ngem && gems[0] == gid))
			continue;
		gems[ngem++] = gid;
	}
	for (i = 0; i < pon->flow_count && ngem < ARRAY_SIZE(gems); i++) {
		u16 gid = pon->flows[i].gem_id;

		if (ngem && gems[0] == gid)
			continue;
		gems[ngem++] = gid;
	}
	for (i = 0; i < ngem; i++) {
		zx279133_pon_mon_select_idempotent(pon->pon_base + 0x5a25c + i * 4,
						   0xffffU, gems[i]);
		zx279133_pon_mon_select_idempotent(pon->pon_base + 0x59040 + i * 4,
						   0xffffU, gems[i]);
	}
}

static int zx279133_pon_find_gem_mon_slot(struct zx279133_pon *pon,
					  u32 sel_base, u16 gem_id)
{
	unsigned int s;

	for (s = 0; s < 2; s++) {
		if ((readl(pon->pon_base + sel_base + s * 4) & 0xffffU) == gem_id)
			return (int)s;
	}
	return -1;
}

static void zx279133_pon_write_tcont(struct zx279133_pon *pon,
				     unsigned int tcont_idx,
				     u16 alloc_id, bool enable)
{
	u32 off, entry, val;

	if (!pon || !pon->pon_base || tcont_idx >= 30)
		return;

	if (pon->pon_mode == ZTE_PON_MODE_GPON) {
		u32 bw_off = 0x94180 + 4U * (tcont_idx / 5U);
		u32 bw_shift = (tcont_idx % 5U) * 6U;
		u32 bw_val = readl(pon->pon_base + bw_off);

		bw_val &= ~(0x3fU << bw_shift);
		bw_val |= (tcont_idx & 0x3fU) << bw_shift;
		writel(bw_val, pon->pon_base + bw_off);

		entry = (alloc_id & 0xfffU) | (enable ? BIT(12) : 0U);
		if (tcont_idx == 0) {
			writel(entry, pon->pon_base + 0x9407c);
			return;
		}
		off = 0x94080 + 4U * ((tcont_idx - 1U) >> 1);
		val = readl(pon->pon_base + off);
		if (tcont_idx & 1U)
			val = (val & 0xffff0000U) | entry;
		else
			val = (val & 0x0000ffffU) | (entry << 16);
		writel(val, pon->pon_base + off);
		return;
	}
	if (pon->pon_mode != ZTE_PON_MODE_XGPON &&
	    pon->pon_mode != ZTE_PON_MODE_XGSPON)
		return;

	off = 0x5943c + 4 * ((tcont_idx + 1) >> 1);
	entry = (alloc_id & 0x3fff) | (enable ? BIT(14) : 0);
	val = readl(pon->pon_base + off);

	if (tcont_idx == 0 || (((tcont_idx + 1) & 1) == 0))
		val = (val & 0xffff0000) | entry;
	else
		val = (val & 0x0000ffff) | (entry << 16);

	writel(val, pon->pon_base + off);
}

/*
 * Drain & resynchronize PON_LP RX FIFO without gating 0x280000 off beforehand.
 * Handles orphan mid-packet chunks (SOP == 0) cleanly by advancing 0x18..0x24
 * until EOP (BIT(1)) and popping 0x280028 once per packet until pkt_cnt == 0.
 * Caller holds pon->omci_fifo_lock.
 */
static void zx279133_pon_sync_drain_rx_fifo_locked(struct zx279133_pon *pon)
{
	void __iomem *lp = pon->pon_base + 0x280000;
	unsigned int pkt_guard, chunk_guard;

	writel(0x000001ff, lp + 0x54); /* Mask PON_LP IRQs during drain */
	writel(0x00000001, lp + 0x00); /* Ensure down_en=1 so FIFO head advances */

	for (pkt_guard = 0; pkt_guard < 36; pkt_guard++) {
		u32 pkt_cnt = readl(lp + 0x2c) & 0xffU;
		u32 st = readl(lp + 0x14);

		if (!pkt_cnt && !(st & 0x03U))
			break;

		for (chunk_guard = 0; chunk_guard < 132; chunk_guard++) {
			st = readl(lp + 0x14);
			(void)readl(lp + 0x18);
			(void)readl(lp + 0x1c);
			(void)readl(lp + 0x20);
			(void)readl(lp + 0x24); /* Advances chunk FIFO head */
			if (st & BIT(1))        /* EOP reached */
				break;
			if (!pkt_cnt && !(readl(lp + 0x14) & 0x03U))
				break;
		}
		(void)readl(lp + 0x28); /* Pop packet descriptor */
	}

	writel(0x00000000, lp + 0xfc);
	writel(0x000000ff, lp + 0x100);
	writel(0xffffffff, lp + 0x104);
	writel(0x00000001, lp + 0x9c);
	writel(0x00000001, lp + 0x00);
	writel(pon->irq > 0 ? 0x00000060 : 0x000001ff, lp + 0x54);
}

static void zx279133_pon_init_omci_fifo(struct zx279133_pon *pon)
{
	void __iomem *base;
	bool up_lp_en, use_lp_rx;
	int i;

	if (!pon || !pon->pon_base)
		return;

	base = pon->pon_base + 0x280000;
	use_lp_rx = READ_ONCE(omci_rx_mode) != 0;
	up_lp_en = zx279133_pon_mode_is_lp(READ_ONCE(omci_tx_mode)) &&
		   !READ_ONCE(pon->service_ready);

	spin_lock_bh(&pon->omci_fifo_lock);
	if (use_lp_rx) {
		zx279133_pon_sync_drain_rx_fifo_locked(pon);
	} else {
		/*
		 * OEM np_133.ko (low_power_init / low_power_debug_set_down_en):
		 * PON_LP 0x17280000 (down_en=1) is P2 sleep mode and closes
		 * downstream PONMAC -> SDET -> SIPC -> SPA -> PPU -> IDM!
		 * Keep 0x280000=0 in normal operation so BOTH downstream
		 * Ethernet (SPA port 0 -> IDM WAN RX) AND downstream OMCI
		 * (SPA mem 14 -> IDM CPU RX word1 BIT(15)) reach the NPU.
		 */
		if (readl(base + 0x00) & 0x01)
			zx279133_pon_sync_drain_rx_fifo_locked(pon);
		writel(0x000001ff, base + 0x54);
		writel(0x00000000, base + 0xfc);
		writel(0x00000000, base + 0x00);
	}
	for (i = 0; i < 100; i++) {
		if ((readl(base + 0x98) & 0xfff) == 0xaaa)
			break;
		udelay(2);
	}
	writel(up_lp_en ? 0x00000001 : 0x00000000, base + 0x58);
	spin_unlock_bh(&pon->omci_fifo_lock);

	writel(1, pon->pon_base + 0x0080);
	writel((readl(pon->pon_base + 0x24) & ~BIT(0)) | BIT(16),
	       pon->pon_base + 0x24);
	if (pon->pon_mode == ZTE_PON_MODE_XGPON ||
	    pon->pon_mode == ZTE_PON_MODE_XGSPON)
		writel(readl(pon->pon_base + 0x58800) | 0x0d,
		       pon->pon_base + 0x58800);
	writel(readl(pon->pon_base + 0x140100) | BIT(2), pon->pon_base + 0x140100);
	writel(readl(pon->pon_base + 0x140300) | BIT(2), pon->pon_base + 0x140300);
	writel(0x000003ff, pon->pon_base + 0x140000);

	if (pon->pon_onu_id < 0x3fe) {
		if (pon->pon_mode == ZTE_PON_MODE_GPON)
			writel(((u32)(pon->pon_onu_id & 0xfffU) << 20) | BIT(0),
			       pon->pon_base + 0x90000);
		else if (pon->pon_mode == ZTE_PON_MODE_XGPON ||
			 pon->pon_mode == ZTE_PON_MODE_XGSPON)
			writel(pon->pon_onu_id, pon->pon_base + 0x59200);
		zx279133_pon_write_tcont(pon, 0, pon->pon_onu_id, true);
		zx279133_pon_cam_write(pon, pon->pon_onu_id, 2);
		zx279133_pon_ugem_write(pon, pon->pon_onu_id, false);
		writel(pon->pon_onu_id, pon->pon_base + 0x140008);
		WRITE_ONCE(pon->omcc_gem_id, pon->pon_onu_id);
		pon->omci_configured_onu_id = pon->pon_onu_id;
	}
	if (pon->pon_mode == ZTE_PON_MODE_XGPON ||
	    pon->pon_mode == ZTE_PON_MODE_XGSPON) {
		zx279133_pon_cam_write(pon, 0x3ff, 1);
		zx279133_pon_cam_write(pon, 0x3fe, 1);
	}

	dev_info(pon->dev,
		 "SG351 PON: OMCI RX/TX ready (rx=%s, onu_id=%u, 0x280000=%#x, 0x280054=%#x, 0x280058=%#x)\n",
		 zx279133_pon_rx_mode_name(use_lp_rx ? 1U : 0U),
		 pon->pon_onu_id, readl(base + 0x00),
		 readl(base + 0x54), readl(base + 0x58));
}

/*
 * Softirq-safe OMCI downstream frame ingest shared by native IDM CPU RX
 * (word1 & BIT(15), matching OEM plat_132.ko cpu_net_rx -> cpu_omci_rx)
 * and legacy PON_LP FIFO fallback.
 */
static bool zx279133_pon_ingest_omci_frame(struct zx279133_pon *pon,
					   const u8 *frame, size_t desc_len,
					   bool from_idm)
{
	size_t pdu_len = 0, wire_len = 0;
	u8 mic_ok = 1;
	bool woke = false;
	unsigned long qflags;

	if (!pon || !frame || desc_len < 14 || !pon->rx_ring)
		return false;

	if (frame[3] == 0x0a) {
		if (desc_len < 48)
			return false;
		pdu_len = 44;
		wire_len = 48;
	} else if (frame[3] == 0x0b) {
		u16 content_len = get_unaligned_be16(&frame[8]);

		if (content_len > (ZTE_PON_OMCI_MAX_PDU - 10U))
			return false;
		pdu_len = 10U + (size_t)content_len;
		wire_len = pdu_len + 4U;
		if (wire_len > desc_len)
			return false;
	} else {
		return false;
	}

	if (pon->pon_mode == ZTE_PON_MODE_XGPON ||
	    pon->pon_mode == ZTE_PON_MODE_XGSPON) {
		u8 cur_ik[16], prev_ik[16], pend_ik[16], alt_ik[16];
		bool keys_derived, has_prev, has_custom, has_alt, verified;
		u8 defer_pkts;

		spin_lock_bh(&pon->omci_tx_lock);
		keys_derived = pon->keys_derived;
		has_prev = pon->has_prev_omci_ik;
		has_custom = pon->has_custom_msk;
		has_alt = pon->has_alt_msk;
		verified = pon->omci_mic_verified;
		defer_pkts = pon->omci_ik_defer_pkts;
		if (keys_derived) {
			memcpy(cur_ik, pon->omci_ik, 16);
			if (has_prev)
				memcpy(prev_ik, pon->prev_omci_ik, 16);
			if (has_custom)
				memcpy(pend_ik, pon->pending_omci_ik, 16);
			if (has_alt)
				memcpy(alt_ik, pon->alt_omci_ik, 16);
		}
		spin_unlock_bh(&pon->omci_tx_lock);

		if (keys_derived) {
			u8 exp_mic[4], alt_mic[4];
			bool matched = false;

			zx279133_pon_calc_omci_mic_var(cur_ik, frame,
						       pdu_len, 0x01, exp_mic);
			if (!memcmp(exp_mic, &frame[pdu_len], 4)) {
				matched = true;
				if (has_prev && !defer_pkts) {
					spin_lock_bh(&pon->omci_tx_lock);
					if (pon->has_prev_omci_ik &&
					    !pon->omci_ik_defer_pkts)
						pon->has_prev_omci_ik = false;
					spin_unlock_bh(&pon->omci_tx_lock);
				}
			} else if (has_prev) {
				zx279133_pon_calc_omci_mic_var(prev_ik, frame,
							       pdu_len, 0x01,
							       alt_mic);
				if (!memcmp(alt_mic, &frame[pdu_len], 4)) {
					spin_lock_bh(&pon->omci_tx_lock);
					memcpy(pon->pending_omci_ik,
					       pon->omci_ik, 16);
					memcpy(pon->omci_ik, pon->prev_omci_ik,
					       16);
					pon->has_prev_omci_ik = false;
					pon->omci_ik_defer_pkts = 0;
					spin_unlock_bh(&pon->omci_tx_lock);
					matched = true;
				}
			} else if (has_custom) {
				zx279133_pon_calc_omci_mic_var(pend_ik, frame,
							       pdu_len, 0x01,
							       alt_mic);
				if (!memcmp(alt_mic, &frame[pdu_len], 4)) {
					spin_lock_bh(&pon->omci_tx_lock);
					memcpy(pon->omci_ik,
					       pon->pending_omci_ik, 16);
					memcpy(pon->ploam_ik,
					       pon->alt_ploam_ik, 16);
					pon->has_prev_omci_ik = false;
					pon->omci_ik_defer_pkts = 0;
					spin_unlock_bh(&pon->omci_tx_lock);
					matched = true;
				}
			} else if (!verified && !has_custom && has_alt) {
				zx279133_pon_calc_omci_mic_var(alt_ik, frame,
							       pdu_len, 0x01,
							       alt_mic);
				if (!memcmp(alt_mic, &frame[pdu_len], 4)) {
					spin_lock_bh(&pon->omci_tx_lock);
					memcpy(pon->omci_ik, pon->alt_omci_ik,
					       16);
					memcpy(pon->ploam_ik,
					       pon->alt_ploam_ik_init, 16);
					memcpy(pon->kek, pon->alt_kek, 16);
					memcpy(pon->pon_regid_bytes,
					       pon->alt_regid_bytes, 36);
					pon->regid_hw_sync_pending = true;
					spin_unlock_bh(&pon->omci_tx_lock);
					if (pon->wq && !READ_ONCE(pon->stopping))
						mod_delayed_work(pon->wq,
								 &pon->pon_work,
								 0);
					matched = true;
					dev_info(pon->dev,
						 "SG351 PON: auto-locked alternate RegID/LOID MSK on first O5 OMCI frame\n");
				}
			}

			mic_ok = matched ? 1 : 0;
			if (matched) {
				if (!READ_ONCE(pon->omci_mic_verified)) {
					WRITE_ONCE(pon->omci_mic_verified, true);
					dev_info(pon->dev,
						 "SG351 PON: Downstream OMCI-MIC verified OK (path=%s, TID=%#x, len=%zu)\n",
						 from_idm ? "idm" : "pon_lp",
						 get_unaligned_be16(&frame[0]),
						 wire_len);
				}
			} else {
				dev_warn_ratelimited(pon->dev,
					"SG351 PON: Downstream OMCI-MIC mismatch (path=%s, TID=%#x rx=%08x calc=%08x)\n",
					from_idm ? "idm" : "pon_lp",
					get_unaligned_be16(&frame[0]),
					get_unaligned_be32(&frame[pdu_len]),
					get_unaligned_be32(exp_mic));
			}
		}
	}

	zx279133_pon_record_omci_cap(pon, frame, pdu_len, 1, mic_ok);

	spin_lock_irqsave(&pon->omci_rx_q_lock, qflags);
	pon->omci_rx_cnt++;
	if (from_idm)
		pon->idm_omci_rx_cnt++;
	if (pon->rx_count < ZX279133_PON_RX_RING_SIZE) {
		struct zx279133_pon_rx_slot *slot =
			&pon->rx_ring[pon->rx_tail];

		slot->len = (u16)pdu_len;
		memcpy(slot->data, frame, pdu_len);
		pon->rx_tail = (pon->rx_tail + 1U) % ZX279133_PON_RX_RING_SIZE;
		pon->rx_count++;
		woke = true;
	} else {
		pon->rx_ring_drops++;
	}
	spin_unlock_irqrestore(&pon->omci_rx_q_lock, qflags);

	return woke;
}

static void zx279133_pon_hw_rx_omci_internal(const u8 *data, unsigned int len,
					     u32 word1, bool inject)
{
	struct zx279133_pon *pon;
	unsigned long flags;
	bool woke = false;

	if (!data)
		return;

	rcu_read_lock();
	pon = rcu_dereference(g_zx279133_pon);
	if (!pon) {
		rcu_read_unlock();
		return;
	}

	spin_lock_irqsave(&pon->omci_rx_q_lock, flags);
	pon->idm_omci_cb_cnt++;
	pon->idm_omci_last_word1 = word1;
	pon->idm_omci_last_len = (u16)min_t(unsigned int, len, U16_MAX);
	memset(pon->idm_omci_last_hdr, 0, sizeof(pon->idm_omci_last_hdr));
	memcpy(pon->idm_omci_last_hdr, data,
	       min_t(unsigned int, len, sizeof(pon->idm_omci_last_hdr)));
	spin_unlock_irqrestore(&pon->omci_rx_q_lock, flags);

	if (zx279133_pon_mode_is_epon(READ_ONCE(pon->pon_mode)) ||
	    (inject && len >= ETH_HLEN && data[12] == 0x88 && data[13] == 0x09)) {
		if (!READ_ONCE(pon->stopping) &&
		    (READ_ONCE(pon->pon_initialized) ||
		     READ_ONCE(pon->loopback_o5) || inject) &&
		    pon->rx_ring &&
		    len >= ETH_HLEN && len <= ZTE_PON_OMCI_MAX_PDU &&
		    data[12] == 0x88 && data[13] == 0x09) {
			unsigned long qflags;

			zx279133_pon_record_omci_cap(pon, data, len, 1, true);
			spin_lock_irqsave(&pon->omci_rx_q_lock, qflags);
			pon->epon_oam_rx_cnt++;
			pon->omci_rx_cnt++;
			if (pon->rx_count < ZX279133_PON_RX_RING_SIZE) {
				struct zx279133_pon_rx_slot *slot =
					&pon->rx_ring[pon->rx_tail];

				slot->len = (u16)len;
				memcpy(slot->data, data, len);
				pon->rx_tail = (pon->rx_tail + 1U) %
					       ZX279133_PON_RX_RING_SIZE;
				pon->rx_count++;
				woke = true;
			} else {
				pon->rx_ring_drops++;
			}
			spin_unlock_irqrestore(&pon->omci_rx_q_lock, qflags);
		}
		rcu_read_unlock();
		if (woke)
			wake_up_interruptible_all(&g_zte_pon_waitq);
		return;
	}

	if (READ_ONCE(pon->stopping) || !pon->rx_ring) {
		rcu_read_unlock();
		return;
	}
	if (!inject && !READ_ONCE(pon->loopback_o5) &&
	    (!READ_ONCE(pon->pon_initialized) ||
	     READ_ONCE(pon->pon_onu_state) < 4)) {
		rcu_read_unlock();
		return;
	}

	woke = zx279133_pon_ingest_omci_frame(pon, data, len, true);
	rcu_read_unlock();
	if (woke)
		wake_up_interruptible_all(&g_zte_pon_waitq);
}

void zx279133_pon_hw_rx_omci(const u8 *data, unsigned int len, u32 word1)
{
	zx279133_pon_hw_rx_omci_internal(data, len, word1, false);
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_rx_omci);

/*
 * Legacy debug fallback: drain downstream OMCI frames from PON_LP FIFO
 * (0x280014..0x28002c). Only active when omci_rx_mode != 0.
 */
static void zx279133_pon_drain_omci_rx(struct zx279133_pon *pon)
{
	u8 *frame;
	void __iomem *lp;
	unsigned int budget = 32;
	bool woke = false;

	if (!READ_ONCE(omci_rx_mode) || !zx279133_pon_mmio_ready(pon) ||
	    pon->pon_onu_state < 4 || !pon->rx_ring)
		return;

	lockdep_assert_held(&pon->hw_lock);
	frame = pon->omci_rx_scratch;

	lp = pon->pon_base + 0x280000;

	while (budget-- > 0) {
		size_t pos = 0, chunk;
		bool got_eop = false, overflow = false;
		u32 pkt_cnt, status = 0, desc = 0, desc_len;

		if (READ_ONCE(pon->rx_count) >= ZX279133_PON_RX_RING_SIZE)
			break;

		spin_lock_bh(&pon->omci_fifo_lock);
		if (!zx279133_pon_mmio_ready(pon) || pon->pon_onu_state < 4) {
			spin_unlock_bh(&pon->omci_fifo_lock);
			break;
		}

		if (unlikely(!(readl(lp + 0x00) & 0x01) ||
			     (readl(lp + 0xfc) & 0x01)))
			zx279133_pon_sync_drain_rx_fifo_locked(pon);

		pkt_cnt = readl(lp + 0x2c) & 0xffU;
		if (!pkt_cnt) {
			spin_unlock_bh(&pon->omci_fifo_lock);
			break;
		}

		for (chunk = 0; chunk < 128; chunk++) {
			u32 w0, w1, w2, w3;

			status = readl(lp + 0x14);
			/* ONLY chunk == 0 carries SOP (BIT(0)); middle chunks are 0x00! */
			if (chunk == 0 && unlikely(!(status & BIT(0)))) {
				pon->omci_fifo_recoveries++;
				zx279133_pon_sync_drain_rx_fifo_locked(pon);
				spin_unlock_bh(&pon->omci_fifo_lock);
				dev_warn_ratelimited(pon->dev,
					"SG351 PON: OMCI RX missing SOP on chunk 0 (pkt_cnt=%u, st=%#x), resynced\n",
					pkt_cnt, status);
				goto out_wake;
			}

			w0 = readl(lp + 0x18);
			w1 = readl(lp + 0x1c);
			w2 = readl(lp + 0x20);
			w3 = readl(lp + 0x24);

			if (pos + 16 <= sizeof(pon->omci_rx_scratch)) {
				put_unaligned_be32(w0, &frame[pos + 0]);
				put_unaligned_be32(w1, &frame[pos + 4]);
				put_unaligned_be32(w2, &frame[pos + 8]);
				put_unaligned_be32(w3, &frame[pos + 12]);
				pos += 16;
			} else {
				overflow = true;
			}

			if (status & BIT(1)) {
				got_eop = true;
				break;
			}
		}

		if (unlikely(!got_eop)) {
			pon->omci_fifo_recoveries++;
			zx279133_pon_sync_drain_rx_fifo_locked(pon);
			spin_unlock_bh(&pon->omci_fifo_lock);
			dev_warn_ratelimited(pon->dev,
				"SG351 PON: OMCI RX missing EOP after 128 chunks, resynced\n");
			goto out_wake;
		}

		desc = readl(lp + 0x28);
		spin_unlock_bh(&pon->omci_fifo_lock);

		if (unlikely(overflow || (desc & BIT(31)) || !(desc & BIT(30))))
			continue;

		desc_len = desc & 0x3fffU;
		if (unlikely(desc_len < 14 || desc_len > pos ||
			     (pos - desc_len) >= 16)) {
			spin_lock_bh(&pon->omci_fifo_lock);
			pon->omci_fifo_recoveries++;
			zx279133_pon_sync_drain_rx_fifo_locked(pon);
			spin_unlock_bh(&pon->omci_fifo_lock);
			dev_warn_ratelimited(pon->dev,
				"SG351 PON: OMCI RX desc/chunk mismatch (desc=%#x, pos=%zu), resynced\n",
				desc, pos);
			goto out_wake;
		}

		if (zx279133_pon_ingest_omci_frame(pon, frame, desc_len, false))
			woke = true;
	}

out_wake:
	if (woke)
		wake_up_interruptible_all(&g_zte_pon_waitq);
}

static int zx279133_pon_lp_send_omci(struct zx279133_pon *pon,
				     const u8 *frame, size_t wire_len,
				     uint lp_mode)
{
	void __iomem *base = pon->pon_base + 0x280000;
	size_t chunks = (wire_len + 15) / 16;
	uint shift = READ_ONCE(lp_gem_shift);
	u32 prev_all, gem_field = 0U, tx_ctrl;
	size_t c;
	int i;

	lockdep_assert_held(&pon->hw_lock);

	if (!(readl(base + 0x58) & 0x01)) {
		for (i = 0; i < 20; i++) {
			if ((readl(base + 0x98) & 0xfff) == 0xaaa)
				break;
			usleep_range(10, 20);
		}
		writel(0x00000001, base + 0x58);
	}

	prev_all = readl(base + 0x134);
	for (c = 0; c < chunks; c++) {
		u8 block[16] = { 0 };
		size_t copy_len = min_t(size_t, 16, wire_len - c * 16);

		memcpy(block, frame + c * 16, copy_len);
		writel(get_unaligned_be32(&block[0]), base + 0x6c);
		writel(get_unaligned_be32(&block[4]), base + 0x70);
		writel(get_unaligned_be32(&block[8]), base + 0x74);
		writel(get_unaligned_be32(&block[12]), base + 0x78);
	}

	if (lp_mode == 3)
		gem_field = ((u32)(pon->pon_onu_id & 0xffffU)) << 16;
	else if (lp_mode == 4 && shift >= 17 && shift < 32)
		gem_field = ((u32)(pon->pon_onu_id & 0x7fffU)) << shift;

	tx_ctrl = gem_field | BIT(16) | (wire_len & 0x7ffU);
	WRITE_ONCE(pon->last_tx_ctrl, tx_ctrl);
	writel(tx_ctrl, base + 0x7c);

	for (i = 0; i < 60; i++) {
		if (readl(base + 0x134) != prev_all)
			break;
		usleep_range(50, 100);
	}

	if (!zx279133_pon_mode_is_lp(READ_ONCE(omci_tx_mode)) ||
	    READ_ONCE(pon->service_ready)) {
		for (i = 0; i < 20; i++) {
			if ((readl(base + 0x98) & 0xfff) == 0xaaa)
				break;
			usleep_range(10, 20);
		}
		writel(0x00000000, base + 0x58);
	}

	return 0;
}

static int zx279133_pon_send_omci_pdu(struct zx279133_pon *pon,
				      const u8 *pdu, size_t pdu_len)
{
	uint mode = READ_ONCE(omci_tx_mode);
	u8 *tx_buf;
	size_t wire_len;
	u16 gemport_id;
	bool use_lp, mmio_ok, is_loopback;
	int ret = 0;

	if (!pon || !pdu || pdu_len < 10 ||
	    pdu_len > ZTE_PON_OMCI_MAX_PDU)
		return -EINVAL;

	wire_len = pdu_len + 4;
	tx_buf = kmalloc(wire_len, GFP_KERNEL);
	if (!tx_buf)
		return -ENOMEM;

	mutex_lock(&pon->hw_lock);
	if (pon->stopping ||
	    (!READ_ONCE(pon->pon_initialized) && !READ_ONCE(pon->loopback_o5)) ||
	    pon->pon_onu_state != 5 || pon->pon_onu_id >= 0x3fe) {
		mutex_unlock(&pon->hw_lock);
		kfree(tx_buf);
		return -ENETDOWN;
	}

	gemport_id = pon->pon_onu_id & 0x3ff;
	is_loopback = READ_ONCE(pon->loopback_o5);
	mmio_ok = zx279133_pon_mmio_ready(pon);
	use_lp = zx279133_pon_mode_is_lp(mode);

	if (!mmio_ok && (use_lp || !is_loopback)) {
		mutex_unlock(&pon->hw_lock);
		kfree(tx_buf);
		return -ENETDOWN;
	}

	/* Brief omci_tx_lock section: copy PDU + compute/advance MIC only. */
	spin_lock_bh(&pon->omci_tx_lock);
	memcpy(tx_buf, pdu, pdu_len);
	if ((pon->pon_mode == ZTE_PON_MODE_XGPON ||
	     pon->pon_mode == ZTE_PON_MODE_XGSPON) &&
	    pon->keys_derived) {
		const u8 *sign_key = pon->omci_ik;

		if (pon->omci_ik_defer_pkts > 0 && pon->has_prev_omci_ik) {
			sign_key = pon->prev_omci_ik;
			pon->omci_ik_defer_pkts--;
			if (pon->omci_ik_defer_pkts == 0) {
				memcpy(pon->omci_ik, pon->pending_omci_ik, 16);
				memcpy(pon->ploam_ik, pon->alt_ploam_ik, 16);
			}
		}
		zx279133_pon_calc_omci_mic_var(sign_key, pdu, pdu_len, 0x02,
					       &tx_buf[pdu_len]);
	} else {
		memset(&tx_buf[pdu_len], 0, 4);
	}
	spin_unlock_bh(&pon->omci_tx_lock);

	if (use_lp) {
		ret = zx279133_pon_lp_send_omci(pon, tx_buf, wire_len, mode);
		if (!ret)
			WRITE_ONCE(pon->omci_active_tx_path, 2);
	} else {
		if (mmio_ok && pon->pon_base) {
			void __iomem *lp = pon->pon_base + 0x280000;

			if (readl(lp + 0x58) & 0x01)
				writel(0x00000000, lp + 0x58);
		}
		ret = zx279133_pon_ops_omci_xmit(tx_buf, wire_len, gemport_id,
						 mode == 1);
		if (!ret)
			WRITE_ONCE(pon->omci_active_tx_path, 1);
	}

	if (!ret)
		pon->omci_tx_cnt++;
	mutex_unlock(&pon->hw_lock);

	if (!ret)
		zx279133_pon_record_omci_cap(pon, pdu, pdu_len, 2, 1);

	memzero_explicit(tx_buf, wire_len);
	kfree(tx_buf);
	return ret;
}

static inline bool zx279133_pon_vid_is_wild(u16 vid)
{
	return vid == ZTE_PON_VLAN_UNSPEC || vid == ZTE_PON_VLAN_UNTAGGED;
}

bool zx279133_pon_hw_is_active(void)
{
	struct zx279133_pon *pon;
	bool active = false;

	rcu_read_lock();
	pon = rcu_dereference(g_zx279133_pon);
	if (pon && !READ_ONCE(pon->stopping) && !READ_ONCE(pon->disabled))
		active = READ_ONCE(pon->pon_initialized) ||
			 READ_ONCE(pon->loopback_o5);
	rcu_read_unlock();
	return active;
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_is_active);

bool zx279133_pon_hw_is_epon(void)
{
	struct zx279133_pon *pon;
	bool is_epon = false;

	rcu_read_lock();
	pon = rcu_dereference(g_zx279133_pon);
	if (pon)
		is_epon = zx279133_pon_mode_is_epon(READ_ONCE(pon->pon_mode));
	rcu_read_unlock();
	return is_epon;
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_is_epon);

static bool zx279133_pon_host_consumes_vid(struct net_device *ndev,
					   __be16 proto, u16 vid)
{
	bool used = false;

	if (!ndev || vid < 1 || vid >= VLAN_VID_MASK)
		return false;
	rcu_read_lock();
	if (__vlan_find_dev_deep_rcu(ndev, proto, vid)) {
		used = true;
	} else if (proto == htons(ETH_P_8021Q) && netif_is_bridge_port(ndev)) {
		struct net_device *br = netdev_master_upper_dev_get_rcu(ndev);
		struct bridge_vlan_info vinfo;
		u16 br_proto = 0;

		if (br && br_vlan_enabled(br) &&
		    !br_vlan_get_proto(br, &br_proto) &&
		    br_proto == ETH_P_8021Q &&
		    !br_vlan_get_info_rcu(ndev, vid, &vinfo) &&
		    !(vinfo.flags & BRIDGE_VLAN_INFO_UNTAGGED))
			used = true;
	}
	rcu_read_unlock();
	return used;
}

int zx279133_pon_hw_flow_gem(u16 vlan_id, u8 pcp, u16 *gem_id,
			     u8 *tcont_or_llid, bool *is_epon_out)
{
	struct zx279133_pon *pon;
	u8 pbit_bit = BIT(pcp & 7U);
	int best_score = -1, ret = 0;
	bool best_need_xlate = false;
	u8 best_tcont = 0, fallback_tcont = 0;
	u16 best_gem = 0, fallback_gem = 0;
	bool is_epon;
	unsigned int i;

	if (is_epon_out)
		*is_epon_out = false;
	if (!gem_id)
		return -EAGAIN;

	rcu_read_lock();
	pon = rcu_dereference(g_zx279133_pon);
	if (!pon || READ_ONCE(pon->stopping) ||
	    READ_ONCE(pon->pon_onu_state) != 5) {
		ret = -EAGAIN;
		goto out_rcu;
	}

	if (vlan_id == ZTE_PON_VLAN_UNTAGGED || vlan_id == ZTE_PON_VLAN_UNSPEC)
		vlan_id = 0;

	is_epon = zx279133_pon_mode_is_epon(READ_ONCE(pon->pon_mode));
	if (!READ_ONCE(pon->service_ready)) {
		ret = -EAGAIN;
		goto out_rcu;
	}
	if (is_epon && !zx279133_pon_epon_tx_ready(pon)) {
		ret = -EAGAIN;
		goto out_rcu;
	}

	spin_lock_bh(&pon->path_lock);
	for (i = 0; i < pon->flow_count; i++) {
		const struct zx279133_pon_flow_entry *f = &pon->flows[i];
		bool pbit_ok = !!(f->pbit_mask & pbit_bit);
		bool need_xlate = false;
		int score = 0;

		if (f->multicast || (!is_epon && (!f->tcont_idx || !f->gem_id)))
			continue;

		if (!is_epon && !fallback_gem) {
			fallback_gem = f->gem_id;
			fallback_tcont = f->tcont_idx;
		}

		if (vlan_id) {
			if (f->ani_vid == vlan_id) {
				score = pbit_ok ? 6 : 5;
			} else if (f->uni_vid == vlan_id) {
				score = pbit_ok ? 4 : 3;
				if (f->vlan_act == ZTE_PON_VLAN_TRANSLATE &&
				    f->uni_vid != f->ani_vid)
					need_xlate = true;
			} else if (f->uni_vid == ZTE_PON_VLAN_UNSPEC ||
				   f->ani_vid == ZTE_PON_VLAN_UNSPEC) {
				score = pbit_ok ? 2 : 1;
			}
		} else {
			if (f->uni_vid == ZTE_PON_VLAN_UNTAGGED) {
				if (f->vlan_act == ZTE_PON_VLAN_PUSH_ANI &&
				    f->ani_vid >= 1 && f->ani_vid < VLAN_VID_MASK) {
					score = pbit_ok ? 4 : 3;
					need_xlate = true;
				} else {
					score = pbit_ok ? 6 : 5;
				}
			} else if (f->uni_vid == ZTE_PON_VLAN_UNSPEC) {
				score = pbit_ok ? 2 : 1;
			}
		}

		if (score > best_score) {
			best_score = score;
			best_tcont = f->tcont_idx;
			best_gem = f->gem_id;
			best_need_xlate = need_xlate;
			if (score == 6)
				break;
		}
	}
	spin_unlock_bh(&pon->path_lock);

	if (best_score > 0 && best_need_xlate) {
		ret = -EOPNOTSUPP;
		goto out_rcu;
	}

	if (is_epon) {
		u8 llid;

		if (!zx279133_pon_epon_tx_ready(pon)) {
			ret = -EAGAIN;
			goto out_rcu;
		}
		llid = (u8)READ_ONCE(pon->pon_onu_id);
		if (vlan_id >= VLAN_VID_MASK) {
			ret = -EOPNOTSUPP;
			goto out_rcu;
		}
		*gem_id = llid;
		if (tcont_or_llid)
			*tcont_or_llid = llid;
		if (is_epon_out)
			*is_epon_out = true;
		goto out_rcu;
	}

	{
		u32 ctrl = READ_ONCE(pon->tx_pon_control);
		u16 primary_gem = (ctrl != ZX279133_PON_TX_IDLE) ?
				  (u16)(ctrl & 0xffffU) : 0;

		if ((best_score <= 0 || !best_gem) &&
		    vlan_id >= 1 && vlan_id < VLAN_VID_MASK) {
			if (fallback_gem && fallback_tcont) {
				best_gem = fallback_gem;
				best_tcont = fallback_tcont;
			} else if (primary_gem && ((ctrl >> 19) & 0x3fU)) {
				best_gem = primary_gem;
				best_tcont = (u8)((ctrl >> 19) & 0x3fU);
			}
		}

		/*
		 * ACL #164 offload on out_port=0 tags egress with the single
		 * primary GEM programmed in pon_base+0x140004; reject secondary
		 * unicast GEMs so they stay on the CPU software path.
		 */
		if (!best_gem || !best_tcont || !primary_gem ||
		    best_gem != primary_gem) {
			ret = -EOPNOTSUPP;
			goto out_rcu;
		}
	}

	*gem_id = best_gem;
	if (tcont_or_llid)
		*tcont_or_llid = best_tcont;
	if (is_epon_out)
		*is_epon_out = false;
out_rcu:
	rcu_read_unlock();
	return ret;
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_flow_gem);

u32 zx279133_pon_hw_select_tx_ctrl(const struct sk_buff *skb)
{
	struct zx279133_pon *pon;
	u16 wire_vid = ZTE_PON_VLAN_UNTAGGED;
	u8 pcp = 0, pbit_bit, qid;
	int best_score = -1;
	u8 best_tcont = 0;
	u16 best_gem = 0;
	u32 ctrl = ZX279133_PON_TX_IDLE;
	unsigned int i;

	rcu_read_lock();
	pon = rcu_dereference(g_zx279133_pon);
	if (!pon || READ_ONCE(pon->stopping))
		goto out_rcu;
	if (!skb) {
		ctrl = READ_ONCE(pon->tx_pon_control);
		goto out_rcu;
	}

	if (skb_vlan_tag_present(skb)) {
		u16 tci = skb_vlan_tag_get(skb);

		wire_vid = tci & VLAN_VID_MASK;
		pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
	} else if (skb_headlen(skb) >= VLAN_ETH_HLEN) {
		const struct vlan_ethhdr *vhdr =
			(const struct vlan_ethhdr *)skb->data;

		if (eth_type_vlan(vhdr->h_vlan_proto)) {
			u16 tci = ntohs(vhdr->h_vlan_TCI);

			wire_vid = tci & VLAN_VID_MASK;
			pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
		}
	}

	qid = READ_ONCE(pon_tx_pcp_queue) ? (pcp & 7U) : 0U;

	if (zx279133_pon_mode_is_epon(READ_ONCE(pon->pon_mode))) {
		u8 llid;

		if (!zx279133_pon_epon_tx_ready(pon))
			goto out_rcu;
		llid = (u8)READ_ONCE(pon->pon_onu_id);
		ctrl = 0x08000000U |
		       (((((u32)llid << 4) | qid) & 0x1ffU) << 16) |
		       (llid & 0xffffU);
		goto out_rcu;
	}

	pbit_bit = BIT(pcp & 7U);

	spin_lock_bh(&pon->path_lock);
	for (i = 0; i < pon->flow_count; i++) {
		const struct zx279133_pon_flow_entry *f = &pon->flows[i];
		bool vid_exact, vid_wild, pbit_ok;
		int score = 0;

		if (f->multicast || !f->tcont_idx)
			continue;

		vid_exact = (wire_vid < VLAN_N_VID && f->ani_vid == wire_vid) ||
			    (wire_vid == ZTE_PON_VLAN_UNTAGGED &&
			     f->ani_vid == ZTE_PON_VLAN_UNTAGGED);
		vid_wild = zx279133_pon_vid_is_wild(f->ani_vid);
		pbit_ok = !!(f->pbit_mask & pbit_bit);

		if (vid_exact && pbit_ok)
			score = 4;
		else if (vid_exact)
			score = 3;
		else if (vid_wild && pbit_ok)
			score = 2;
		else if (vid_wild)
			score = 1;

		if (score > best_score) {
			best_score = score;
			best_tcont = f->tcont_idx;
			best_gem = f->gem_id;
			if (score == 4)
				break;
		}
	}
	spin_unlock_bh(&pon->path_lock);

	if (best_score <= 0)
		ctrl = READ_ONCE(pon->tx_pon_control);
	else
		ctrl = 0x08000000U |
		       (((((u32)best_tcont << 3) | qid) & 0x1ffU) << 16) |
		       (best_gem & 0xffffU);

out_rcu:
	rcu_read_unlock();
	return ctrl;
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_select_tx_ctrl);

int zx279133_pon_hw_tx_vlan_fixup(struct sk_buff **pskb)
{
	struct zx279133_pon *pon;
	struct sk_buff *skb;
	u16 host_vid = ZTE_PON_VLAN_UNTAGGED, target_ani = 0;
	u8 pcp = 0, pbit_bit;
	u8 target_act = ZTE_PON_VLAN_PASS, target_pbit_mask = 0;
	bool has_tag = false, has_prio = false;
	bool is_epon, has_exact_pass = false, matched_rewrite = false;
	unsigned int i;

	if (!pskb || !*pskb)
		return 0;

	rcu_read_lock();
	pon = rcu_dereference(g_zx279133_pon);
	if (!pon || READ_ONCE(pon->stopping) ||
	    !READ_ONCE(pon->has_vlan_rewrite)) {
		rcu_read_unlock();
		return 0;
	}

	skb = *pskb;
	if (skb->priority > 0 && skb->priority < 8U) {
		pcp = (u8)skb->priority;
		has_prio = true;
	}
	is_epon = zx279133_pon_mode_is_epon(READ_ONCE(pon->pon_mode));

	if (skb_vlan_tag_present(skb)) {
		skb = __vlan_hwaccel_push_inside(skb);
		if (!skb) {
			rcu_read_unlock();
			*pskb = NULL;
			return -ENOMEM;
		}
		*pskb = skb;
	}

	if (skb->len >= VLAN_ETH_HLEN) {
		const struct vlan_ethhdr *vhdr;

		if (!pskb_may_pull(skb, VLAN_ETH_HLEN)) {
			rcu_read_unlock();
			return -ENOMEM;
		}
		vhdr = (const struct vlan_ethhdr *)skb->data;
		if (eth_type_vlan(vhdr->h_vlan_proto)) {
			u16 tci = ntohs(vhdr->h_vlan_TCI);

			host_vid = tci & VLAN_VID_MASK;
			pcp = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
			has_tag = true;
		}
	}

	pbit_bit = BIT(pcp & 7U);

	spin_lock_bh(&pon->path_lock);
	for (i = 0; i < pon->flow_count; i++) {
		const struct zx279133_pon_flow_entry *f = &pon->flows[i];

		if (f->multicast || (!is_epon && !f->tcont_idx))
			continue;
		if (has_tag) {
			if (f->vlan_act == ZTE_PON_VLAN_PASS &&
			    (f->uni_vid == host_vid || f->ani_vid == host_vid)) {
				has_exact_pass = true;
			} else if (!matched_rewrite &&
				   f->uni_vid == host_vid &&
				   f->vlan_act == ZTE_PON_VLAN_TRANSLATE) {
				target_act = ZTE_PON_VLAN_TRANSLATE;
				target_ani = f->ani_vid;
				if (f->pbit_mask & pbit_bit)
					matched_rewrite = true;
			}
		} else {
			if (f->vlan_act == ZTE_PON_VLAN_PASS &&
			    f->uni_vid == ZTE_PON_VLAN_UNTAGGED &&
			    f->ani_vid == ZTE_PON_VLAN_UNTAGGED) {
				has_exact_pass = true;
			} else if (!matched_rewrite &&
				   f->uni_vid == ZTE_PON_VLAN_UNTAGGED &&
				   f->vlan_act == ZTE_PON_VLAN_PUSH_ANI) {
				target_act = ZTE_PON_VLAN_PUSH_ANI;
				target_ani = f->ani_vid;
				target_pbit_mask = f->pbit_mask;
				if (f->pbit_mask & pbit_bit)
					matched_rewrite = true;
			}
		}
	}
	spin_unlock_bh(&pon->path_lock);
	rcu_read_unlock();

	if (has_exact_pass)
		target_act = ZTE_PON_VLAN_PASS;

	if (target_act == ZTE_PON_VLAN_TRANSLATE && has_tag &&
	    target_ani >= 1 && target_ani < VLAN_VID_MASK &&
	    target_ani != host_vid) {
		struct vlan_ethhdr *wvhdr;

		if (skb_ensure_writable(skb, VLAN_ETH_HLEN))
			return -ENOMEM;
		wvhdr = (struct vlan_ethhdr *)skb->data;
		wvhdr->h_vlan_TCI = htons((ntohs(wvhdr->h_vlan_TCI) &
					   ~VLAN_VID_MASK) |
					  (target_ani & VLAN_VID_MASK));
	} else if (target_act == ZTE_PON_VLAN_PUSH_ANI && !has_tag &&
		   target_ani >= 1 && target_ani < VLAN_VID_MASK) {
		u16 tci;
		u8 push_pcp = pcp;

		if (!has_prio && target_pbit_mask &&
		    target_pbit_mask != 0xffU)
			push_pcp = (u8)__ffs(target_pbit_mask);
		tci = ((u16)(push_pcp & 7U) << VLAN_PRIO_SHIFT) |
		      (target_ani & VLAN_VID_MASK);
		skb = vlan_insert_tag_set_proto(skb, htons(ETH_P_8021Q), tci);
		if (!skb) {
			*pskb = NULL;
			return -ENOMEM;
		}
		*pskb = skb;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_tx_vlan_fixup);

void zx279133_pon_hw_rx_fixup(struct sk_buff *skb)
{
	struct zx279133_pon *pon;
	const struct vlan_ethhdr *vhdr;
	u16 tci, ani_vid, target_uni = 0;
	u8 target_act = ZTE_PON_VLAN_PASS;
	__be16 vproto;
	bool is_mc;
	unsigned int i;

	if (!skb || skb->len < VLAN_ETH_HLEN)
		return;

	rcu_read_lock();
	pon = rcu_dereference(g_zx279133_pon);
	if (!pon || READ_ONCE(pon->stopping) ||
	    !READ_ONCE(pon->has_vlan_rewrite)) {
		rcu_read_unlock();
		return;
	}

	if (!pskb_may_pull(skb, VLAN_ETH_HLEN)) {
		rcu_read_unlock();
		return;
	}

	vhdr = (const struct vlan_ethhdr *)skb->data;
	if (!eth_type_vlan(vhdr->h_vlan_proto)) {
		rcu_read_unlock();
		return;
	}

	vproto = vhdr->h_vlan_proto;
	tci = ntohs(vhdr->h_vlan_TCI);
	ani_vid = tci & VLAN_VID_MASK;
	if (!ani_vid) {
		rcu_read_unlock();
		return;
	}

	is_mc = is_multicast_ether_addr(vhdr->h_dest);
	spin_lock_bh(&pon->path_lock);
	for (i = 0; i < pon->flow_count; i++) {
		const struct zx279133_pon_flow_entry *f = &pon->flows[i];

		if (f->ani_vid != ani_vid)
			continue;
		if (f->vlan_act == ZTE_PON_VLAN_TRANSLATE ||
		    f->vlan_act == ZTE_PON_VLAN_PUSH_ANI) {
			if (f->multicast == is_mc) {
				target_act = f->vlan_act;
				target_uni = f->uni_vid;
				break;
			}
			if (target_act == ZTE_PON_VLAN_PASS) {
				target_act = f->vlan_act;
				target_uni = f->uni_vid;
			}
		}
	}
	spin_unlock_bh(&pon->path_lock);
	rcu_read_unlock();

	if (target_act == ZTE_PON_VLAN_TRANSLATE &&
	    target_uni >= 1 && target_uni < VLAN_VID_MASK &&
	    target_uni != ani_vid) {
		struct vlan_ethhdr *wvhdr;

		if (zx279133_pon_ops_host_consumes_vid(vproto, ani_vid))
			return;
		if (skb_ensure_writable(skb, VLAN_ETH_HLEN))
			return;
		wvhdr = (struct vlan_ethhdr *)skb->data;
		wvhdr->h_vlan_TCI = htons((tci & ~VLAN_VID_MASK) |
					  (target_uni & VLAN_VID_MASK));
	} else if (target_act == ZTE_PON_VLAN_PUSH_ANI) {
		if (zx279133_pon_ops_host_consumes_vid(vproto, ani_vid))
			return;
		if (skb_ensure_writable(skb, VLAN_ETH_HLEN))
			return;
		memmove(skb->data + VLAN_HLEN, skb->data, 2 * ETH_ALEN);
		skb_pull(skb, VLAN_HLEN);
		skb_reset_mac_header(skb);
	}
}
EXPORT_SYMBOL_GPL(zx279133_pon_hw_rx_fixup);

static int zx279133_pon_apply_flows_locked(struct zx279133_pon *pon,
					   const struct zte_pon_flow *uflows,
					   unsigned int count)
{
	struct zx279133_pon_flow_entry resolved[ZTE_PON_MAX_FLOWS];
	u16 slot_allocs[15];
	u16 primary_gem = 0, mc_gem = 0;
	u8 primary_tcont = 1;
	bool have_primary = false, need_rewrite = false;
	unsigned int i, j;

	if (count > ZTE_PON_MAX_FLOWS)
		return -EINVAL;

	for (i = 0; i < count; i++) {
		if (uflows[i].vlan_act > ZTE_PON_VLAN_PUSH_ANI)
			return -EINVAL;
		if (!uflows[i].multicast && uflows[i].alloc_id > 0x3fffU)
			return -EINVAL;
	}

	if (zx279133_pon_mmio_ready(pon)) {
		for (i = 0; i < pon->flow_count; i++) {
			u16 old_gem = pon->flows[i].gem_id;
			bool keep = false;

			if (old_gem == pon->pon_onu_id ||
			    old_gem == 0x3fe || old_gem == 0x3ff)
				continue;
			for (j = 0; j < count; j++) {
				if (uflows[j].gem_id == old_gem) {
					keep = true;
					break;
				}
			}
			if (!keep) {
				zx279133_pon_cam_write(pon, old_gem, 0);
				zx279133_pon_ugem_write(pon, old_gem, false);
			}
		}
	}

	memcpy(slot_allocs, pon->ploam_alloc_ids, sizeof(slot_allocs));

	if (count == 0) {
		spin_lock_bh(&pon->path_lock);
		pon->flow_count = 0;
		WRITE_ONCE(pon->has_vlan_rewrite, false);
		spin_unlock_bh(&pon->path_lock);
		if (zx279133_pon_mode_is_epon(pon->pon_mode) &&
		    pon->pon_onu_state == 5 && pon->pon_onu_id < 8)
			WRITE_ONCE(pon->tx_pon_control,
				   0x08000000U |
				   ((((u32)pon->pon_onu_id << 4) & 0x1ffU) << 16) |
				   pon->pon_onu_id);
		else
			WRITE_ONCE(pon->tx_pon_control, ZX279133_PON_TX_IDLE);
		if (zx279133_pon_mmio_ready(pon) &&
		    !zx279133_pon_mode_is_epon(pon->pon_mode)) {
			for (i = 0; i < 15; i++)
				zx279133_pon_write_tcont(pon, i + 1,
							 slot_allocs[i],
							 slot_allocs[i] != 0);
		}
		return 0;
	}

	memset(resolved, 0, sizeof(resolved));
	for (i = 0; i < count; i++) {
		resolved[i].alloc_id = uflows[i].alloc_id;
		resolved[i].gem_id = uflows[i].gem_id;
		resolved[i].uni_vid = uflows[i].uni_vid;
		resolved[i].ani_vid = uflows[i].ani_vid;
		resolved[i].pbit_mask = uflows[i].pbit_mask ? uflows[i].pbit_mask : 0xffU;
		resolved[i].vlan_act = uflows[i].vlan_act;
		resolved[i].multicast = !!uflows[i].multicast;
		resolved[i].aes_enable = !!uflows[i].aes_enable;
		resolved[i].tcont_idx = 0;

		if ((resolved[i].vlan_act == ZTE_PON_VLAN_TRANSLATE &&
		     resolved[i].uni_vid != resolved[i].ani_vid) ||
		    resolved[i].vlan_act == ZTE_PON_VLAN_PUSH_ANI)
			need_rewrite = true;

		if (!resolved[i].multicast && resolved[i].alloc_id != 0) {
			unsigned int max_slots =
				zx279133_pon_max_data_tconts(pon->pon_mode);
			unsigned int slot_idx = max_slots, free_idx = max_slots;

			for (j = 0; j < max_slots; j++) {
				if (slot_allocs[j] == resolved[i].alloc_id) {
					slot_idx = j;
					break;
				}
				if (free_idx == max_slots && slot_allocs[j] == 0)
					free_idx = j;
			}
			if (slot_idx == max_slots) {
				if (free_idx == max_slots)
					continue;
				slot_idx = free_idx;
				slot_allocs[slot_idx] = resolved[i].alloc_id;
			}
			resolved[i].tcont_idx = slot_idx + 1;
			if (!have_primary) {
				primary_gem = resolved[i].gem_id;
				primary_tcont = resolved[i].tcont_idx;
				have_primary = true;
			}
		}
	}

	spin_lock_bh(&pon->path_lock);
	memcpy(pon->flows, resolved, count * sizeof(*resolved));
	pon->flow_count = count;
	WRITE_ONCE(pon->has_vlan_rewrite, need_rewrite);
	spin_unlock_bh(&pon->path_lock);

	if (!zx279133_pon_mode_is_epon(pon->pon_mode) && have_primary)
		WRITE_ONCE(pon->tx_pon_control,
			   0x08000000U | (((u32)primary_tcont << 3) << 16) |
			   (primary_gem & 0xffffU));
	else if (zx279133_pon_mode_is_epon(pon->pon_mode) &&
		 pon->pon_onu_state == 5 && pon->pon_onu_id < 8)
		WRITE_ONCE(pon->tx_pon_control,
			   0x08000000U |
			   ((((u32)pon->pon_onu_id << 4) & 0x1ffU) << 16) |
			   pon->pon_onu_id);
	else
		WRITE_ONCE(pon->tx_pon_control, ZX279133_PON_TX_IDLE);

	if (zx279133_pon_mmio_ready(pon) &&
	    !zx279133_pon_mode_is_epon(pon->pon_mode)) {
		bool xgmac = (pon->pon_mode == ZTE_PON_MODE_XGPON ||
			      pon->pon_mode == ZTE_PON_MODE_XGSPON);

		if (xgmac)
			writel(readl(pon->pon_base + 0x58800) | 0x0000000d,
			       pon->pon_base + 0x58800);
		if (pon->pon_onu_id < 0x3fe) {
			if (pon->pon_mode == ZTE_PON_MODE_GPON)
				writel(((u32)(pon->pon_onu_id & 0xfffU) << 20) |
				       BIT(0), pon->pon_base + 0x90000);
			else if (xgmac)
				writel(pon->pon_onu_id, pon->pon_base + 0x59200);
			zx279133_pon_write_tcont(pon, 0, pon->pon_onu_id, true);
			zx279133_pon_cam_write(pon, pon->pon_onu_id, 2);
			zx279133_pon_ugem_write(pon, pon->pon_onu_id, false);
		}
		if (xgmac) {
			zx279133_pon_cam_write(pon, 0x3ff, 1);
			zx279133_pon_cam_write(pon, 0x3fe, 1);
		}

		for (i = 0; i < 15; i++)
			zx279133_pon_write_tcont(pon, i + 1, slot_allocs[i],
						 slot_allocs[i] != 0);

		for (i = 0; i < count; i++) {
			bool dup = false, is_mc = resolved[i].multicast;
			bool has_uc = !resolved[i].multicast, aes_en = resolved[i].aes_enable;

			for (j = 0; j < i; j++) {
				if (resolved[j].gem_id == resolved[i].gem_id) {
					dup = true;
					break;
				}
			}
			if (dup)
				continue;
			for (j = i + 1; j < count; j++) {
				if (resolved[j].gem_id != resolved[i].gem_id)
					continue;
				if (resolved[j].multicast)
					is_mc = true;
				else
					has_uc = true;
				if (resolved[j].aes_enable)
					aes_en = true;
			}
			if (is_mc && !mc_gem)
				mc_gem = resolved[i].gem_id;
			/*
			 * XGMAC DGEM CAM (0x5881c): BIT(1)=valid/enable,
			 * BIT(0)=multicast/broadcast. OEM zte_xgpon.ko writes
			 * 0x3 for multicast GEMs and 0x2 for unicast GEMs.
			 */
			zx279133_pon_cam_write(pon, resolved[i].gem_id,
					       is_mc ? 3U : 2U);
			if (has_uc) {
				bool ugem_aes = aes_en &&
					(xgmac ?
					 !!(readl(pon->pon_base + 0x5a040) & BIT(2)) :
					 (pon->pon_mode == ZTE_PON_MODE_GPON));

				zx279133_pon_ugem_write(pon, resolved[i].gem_id,
							ugem_aes);
			}
		}

		if (have_primary)
			writel(primary_gem, pon->pon_base + 0x140004);
		zx279133_pon_bind_stat_monitors(pon);
	}

	dev_info(pon->dev,
		 "SG351 PON: Applied %u flow(s), primary GEM=%#x (mc_gem=%#x, tx_ctrl=%#x, vlan_rewrite=%u)\n",
		 count, primary_gem, mc_gem, READ_ONCE(pon->tx_pon_control),
		 need_rewrite ? 1 : 0);
	return 0;
}

static irqreturn_t zx279133_pon_irq(int irq, void *data)
{
	struct zx279133_pon *pon = data;
	unsigned long flags;
	u32 st, msk, active;

	if (!pon || !pon->pon_base)
		return IRQ_NONE;

	spin_lock_irqsave(&pon->irq_lock, flags);
	if (READ_ONCE(pon->reinit_in_progress) || READ_ONCE(pon->stopping)) {
		spin_unlock_irqrestore(&pon->irq_lock, flags);
		return IRQ_NONE;
	}
	st = readl(pon->pon_base + 0x40);
	msk = readl(pon->pon_base + 0x44);
	active = st & ~msk;
	if (!active) {
		spin_unlock_irqrestore(&pon->irq_lock, flags);
		return IRQ_NONE;
	}
	/* Mask asserted level-triggered bits until bottom-half drains FIFOs */
	writel(msk | active, pon->pon_base + 0x44);
	pon->irq_cnt++;
	if (READ_ONCE(pon->pon_mode) == ZTE_PON_MODE_10GEPON_ASYM &&
	    (active & BIT(8)) && READ_ONCE(pon->pon_onu_state) == 5 &&
	    !((readl(pon->pon_base + 0x180004) >> 8) & 0xffU))
		WRITE_ONCE(pon->epon_irq_offline, true);
	spin_unlock_irqrestore(&pon->irq_lock, flags);

	if (!READ_ONCE(pon->stopping) && !READ_ONCE(pon->reinit_in_progress) &&
	    pon->wq)
		mod_delayed_work(pon->wq, &pon->pon_work, 0);

	return IRQ_HANDLED;
}

static void zx279133_pon_gpon_send_ploam(struct zx279133_pon *pon,
					 u8 onu_id, u8 msg_id,
					 const u8 content[10])
{
	u32 w0, w1, w2;
	int i;

	for (i = 0; i < 50; i++) {
		if (!readl(pon->pon_base + 0x98048))
			break;
		udelay(5);
	}
	if (readl(pon->pon_base + 0x98048))
		return;

	w0 = ((u32)onu_id << 24) | ((u32)msg_id << 16) |
	     ((u32)content[0] << 8) | content[1];
	w1 = get_unaligned_be32(&content[2]);
	w2 = get_unaligned_be32(&content[6]);
	writel(w0, pon->pon_base + 0x9804c);
	writel(w1, pon->pon_base + 0x98050);
	writel(w2, pon->pon_base + 0x98054);
	writel(1U, pon->pon_base + 0x98048);
	pon->pon_ploam_tx_cnt++;
}

static void zx279133_pon_gpon_set_eqd(struct zx279133_pon *pon, u32 eqd)
{
	u32 bytes = (eqd >> 3) & 0xfffffU;
	u32 frames = bytes / 19440U;
	u32 byte_rem = bytes % 19440U;
	u32 bit_rem = eqd & 0x7U;
	u32 reg = ((bit_rem & 0x7U) << 21) | ((frames & 0x1fU) << 16) |
		  (byte_rem & 0xffffU);

	pon->pon_eqd = eqd;
	writel(reg, pon->pon_base + 0x94014);
}

static void zx279133_pon_poll_gpon_epon(struct zx279133_pon *pon)
{
	u32 rx_stat;
	bool opt_ok;

	if (!pon->pon_initialized || !pon->pon_base || !pon->pon_serdes_base)
		return;
	if (pon->pon_mode == ZTE_PON_MODE_XGPON ||
	    pon->pon_mode == ZTE_PON_MODE_XGSPON)
		return;

	zx279133_pon_clk_enable(pon, true);
	rx_stat = readl(pon->pon_serdes_base + 0xe4);
	opt_ok = (rx_stat & (BIT(1) | BIT(0))) == BIT(1);

	if (zx279133_pon_mode_is_epon(pon->pon_mode)) {
		u8 mode = pon->pon_mode;
		u32 llid_reg_off = (mode == ZTE_PON_MODE_10GEPON_SYM) ?
				   0x1c0008U : 0x180004U;
		u32 ev = 0, al = 0, xed_sta = 0;
		u32 mask;
		bool epon_dereg_seen;

		/* Drain Read-to-Clear (R2C) EPON sub-block IRQ status regs */
		if (mode == ZTE_PON_MODE_10GEPON_SYM) {
			ev = readl(pon->pon_base + 0x1c000c);
			al = readl(pon->pon_base + 0x1c0010);
			xed_sta = readl(pon->pon_base + 0x200a04);
			(void)readl(pon->pon_base + 0x200a08);
			if (al & BIT(2)) {
				pon->epon_eop_err_total++;
				pon->epon_eop_err_wedged = true;
				if (++pon->epon_eop_err_cnt > 100U)
					writel(readl(pon->pon_base + 0x1c0018) | BIT(2),
					       pon->pon_base + 0x1c0018);
			}
		} else if (mode == ZTE_PON_MODE_10GEPON_ASYM) {
			u32 lt;

			ev = readl(pon->pon_base + 0x18000c);
			al = readl(pon->pon_base + 0x180010);
			xed_sta = readl(pon->pon_base + 0x200204);
			(void)readl(pon->pon_base + 0x200200);
			if (al & BIT(2)) {
				pon->epon_eop_err_cnt++;
				pon->epon_eop_err_total++;
				pon->epon_eop_err_wedged = true;
				dev_warn_ratelimited(
					pon->dev,
					"SG351 EPON: EMAC EOP ERR alarm (cnt=%u, total=%u, al=%#x)\n",
					pon->epon_eop_err_cnt,
					pon->epon_eop_err_total, al);
			}
			if (ev & 0x000000ffU) {
				u32 st = readl(pon->pon_base + 0x180024) &
					 0xffffU;
				writel(st + 1U, pon->pon_base + 0x180368);
			}
			/* OEM 50ms clamp on 10G-Asym OLT laser on/off reg */
			lt = readl(pon->pon_base + 0x180044);
			if (((lt >> 16) & 0xffU) > 0x20U ||
			    ((lt >> 24) & 0xffU) > 0x20U)
				writel(0x2020U, pon->pon_base + 0x180044);
		} else {
			ev = readl(pon->pon_base + 0x18000c);
			al = readl(pon->pon_base + 0x180010);
			(void)readl(pon->pon_base + 0x180360);
			(void)readl(pon->pon_base + 0x180364);
			if (al & BIT(2)) {
				pon->epon_eop_err_cnt++;
				pon->epon_eop_err_total++;
				pon->epon_eop_err_wedged = true;
			}
		}
		if (ev)
			pon->epon_last_event = ev;
		if (al)
			pon->epon_last_alarm = al;
		if (xed_sta)
			pon->epon_last_xed_sta = xed_sta;

		/* Handle MPCP DEREGISTER & NACK 60-second silence timer */
		epon_dereg_seen = !!(ev & 0x00ff0000U);

		if (epon_dereg_seen)
			pon->epon_mpcp_dereg_cnt++;
		if ((ev & 0x0000ff00U) && !pon->epon_silence_until) {
			pon->epon_mpcp_nack_cnt++;
			writel(readl(pon->pon_base + llid_reg_off) & ~BIT(0),
			       pon->pon_base + llid_reg_off);
			pon->epon_silence_until = jiffies + 60 * HZ;
		}
		if (pon->epon_silence_until &&
		    time_after_eq(jiffies, pon->epon_silence_until)) {
			pon->epon_silence_until = 0;
			if (!pon->emergency_stop && !pon->disabled) {
				pon->epon_recov_stage = 0U;
				dev_info(pon->dev,
					 "SG351 EPON: silence expired, running EMAC soft-reset to re-register\n");
				zx279133_pon_epon_soft_reset(pon);
			}
		}

		mask = (!pon->emergency_stop && !pon->epon_silence_until) ?
		       ((readl(pon->pon_base + llid_reg_off) >> 8) & 0xffU) : 0U;

		if (mode == ZTE_PON_MODE_10GEPON_ASYM && !mask && (al & BIT(0))) {
			/* OEM zte_xeaspon.ko @ 0x948..0x960: Lose delimiter Alarm */
			writel(0x50U, pon->pon_base + 0x180368);
		}

		if (mask) {
			u16 llid_idx = (u16)__ffs(mask);
			u32 ctrl = 0x08000000U |
				   ((((u32)llid_idx << 4) & 0x1ffU) << 16) |
				   llid_idx;
			u32 cur_reg_ack = readl(pon->pon_base +
						(mode == ZTE_PON_MODE_10GEPON_SYM ?
						 0x1c01c4U : 0x180158U));
			bool epon_rereg_seen = epon_dereg_seen ||
				(pon->pon_onu_state == 5 &&
				 pon->epon_last_reg_ack_valid &&
				 cur_reg_ack != pon->epon_last_reg_ack);
			bool need_online_sync = (pon->pon_onu_state != 5 ||
						 pon->pon_onu_id != llid_idx ||
						 epon_rereg_seen);

			pon->epon_last_reg_ack = cur_reg_ack;
			pon->epon_last_reg_ack_valid = true;
			pon->epon_stall_since_jiffies = 0;
			pon->epon_stall_last_reg_req = 0;
			pon->epon_recov_stage = 0;
			pon->epon_assigned_llid =
				zx279133_pon_epon_read_assigned_llid(pon,
								     (u8)llid_idx);
			if (need_online_sync) {
				if (epon_rereg_seen && pon->pon_onu_state == 5) {
					pon->epon_churning_active = false;
					zx279133_pon_flush_rx_ring(pon);
					if (mode == ZTE_PON_MODE_10GEPON_ASYM) {
						zx279133_pon_epon_usch_quiesce(pon, true);
						if (zx279133_pon_ops_hw_prepared())
							zx279133_pon_ops_flush_offload();
						writel(1U, pon->pon_base + 0x180370);
						udelay(50);
					} else if (zx279133_pon_ops_hw_prepared()) {
						zx279133_pon_ops_flush_offload();
					}
				}
				/*
				 * OEM zte_api_ep_set_wan_state(1): write
				 * pon+0x24 = 0x100c8, clear 0x180370 = 0
				 * BEFORE restoring USCH Q0..Q7.
				 */
				writel(0x000100c8U, pon->pon_base + 0x24);
				if (mode == ZTE_PON_MODE_10GEPON_ASYM) {
					writel(0U, pon->pon_base + 0x180370);
					zx279133_pon_epon_usch_quiesce(pon, false);
				} else {
					zx279133_pon_epon_usch_quiesce(pon, false);
				}
				WRITE_ONCE(pon->epon_irq_offline, false);
				pon->epon_eop_err_wedged = false;
				WRITE_ONCE(pon->tx_pon_control, ctrl);
				/*
				 * When zte-pond is attached (master_open > 0), keep
				 * service_ready=false until OAM/auth/VLAN finishes
				 * and calls SET_DATAPATH(service_ready=1) so data
				 * packets cannot wedge UOPC FIFO 0 during discovery.
				 */
				WRITE_ONCE(pon->service_ready,
					   !atomic_read(&pon->master_open));
				zx279133_pon_set_state(pon, 5, llid_idx);
				if (epon_rereg_seen)
					zx279133_pon_bump_state_seq(pon);
			}
		} else {
			pon->epon_last_reg_ack_valid = false;
			if (pon->pon_onu_state > 1 ||
			    READ_ONCE(pon->service_ready)) {
				/*
				 * OEM zte_xeaspon.ko (xepon_isr_handler @ 0xa78..0xaec):
				 * NEVER write pon_base + 0x24 = 0xc9 on normal DEREG;
				 * quiesce USCH Q0..Q7 & flush NPU flows BEFORE asserting
				 * 0x180370 = 1, and reset 0x180368 = 0x50 so stale laser
				 * sync state (0x21) does not persist in O1.
				 */
				if (mode == ZTE_PON_MODE_10GEPON_ASYM) {
					zx279133_pon_epon_usch_quiesce(pon, true);
					if (zx279133_pon_ops_hw_prepared())
						zx279133_pon_ops_flush_offload();
					writel(1U, pon->pon_base + 0x180370);
					writel(0x50U, pon->pon_base + 0x180368);
				} else {
					zx279133_pon_epon_usch_quiesce(pon, true);
					if (zx279133_pon_ops_hw_prepared())
						zx279133_pon_ops_flush_offload();
				}
				pon->epon_assigned_llid = 0xffffU;
				pon->epon_churning_active = false;
				zx279133_pon_flush_rx_ring(pon);
				WRITE_ONCE(pon->service_ready, false);
				WRITE_ONCE(pon->tx_pon_control,
					   ZX279133_PON_TX_IDLE);
				zx279133_pon_set_state(pon,
						       pon->emergency_stop ? 7 : 1,
						       0x3ff);
			}
			WRITE_ONCE(pon->epon_irq_offline, false);
			/*
			 * OEM zte_xeaspon.ko (regi_pondownup_timer_func @ 0x748..0x784):
			 * Detect MPCP registration stall by frozen non-zero RegReq
			 * (+0x180154) regardless of DisGate (+0x18014c) or RX traffic
			 * (+0x180160), or sustained DisGate without any RegReq.
			 * Escalate cleanly:
			 *   L1 (3s, 10G-Asym): pulse XEDMAC RX (0x200880 0->1) + 0x180368=0x50
			 *   L2 (+3s or EOP ERR wedge): lossless EMAC soft-reset
			 *      (0x18 BIT(8) + 0x24=0xc9 + UOPC) without touching SerDes
			 *   Backoff: 5s -> 15s -> 30s to avoid OLT churn penalties.
			 */
			if ((mode == ZTE_PON_MODE_10GEPON_ASYM ||
			     mode == ZTE_PON_MODE_EPON) && opt_ok &&
			    pon->epon_connected && !pon->epon_silence_until &&
			    !pon->emergency_stop) {
				u32 rx_cnt = readl(pon->pon_base + 0x180160);
				u32 disgate = readl(pon->pon_base + 0x18014c);
				u32 reg_req = readl(pon->pon_base + 0x180154);
				bool reg_req_frozen =
					(reg_req != 0U &&
					 reg_req == pon->epon_stall_last_reg_req);
				bool disgate_no_req =
					(reg_req == 0U &&
					 pon->epon_stall_last_reg_req == 0U &&
					 disgate > 5U);

				if (reg_req_frozen || disgate_no_req) {
					unsigned int wait_ms;

					if (pon->epon_recov_stage == 0U)
						wait_ms = disgate_no_req ? 5000U : 3000U;
					else if (pon->epon_recov_stage == 1U)
						wait_ms = 3000U;
					else if (pon->epon_recov_stage == 2U)
						wait_ms = 5000U;
					else if (pon->epon_recov_stage == 3U)
						wait_ms = 15000U;
					else
						wait_ms = 30000U;

					if (!pon->epon_stall_since_jiffies) {
						pon->epon_stall_since_jiffies = jiffies;
					} else if (time_after_eq(
							jiffies,
							pon->epon_stall_since_jiffies +
							msecs_to_jiffies(wait_ms))) {
						if (mode == ZTE_PON_MODE_10GEPON_ASYM &&
						    pon->epon_recov_stage == 0U &&
						    !pon->epon_eop_err_wedged &&
						    reg_req_frozen) {
							writel(0U, pon->pon_base + 0x200880);
							udelay(100);
							writel(0x50U, pon->pon_base + 0x180368);
							writel(1U, pon->pon_base + 0x200880);
							pon->epon_l1_recov_cnt++;
							pon->epon_recov_stage = 1U;
							pon->epon_stall_since_jiffies = jiffies;
							dev_info(pon->dev,
								 "SG351 EPON: L1 stall recovery (RegReq=%u DisGate=%u rx=%u)\n",
								 reg_req, disgate, rx_cnt);
						} else {
							dev_info(pon->dev,
								 "SG351 EPON: L2 EMAC soft-reset recovery stage=%u (RegReq=%u DisGate=%u rx=%u eop_wedged=%u)\n",
								 pon->epon_recov_stage,
								 reg_req, disgate, rx_cnt,
								 pon->epon_eop_err_wedged ? 1U : 0U);
							zx279133_pon_epon_soft_reset(pon);
							pon->epon_l2_recov_cnt++;
							if (pon->epon_recov_stage < 4U)
								pon->epon_recov_stage++;
							pon->epon_stall_since_jiffies = jiffies;
						}
					}
				} else {
					pon->epon_stall_last_rx = rx_cnt;
					pon->epon_stall_last_reg_req = reg_req;
					pon->epon_stall_last_disgate = disgate;
					pon->epon_stall_since_jiffies = 0;
					pon->epon_recov_stage = 0U;
				}
			} else {
				pon->epon_stall_since_jiffies = 0;
			}
			/* Refresh MPCP discovery random backoff every ~200ms */
			if (!pon->epon_silence_until && opt_ok &&
			    time_after_eq(jiffies,
					  pon->epon_last_rand_jiffies +
					  msecs_to_jiffies(200)))
				zx279133_pon_epon_random_delay(pon);
		}
		return;
	}

	if (pon->pon_mode != ZTE_PON_MODE_GPON)
		return;

	if (!opt_ok) {
		if (pon->pon_onu_state > 1 && !pon->emergency_stop)
			zx279133_pon_reset_activation(pon);
		return;
	}

	{
		int budget = 16;

		while (budget-- > 0 && (readl(pon->pon_base + 0x84094) & 0x3U)) {
			u32 w0 = readl(pon->pon_base + 0x84084);
			u32 w1 = readl(pon->pon_base + 0x84088);
			u32 w2 = readl(pon->pon_base + 0x8408c);
			u8 dst_id = (u8)(w0 >> 24);
			u8 msg_id = (u8)((w0 >> 16) & 0xffU);
			u8 content[10];

			writel(0, pon->pon_base + 0x84094);
			pon->pon_ploam_rx_cnt++;
			if (dst_id != 0xffU &&
			    (pon->pon_onu_id >= 0xfeU || dst_id != pon->pon_onu_id))
				continue;

			content[0] = (u8)((w0 >> 8) & 0xffU);
			content[1] = (u8)(w0 & 0xffU);
			put_unaligned_be32(w1, &content[2]);
			put_unaligned_be32(w2, &content[6]);

			switch (msg_id) {
			case 0x03: /* Assign_ONU-ID */
				if (pon->pon_sn[0] && content[0] < 0xfeU &&
				    !memcmp(&content[1], pon->pon_sn_bytes, 8))
					zx279133_pon_set_state(pon, 3, content[0]);
				break;
			case 0x04: /* Ranging_Time */
				if (pon->pon_onu_id < 0xfeU &&
				    (content[0] & 0x01U)) {
					zx279133_pon_gpon_set_eqd(
						pon, get_unaligned_be32(&content[1]));
					zx279133_pon_set_state(pon, 5,
							       pon->pon_onu_id);
					zx279133_pon_init_omci_fifo(pon);
				}
				break;
			case 0x05: /* Deactivate_ONU-ID */
				pon->deactivate_cnt++;
				zx279133_pon_reset_activation(pon);
				break;
			case 0x06: /* Disable_Serial_Number */
				if (!memcmp(&content[1], pon->pon_sn_bytes, 8)) {
					if (content[0] == 0xffU) {
						pon->disable_sn_cnt++;
						pon->emergency_stop = true;
						zx279133_pon_set_tx_power(pon, false);
						zx279133_pon_reset_activation(pon);
					} else if (content[0] == 0x0fU) {
						pon->emergency_stop = false;
						zx279133_pon_reset_activation(pon);
					}
				}
				break;
			case 0x08: { /* Assign_Alloc-ID */
				u16 alloc_id = get_unaligned_be16(&content[0]) &
					       0xfffU;
				u8 alloc_type = content[2];
				unsigned int max_slots =
					zx279133_pon_max_data_tconts(pon->pon_mode);
				unsigned int s;

				if (alloc_id == pon->pon_onu_id ||
				    alloc_id >= 0xff0U)
					break;
				if (alloc_type == 0xffU) {
					for (s = 0; s < max_slots; s++) {
						if (pon->ploam_alloc_ids[s] ==
						    alloc_id) {
							pon->ploam_alloc_ids[s] = 0;
							zx279133_pon_write_tcont(
								pon, s + 1,
								0, false);
						}
					}
				} else {
					unsigned int free_s = max_slots;
					bool exists = false;

					for (s = 0; s < max_slots; s++) {
						if (pon->ploam_alloc_ids[s] ==
						    alloc_id) {
							exists = true;
							break;
						}
						if (free_s == max_slots &&
						    !pon->ploam_alloc_ids[s])
							free_s = s;
					}
					if (!exists && free_s < max_slots) {
						pon->ploam_alloc_ids[free_s] =
							alloc_id;
						pon->last_assigned_alloc_id =
							alloc_id;
						zx279133_pon_write_tcont(
							pon, free_s + 1,
							alloc_id, true);
					}
				}
				break;
			}
			case 0x09: /* Request_Password */
				if (pon->pon_onu_id < 0xfeU) {
					u8 pwd[10] = {};
					size_t plen = strnlen(pon->pon_loid_passwd,
							      sizeof(pwd));

					memcpy(pwd, pon->pon_loid_passwd, plen);
					zx279133_pon_gpon_send_ploam(
						pon, (u8)pon->pon_onu_id, 0x02,
						pwd);
					memzero_explicit(pwd, sizeof(pwd));
				}
				break;
			case 0x12: /* POPUP */
				if (pon->pon_onu_id < 0xfeU)
					zx279133_pon_set_state(pon, 4,
							       pon->pon_onu_id);
				break;
			default:
				break;
			}
		}
	}

	{
		u32 reg94000 = readl(pon->pon_base + 0x94000);
		u8 hw_state = reg94000 & 0x7U;
		u16 hw_id = (reg94000 >> 16) & 0xffU;

		if (hw_state >= 4 && hw_state <= 5 && hw_id < 0xfeU) {
			if (pon->pon_onu_state != hw_state ||
			    pon->pon_onu_id != hw_id)
				zx279133_pon_set_state(pon, hw_state, hw_id);
			if (hw_state == 5 &&
			    pon->omci_configured_onu_id != hw_id)
				zx279133_pon_init_omci_fifo(pon);
		}
	}
}

static void zx279133_pon_work_fn(struct work_struct *work)
{
	struct zx279133_pon *pon = container_of(to_delayed_work(work),
						struct zx279133_pon, pon_work);
	unsigned long delay_jiffies = msecs_to_jiffies(100);
	bool rearm_work = false;

	mutex_lock(&pon->hw_lock);
	if (!pon->stopping && !pon->disabled && !pon->loopback_o5 &&
	    !READ_ONCE(pon->reinit_in_progress) && pon->pon_initialized &&
	    zx279133_pon_activation_allowed(pon)) {
		unsigned long flags;
		u32 target_mask, still_asserted = 0;

		/* Eye-safety watchdog: gate TX laser strictly on optical RX presence. */
		zx279133_pon_set_tx_power(pon, !pon->emergency_stop);

		if (READ_ONCE(pon->regid_hw_sync_pending) &&
		    zx279133_pon_mmio_ready(pon)) {
			u8 regid_copy[36];
			bool do_sync;
			unsigned int k;

			spin_lock_bh(&pon->omci_tx_lock);
			do_sync = pon->regid_hw_sync_pending;
			if (do_sync) {
				memcpy(regid_copy, pon->pon_regid_bytes,
				       sizeof(regid_copy));
				pon->regid_hw_sync_pending = false;
			}
			spin_unlock_bh(&pon->omci_tx_lock);
			if (do_sync &&
			    (pon->pon_mode == ZTE_PON_MODE_XGPON ||
			     pon->pon_mode == ZTE_PON_MODE_XGSPON)) {
				for (k = 0; k < 9; k++) {
					u32 word =
						((u32)regid_copy[k * 4] << 24) |
						((u32)regid_copy[k * 4 + 1] << 16) |
						((u32)regid_copy[k * 4 + 2] << 8) |
						(u32)regid_copy[k * 4 + 3];
					writel(word,
					       pon->pon_base + 0x59854 + k * 4);
				}
			}
			memzero_explicit(regid_copy, sizeof(regid_copy));
		}

		zx279133_pon_poll_xgmac(pon);
		zx279133_pon_poll_gpon_epon(pon);
		if (zx279133_pon_mmio_ready(pon) &&
		    !zx279133_pon_mode_is_epon(pon->pon_mode)) {
			zx279133_pon_bind_stat_monitors(pon);
			if ((pon->pon_mode == ZTE_PON_MODE_XGPON ||
			     pon->pon_mode == ZTE_PON_MODE_XGSPON) &&
			    pon->pon_onu_id < 0x3fe) {
				u32 omcc_c4 = 0, omcc_c8 = 0;

				zx279133_pon_read_ugem_tx_cnt(pon,
							      pon->pon_onu_id,
							      &omcc_c4,
							      &omcc_c8);
				pon->last_omcc_onu_id = pon->pon_onu_id;
				pon->last_ugem_c4 = omcc_c4;
				pon->last_ugem_c8 = omcc_c8;
			}
		}
		if (!zx279133_pon_mode_is_epon(pon->pon_mode) &&
		    READ_ONCE(omci_rx_mode) && pon->pon_onu_state >= 4)
			zx279133_pon_drain_omci_rx(pon);
		zx279133_pon_sync_carriers(pon);

		spin_lock_irqsave(&pon->irq_lock, flags);
		target_mask = zx279133_pon_target_irq_mask(pon);
		pon->irq_enable_mask = target_mask;
		if (target_mask) {
			still_asserted = readl(pon->pon_base + 0x40) & target_mask;
			/*
			 * Level-IRQ storm guard: if any source bit remains high,
			 * keep it masked for 2ms coalescing instead of looping.
			 */
			writel(~(target_mask & ~still_asserted),
			       pon->pon_base + 0x44);
		} else {
			writel(0xffffffffU, pon->pon_base + 0x44);
		}
		spin_unlock_irqrestore(&pon->irq_lock, flags);

		if (still_asserted)
			delay_jiffies = msecs_to_jiffies(2);
		else if (pon->pon_onu_state == 5)
			delay_jiffies = msecs_to_jiffies(
				pon->pon_mode == ZTE_PON_MODE_10GEPON_ASYM ? 50 : 100);
		else
			delay_jiffies = msecs_to_jiffies(pon->irq > 0 ? 50 : 20);
		rearm_work = true;
	}
	mutex_unlock(&pon->hw_lock);

	if (rearm_work && !READ_ONCE(pon->stopping) &&
	    !READ_ONCE(pon->reinit_in_progress) && pon->wq)
		queue_delayed_work(pon->wq, &pon->pon_work, delay_jiffies);
}

static bool zx279133_pon_valid_mode(u8 mode)
{
	switch (mode) {
	case ZTE_PON_MODE_EPON:
	case ZTE_PON_MODE_10GEPON_ASYM:
	case ZTE_PON_MODE_10GEPON_SYM:
	case ZTE_PON_MODE_GPON:
	case ZTE_PON_MODE_XGPON:
	case ZTE_PON_MODE_XGSPON:
		return true;
	default:
		return false;
	}
}

static bool zx279133_pon_valid_sn(const char *sn)
{
	unsigned int i;

	if (strlen(sn) != 12)
		return false;
	for (i = 0; i < 4; i++)
		if (!isalnum(sn[i]))
			return false;
	for (; i < 12; i++)
		if (!isxdigit(sn[i]))
			return false;
	return true;
}

static int zx279133_pon_normalize_sn(const char *in, char out[20])
{
	size_t len = strlen(in);
	unsigned int i;

	memset(out, 0, 20);
	if (len == 0)
		return 0;
	if (zx279133_pon_valid_sn(in)) {
		strscpy(out, in, 20);
		for (i = 4; i < 12; i++)
			out[i] = toupper((unsigned char)out[i]);
		return 0;
	}
	if (len == 16 && strspn(in, "0123456789abcdefABCDEF") == 16) {
		u8 pfx[4];
		bool ascii_vendor = true;

		for (i = 0; i < 4; i++) {
			pfx[i] = (zx279133_hex_nibble(in[i * 2]) << 4) |
				 zx279133_hex_nibble(in[i * 2 + 1]);
			if (!isalnum(pfx[i]))
				ascii_vendor = false;
		}
		if (ascii_vendor) {
			for (i = 0; i < 4; i++)
				out[i] = pfx[i];
			for (i = 0; i < 8; i++)
				out[4 + i] = toupper((unsigned char)in[8 + i]);
			out[12] = '\0';
		} else {
			for (i = 0; i < 16; i++)
				out[i] = toupper((unsigned char)in[i]);
			out[16] = '\0';
		}
		return 0;
	}
	return -EINVAL;
}

static bool zx279133_pon_valid_regid(const char *value)
{
	size_t len = strlen(value);

	if (!len)
		return true;
	if (strstarts(value, "0x") || strstarts(value, "0X")) {
		value += 2;
		len -= 2;
		if (!len || len > 72 || len % 2)
			return false;
	} else if (len <= 36) {
		return true;
	} else if (len != 72) {
		return false;
	}

	return strspn(value, "0123456789abcdefABCDEF") == len;
}

/*
 * Serialize hardware reinitialization against live GIC IRQ, pon_work polling,
 * and CPU netdev TX so TOPCRM PON_SERDES/PLL/MAC reset pulses never race with
 * a concurrent MMIO read from the sibling CPU core (which can hard-lock the
 * ZX279133/132 AXI load pipeline). Caller MUST hold pon->config_lock and MUST
 * NOT hold eth->datapath_lock.
 */
static int zx279133_pon_run_hw_init(struct zx279133_pon *pon, u8 target_mode,
				    bool force)
{
	bool irq_disabled = false;
	int ret;

	lockdep_assert_held(&pon->config_lock);

	mutex_lock(&pon->hw_lock);
	if (pon->stopping) {
		mutex_unlock(&pon->hw_lock);
		return -ENODEV;
	}
	WRITE_ONCE(pon->reinit_in_progress, true);
	WRITE_ONCE(pon->pon_initialized, false);
	zx279133_pon_apply_irq_mask(pon);
	irq_disabled = pon->irq_requested && pon->irq > 0;
	mutex_unlock(&pon->hw_lock);

	if (irq_disabled)
		disable_irq(pon->irq);
	cancel_delayed_work_sync(&pon->pon_work);

	mutex_lock(&pon->hw_lock);
	if (pon->stopping)
		ret = -ENODEV;
	else
		ret = zx279133_pon_hw_init(pon, target_mode, force);
	WRITE_ONCE(pon->reinit_in_progress, false);
	if (!ret)
		zx279133_pon_apply_irq_mask(pon);
	mutex_unlock(&pon->hw_lock);

	if (irq_disabled)
		enable_irq(pon->irq);
	return ret;
}

/*
 * /dev/zte-pon Character Device Implementation (UAPI v2)
 */
static int zx279133_pon_chr_open(struct inode *inode, struct file *file)
{
	struct zx279133_pon_file_priv *priv;
	struct zx279133_pon *pon;
	bool want_master = !!(file->f_mode & FMODE_WRITE);

	down_read(&g_zte_pon_rwsem);
	pon = rcu_dereference_protected(g_zx279133_pon,
					lockdep_is_held(&g_zte_pon_rwsem));
	if (!pon || READ_ONCE(pon->stopping)) {
		up_read(&g_zte_pon_rwsem);
		return -ENODEV;
	}

	if (want_master) {
		if (!capable(CAP_NET_ADMIN)) {
			up_read(&g_zte_pon_rwsem);
			return -EPERM;
		}
		if (atomic_cmpxchg(&pon->master_open, 0, 1) != 0) {
			up_read(&g_zte_pon_rwsem);
			return -EBUSY;
		}
	}

	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv) {
		if (want_master)
			atomic_set(&pon->master_open, 0);
		up_read(&g_zte_pon_rwsem);
		return -ENOMEM;
	}

	priv->is_master = want_master;
	priv->seen_state_seq = READ_ONCE(pon->state_seq) - 1U;
	file->private_data = priv;
	up_read(&g_zte_pon_rwsem);
	return stream_open(inode, file);
}

static int zx279133_pon_chr_release(struct inode *inode, struct file *file)
{
	struct zx279133_pon_file_priv *priv = file->private_data;
	struct zx279133_pon *pon;

	if (!priv)
		return 0;

	if (priv->is_master) {
		down_read(&g_zte_pon_rwsem);
		pon = rcu_dereference_protected(g_zx279133_pon,
						lockdep_is_held(&g_zte_pon_rwsem));
		if (pon)
			atomic_set(&pon->master_open, 0);
		up_read(&g_zte_pon_rwsem);
	}
	kfree(priv);
	file->private_data = NULL;
	return 0;
}

static bool zx279133_pon_rx_pop(struct zx279133_pon *pon, u8 *dst,
				size_t max_len, ssize_t *out_len)
{
	unsigned long flags;
	struct zx279133_pon_rx_slot *slot;

	spin_lock_irqsave(&pon->omci_rx_q_lock, flags);
	if (!pon->rx_count) {
		spin_unlock_irqrestore(&pon->omci_rx_q_lock, flags);
		return false;
	}

	slot = &pon->rx_ring[pon->rx_head];
	if (max_len < slot->len) {
		spin_unlock_irqrestore(&pon->omci_rx_q_lock, flags);
		*out_len = -EMSGSIZE;
		return true;
	}

	*out_len = slot->len;
	memcpy(dst, slot->data, slot->len);
	pon->rx_head = (pon->rx_head + 1U) % ZX279133_PON_RX_RING_SIZE;
	pon->rx_count--;
	spin_unlock_irqrestore(&pon->omci_rx_q_lock, flags);
	return true;
}

static bool zx279133_pon_rx_wait_cond(void)
{
	struct zx279133_pon *pon;
	bool ready;

	rcu_read_lock();
	pon = rcu_dereference(g_zx279133_pon);
	ready = !pon || READ_ONCE(pon->stopping) ||
		READ_ONCE(pon->rx_count) > 0;
	rcu_read_unlock();
	return ready;
}

static ssize_t zx279133_pon_chr_read(struct file *file, char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	struct zx279133_pon_file_priv *priv = file->private_data;
	u8 *kbuf;
	ssize_t pdu_len = 0;
	int ret;

	if (!priv || !priv->is_master)
		return -EPERM;
	if (!ubuf || count < 44)
		return -EINVAL;

	kbuf = kmalloc(ZTE_PON_OMCI_MAX_PDU, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	for (;;) {
		struct zx279133_pon *pon;
		bool got;

		down_read(&g_zte_pon_rwsem);
		pon = rcu_dereference_protected(g_zx279133_pon,
						lockdep_is_held(&g_zte_pon_rwsem));
		if (!pon || READ_ONCE(pon->stopping)) {
			up_read(&g_zte_pon_rwsem);
			ret = 0;
			goto out;
		}
		got = zx279133_pon_rx_pop(pon, kbuf, count, &pdu_len);
		if (got && READ_ONCE(omci_rx_mode) != 0 && pon->wq &&
		    !READ_ONCE(pon->stopping) &&
		    READ_ONCE(pon->pon_initialized) &&
		    !READ_ONCE(pon->reinit_in_progress) &&
		    !READ_ONCE(pon->loopback_o5) &&
		    !zx279133_pon_mode_is_epon(READ_ONCE(pon->pon_mode)) &&
		    READ_ONCE(pon->pon_onu_state) >= 4)
			mod_delayed_work(pon->wq, &pon->pon_work, 0);
		up_read(&g_zte_pon_rwsem);

		if (got) {
			if (pdu_len < 0) {
				ret = (int)pdu_len;
				goto out;
			}
			if (copy_to_user(ubuf, kbuf, pdu_len)) {
				ret = -EFAULT;
				goto out;
			}
			ret = (int)pdu_len;
			goto out;
		}

		if (file->f_flags & O_NONBLOCK) {
			ret = -EAGAIN;
			goto out;
		}

		ret = wait_event_interruptible(g_zte_pon_waitq,
					       zx279133_pon_rx_wait_cond());
		if (ret)
			goto out;
	}

out:
	kfree(kbuf);
	return ret;
}

static ssize_t zx279133_pon_chr_write(struct file *file,
				      const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct zx279133_pon_file_priv *priv = file->private_data;
	struct zx279133_pon *pon;
	u8 *kbuf;
	int ret;

	if (!priv || !priv->is_master)
		return -EPERM;
	if (!ubuf || count < 10 || count > ZTE_PON_OMCI_MAX_PDU)
		return -EINVAL;

	kbuf = kmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	if (copy_from_user(kbuf, ubuf, count)) {
		kfree(kbuf);
		return -EFAULT;
	}

	down_read(&g_zte_pon_rwsem);
	pon = rcu_dereference_protected(g_zx279133_pon,
					lockdep_is_held(&g_zte_pon_rwsem));
	if (!pon || READ_ONCE(pon->stopping)) {
		ret = -ENODEV;
	} else if (zx279133_pon_mode_is_epon(READ_ONCE(pon->pon_mode))) {
		if (count < ETH_HLEN || count > 1518 ||
		    kbuf[12] != 0x88 || kbuf[13] != 0x09) {
			ret = -EINVAL;
		} else if (!zx279133_pon_epon_tx_ready(pon) ||
			   (!READ_ONCE(pon->pon_initialized) &&
			    !READ_ONCE(pon->loopback_o5))) {
			ret = -ENETDOWN;
		} else if (READ_ONCE(pon->loopback_o5) &&
			   !zx279133_pon_ops_hw_prepared()) {
			zx279133_pon_record_omci_cap(pon, kbuf, count, 2, true);
			pon->epon_oam_tx_cnt++;
			pon->omci_tx_cnt++;
			ret = 0;
		} else {
			u16 llid = READ_ONCE(pon->pon_onu_id);

			ret = zx279133_pon_ops_epon_oam_xmit(kbuf, count, llid);
			if (!ret) {
				zx279133_pon_record_omci_cap(pon, kbuf, count,
							     2, true);
				pon->epon_oam_tx_cnt++;
				pon->omci_tx_cnt++;
			}
		}
	} else if (kbuf[3] == 0x0a) {
		if (count != 44)
			ret = -EINVAL;
		else if (READ_ONCE(pon->loopback_o5) &&
			 !zx279133_pon_ops_hw_prepared()) {
			zx279133_pon_record_omci_cap(pon, kbuf, count, 2, 1);
			pon->omci_tx_cnt++;
			ret = 0;
		} else {
			ret = zx279133_pon_send_omci_pdu(pon, kbuf, count);
		}
	} else if (kbuf[3] == 0x0b) {
		u16 content_len = get_unaligned_be16(&kbuf[8]);

		if (count != 10U + (size_t)content_len)
			ret = -EINVAL;
		else if (READ_ONCE(pon->loopback_o5) &&
			 !zx279133_pon_ops_hw_prepared()) {
			zx279133_pon_record_omci_cap(pon, kbuf, count, 2, 1);
			pon->omci_tx_cnt++;
			ret = 0;
		} else {
			ret = zx279133_pon_send_omci_pdu(pon, kbuf, count);
		}
	} else {
		ret = -EINVAL;
	}
	up_read(&g_zte_pon_rwsem);

	kfree(kbuf);
	return ret < 0 ? ret : (ssize_t)count;
}

static __poll_t zx279133_pon_chr_poll(struct file *file, poll_table *wait)
{
	struct zx279133_pon_file_priv *priv = file->private_data;
	struct zx279133_pon *pon;
	__poll_t mask = 0;

	poll_wait(file, &g_zte_pon_waitq, wait);

	down_read(&g_zte_pon_rwsem);
	pon = rcu_dereference_protected(g_zx279133_pon,
					lockdep_is_held(&g_zte_pon_rwsem));
	if (!pon || READ_ONCE(pon->stopping)) {
		mask = EPOLLHUP | EPOLLERR;
		up_read(&g_zte_pon_rwsem);
		return mask;
	}

	if (priv) {
		if (priv->is_master && READ_ONCE(pon->rx_count) > 0)
			mask |= EPOLLIN | EPOLLRDNORM;
		if (READ_ONCE(pon->state_seq) != READ_ONCE(priv->seen_state_seq))
			mask |= EPOLLPRI;
	}
	if (READ_ONCE(pon->pon_onu_state) == 5)
		mask |= EPOLLOUT | EPOLLWRNORM;
	up_read(&g_zte_pon_rwsem);

	return mask;
}

static void zx279133_pon_fill_info_locked(struct zx279133_pon *pon,
					  struct zte_pon_info *info)
{
	u32 pll_stat = 0, rx_stat = 0, sync_reg = 0;
	bool serdes_ok, pon_ok, xgmac;
	int opsd;

	memset(info, 0, sizeof(*info));
	info->abi_version = ZTE_PON_ABI_VERSION;
	info->pon_mode = pon->pon_mode;
	info->onu_state = pon->pon_onu_state;
	info->tx_enabled = pon->tx_enabled ? 1 : 0;
	info->keys_derived = zx279133_pon_mode_is_epon(pon->pon_mode) ?
			     (pon->epon_churning_active ? 1 : 0) :
			     (pon->keys_derived ? 1 : 0);
	info->omci_mic_verified = pon->omci_mic_verified ? 1 : 0;
	info->service_ready = READ_ONCE(pon->service_ready) ? 1 : 0;
	info->loid_auth_status = READ_ONCE(pon->last_loid_auth_status);
	info->onu_id = pon->pon_onu_id;
	info->flow_count = (u16)pon->flow_count;
	info->eqd = pon->pon_eqd;
	info->state_seq = READ_ONCE(pon->state_seq);
	info->ploam_rx_cnt = pon->pon_ploam_rx_cnt;
	info->ploam_tx_cnt = pon->pon_ploam_tx_cnt;
	info->omci_rx_cnt = pon->omci_rx_cnt;
	info->omci_tx_cnt = pon->omci_tx_cnt;
	info->omci_fifo_recoveries = pon->omci_fifo_recoveries;
	info->deactivate_cnt = pon->deactivate_cnt;
	info->disable_sn_cnt = pon->disable_sn_cnt;
	info->o5_stall_recoveries = pon->o5_stall_recoveries;
	info->active_tx_path = READ_ONCE(pon->omci_active_tx_path);
	info->omci_tx_mode = (u8)READ_ONCE(omci_tx_mode);
	info->omci_ik_mode = (u8)READ_ONCE(omci_ik_mode);
	opsd = zx279133_pon_ops_get_opsd();
	info->bosa_opsd = (opsd > 0) ? 1 : 0;
	strscpy(info->sn, pon->pon_sn, sizeof(info->sn));
	strscpy(info->loid, pon->pon_loid, sizeof(info->loid));
	memcpy(info->pon_tag, pon->pon_tag, sizeof(info->pon_tag));

	info->initialized = (pon->pon_initialized || pon->loopback_o5) ? 1 : 0;
	xgmac = pon->pon_mode == ZTE_PON_MODE_XGPON ||
		pon->pon_mode == ZTE_PON_MODE_XGSPON;

	serdes_ok = zx279133_pon_serdes_mmio_ready(pon);
	pon_ok = zx279133_pon_mmio_ready(pon);

	if (serdes_ok) {
		pll_stat = readl(pon->pon_serdes_base + 0xd0);
		rx_stat = readl(pon->pon_serdes_base + 0xe4);
		info->pll_locked = !!(pll_stat & BIT(0));
		info->rx_los = !!(rx_stat & BIT(0));
		info->cdr_locked = !!(rx_stat & BIT(1));
		info->serdes_pll_reg = pll_stat;
		info->serdes_rx_reg = rx_stat;
	} else {
		info->rx_los = 1;
	}

	if (pon->loopback_o5) {
		info->onu_state = pon->pon_onu_state;
		return;
	}

	if (pon_ok) {
		u8 hw_state = zx279133_pon_hw_onu_state(pon);

		if (zx279133_pon_mode_is_epon(pon->pon_mode))
			info->onu_state = pon->pon_onu_state;
		else
			info->onu_state = hw_state;
		if (xgmac) {
			sync_reg = readl(pon->pon_base + 0x58414);
			if (serdes_ok)
				info->ds_synced = !!(
					!(sync_reg & BIT(4)) &&
					((rx_stat & (BIT(1) | BIT(0))) == BIT(1)));
			info->ugem_omcc_tx_pkts = pon->last_ugem_c8;
		} else if (pon->pon_mode == ZTE_PON_MODE_10GEPON_SYM ||
			   pon->pon_mode == ZTE_PON_MODE_10GEPON_ASYM) {
			u32 dn_sync = readl(pon->pon_base + 0x200804);

			info->ds_synced = (serdes_ok && !info->rx_los &&
					   info->cdr_locked &&
					   dn_sync != 0) ? 1 : 0;
		} else if (serdes_ok) {
			info->ds_synced = (!info->rx_los && info->cdr_locked) ? 1 : 0;
		}
	}
}

static int zx279133_pon_ioctl_set_config(struct zx279133_pon *pon,
					 const struct zte_pon_config *cfg)
{
	char norm_sn[20] = {};
	char clean_loid[28] = {};
	char clean_pwd[16] = {};
	char clean_regid[ZX279133_PON_REGID_TEXT_LEN] = {};
	u8 target_mode;
	bool cred_changed = false, force, rereg;
	bool did_hw_init = false, sync_cancel_work = false;
	int ret = 0;

	if (cfg->flags & ZTE_PON_CFG_F_SET_MODE) {
		if (!zx279133_pon_valid_mode(cfg->pon_mode))
			return -EINVAL;
	}
	if (cfg->flags & ZTE_PON_CFG_F_SET_TUNING) {
		if (cfg->omci_tx_mode > 5 || cfg->omci_ik_mode > 2)
			return -EINVAL;
	}
	if (cfg->flags & ZTE_PON_CFG_F_SET_CRED) {
		char tmp_sn[20], tmp_loid[28], tmp_pwd[16];
		char tmp_reg[ZX279133_PON_REGID_TEXT_LEN];
		const char *sval, *rval;

		memcpy(tmp_sn, cfg->sn, sizeof(tmp_sn));
		tmp_sn[sizeof(tmp_sn) - 1] = '\0';
		sval = strim(tmp_sn);
		ret = zx279133_pon_normalize_sn(sval, norm_sn);
		if (ret)
			return ret;

		memcpy(tmp_loid, cfg->loid, sizeof(tmp_loid));
		tmp_loid[sizeof(tmp_loid) - 1] = '\0';
		strscpy(clean_loid, strim(tmp_loid), sizeof(clean_loid));

		memcpy(tmp_pwd, cfg->loid_passwd, sizeof(tmp_pwd));
		tmp_pwd[sizeof(tmp_pwd) - 1] = '\0';
		strscpy(clean_pwd, strim(tmp_pwd), sizeof(clean_pwd));
		memzero_explicit(tmp_pwd, sizeof(tmp_pwd));

		memcpy(tmp_reg, cfg->regid, sizeof(tmp_reg));
		tmp_reg[sizeof(tmp_reg) - 1] = '\0';
		rval = strim(tmp_reg);
		if (strstarts(rval, "text:"))
			rval += 5;
		else if (strstarts(rval, "hex:"))
			rval += 4;
		if (!zx279133_pon_valid_regid(rval)) {
			memzero_explicit(clean_pwd, sizeof(clean_pwd));
			memzero_explicit(tmp_reg, sizeof(tmp_reg));
			return -EINVAL;
		}
		strscpy(clean_regid, rval, sizeof(clean_regid));
		memzero_explicit(tmp_reg, sizeof(tmp_reg));
	}

	mutex_lock(&pon->config_lock);
	mutex_lock(&pon->hw_lock);
	if (pon->stopping) {
		ret = -ENODEV;
		goto unlock;
	}

	if (cfg->flags & ZTE_PON_CFG_F_SET_TUNING) {
		u8 norm_tx_mode = (cfg->omci_tx_mode == 5) ? 0 : cfg->omci_tx_mode;

		if (READ_ONCE(omci_tx_mode) != norm_tx_mode) {
			WRITE_ONCE(omci_tx_mode, norm_tx_mode);
			WRITE_ONCE(pon->omci_active_tx_path, 0);
		}
		WRITE_ONCE(omci_ik_mode, cfg->omci_ik_mode);
	}

	if (cfg->flags & ZTE_PON_CFG_F_STOP_LASER) {
		pon->disabled = true;
		pon->user_configured = false;
		pon->loopback_o5 = false;
		pon->init_errno = 0;
		if (zx279133_pon_mmio_ready(pon) &&
		    (pon->pon_mode == ZTE_PON_MODE_XGPON ||
		     pon->pon_mode == ZTE_PON_MODE_XGSPON)) {
			u32 val = readl(pon->pon_base + 0x58400);

			zx279133_pon_reset_activation(pon);
			writel(val & ~BIT(0), pon->pon_base + 0x58400);
		} else if (zx279133_pon_mmio_ready(pon) &&
			   zx279133_pon_mode_is_epon(pon->pon_mode)) {
			zx279133_pon_epon_set_connect(pon, false);
			zx279133_pon_reset_activation(pon);
		} else if (zx279133_pon_mmio_ready(pon)) {
			zx279133_pon_reset_activation(pon);
		}
		WRITE_ONCE(pon->pon_initialized, false);
		zx279133_pon_apply_irq_mask(pon);
		zx279133_pon_set_tx_power(pon, false);
		zx279133_pon_ops_set_o5_state(false, pon->pon_mode);
		cancel_delayed_work(&pon->pon_work);
		zx279133_pon_bump_state_seq(pon);
		sync_cancel_work = true;
		goto unlock;
	}

	target_mode = (cfg->flags & ZTE_PON_CFG_F_SET_MODE) ?
		      cfg->pon_mode : pon->pon_mode;
	force = !!(cfg->flags & ZTE_PON_CFG_F_FORCE_REINIT);
	rereg = !!(cfg->flags & ZTE_PON_CFG_F_REREGISTER);

	if (cfg->flags & ZTE_PON_CFG_F_SET_CRED) {
		cred_changed = strcmp(pon->pon_sn, norm_sn) ||
			       strcmp(pon->pon_loid, clean_loid) ||
			       strcmp(pon->pon_loid_passwd, clean_pwd) ||
			       strcmp(pon->pon_regid, clean_regid);
		strscpy(pon->pon_sn, norm_sn, sizeof(pon->pon_sn));
		strscpy(pon->pon_loid, clean_loid, sizeof(pon->pon_loid));
		strscpy(pon->pon_loid_passwd, clean_pwd, sizeof(pon->pon_loid_passwd));
		strscpy(pon->pon_regid, clean_regid, sizeof(pon->pon_regid));
	}

	if (cfg->flags & (ZTE_PON_CFG_F_SET_MODE | ZTE_PON_CFG_F_SET_CRED |
			  ZTE_PON_CFG_F_FORCE_REINIT | ZTE_PON_CFG_F_REREGISTER))
		pon->user_configured = true;

	if (pon->defer_tx_until_configured && (cred_changed || rereg))
		zx279133_pon_set_tx_power(pon, false);

	pon->disabled = false;
	if (force || !pon->pon_initialized || pon->pon_mode != target_mode) {
		pon->loopback_o5 = false;
		mutex_unlock(&pon->hw_lock);
		ret = zx279133_pon_run_hw_init(pon, target_mode, force);
		did_hw_init = true;
		mutex_lock(&pon->hw_lock);
	} else if (cred_changed || rereg) {
		pon->loopback_o5 = false;
		zx279133_pon_ops_set_o5_state(false, target_mode);
		if (zx279133_pon_mode_is_epon(target_mode)) {
			pon->epon_recov_stage = 0U;
			zx279133_pon_epon_soft_reset(pon);
		} else {
			zx279133_pon_reset_activation(pon);
			zx279133_pon_apply_credentials(pon);
			if (!pon->emergency_stop)
				zx279133_pon_set_tx_power(pon, true);
		}
	} else if (!pon->tx_enabled && !pon->emergency_stop) {
		zx279133_pon_set_tx_power(pon, true);
		if (zx279133_pon_mode_is_epon(target_mode) &&
		    !pon->epon_connected)
			zx279133_pon_epon_set_connect(pon, true);
	}

	if (!ret && pon->defer_tx_until_configured)
		zx279133_pon_apply_irq_mask(pon);
	if (!ret && !did_hw_init && !pon->disabled && !pon->stopping &&
	    !pon->loopback_o5 && pon->wq && zx279133_pon_activation_allowed(pon))
		mod_delayed_work(pon->wq, &pon->pon_work, 0);

unlock:
	mutex_unlock(&pon->hw_lock);
	if (sync_cancel_work)
		cancel_delayed_work_sync(&pon->pon_work);
	mutex_unlock(&pon->config_lock);
	memzero_explicit(clean_pwd, sizeof(clean_pwd));
	memzero_explicit(clean_regid, sizeof(clean_regid));
	return ret;
}

static void zx279133_pon_fill_diag_snap(struct zx279133_pon *pon,
					struct zte_pon_diag_snap *snap)
{
	struct zx279133_pon_hw_npu_diag ndiag;
	u32 *s = snap->scalars;
	unsigned long qflags;
	unsigned int i;

	memset(snap, 0, sizeof(*snap));
	snap->version = ZTE_PON_DIAG_SNAP_VERSION;
	snap->scalar_count = 173U;

	mutex_lock(&pon->hw_lock);
	snap->irq_cnt = pon->irq_cnt;
	s[0] = pon->pon_onu_state;
	s[1] = pon->pon_onu_id;
	s[2] = pon->pon_mode;
	s[3] = (u32)pon->irq;
	s[4] = READ_ONCE(omci_rx_mode);
	s[5] = READ_ONCE(pon->idm_omci_rx_cnt);
	s[6] = READ_ONCE(omci_tx_mode);
	s[7] = READ_ONCE(pon->omci_active_tx_path);
	s[8] = READ_ONCE(omci_ik_mode);
	s[9] = pon->o5_stall_recoveries;
	s[10] = pon->deactivate_cnt;
	s[11] = READ_ONCE(pon->last_loid_auth_status);

	if (zx279133_pon_ops_hw_prepared()) {
		snap->flags |= BIT(0);
		zx279133_pon_ops_read_npu_diag(&ndiag);
		s[28] = ndiag.idm_tx_done0;
		s[30] = ndiag.uopc_tcont_cmd;
		s[34] = ndiag.uopc_gap_mode;
		s[39] = ndiag.uopc_fifo_sel0;
		s[88] = ndiag.idm_cfg40;
		s[89] = ndiag.idm_cfg44;
		s[90] = ndiag.idm_cfg50;
		s[91] = ndiag.idm_cfg5c0;
	}

	spin_lock_irqsave(&pon->omci_rx_q_lock, qflags);
	s[46] = pon->idm_omci_cb_cnt;
	s[47] = pon->idm_omci_rx_cnt;
	s[48] = pon->idm_omci_last_word1;
	s[49] = pon->idm_omci_last_len;
	memcpy(snap->last_omci_hdr, pon->idm_omci_last_hdr,
	       sizeof(snap->last_omci_hdr));
	spin_unlock_irqrestore(&pon->omci_rx_q_lock, qflags);

	if (zx279133_pon_mmio_ready(pon)) {
		u32 omcc_c4 = pon->last_ugem_c4;
		u32 omcc_c8 = pon->last_ugem_c8;
		u16 omcc_id = pon->last_omcc_onu_id;
		u32 fc;

		snap->flags |= BIT(1);
		s[92] = readl(pon->pon_base + 0x40);
		s[93] = readl(pon->pon_base + 0x44);
		s[94] = readl(pon->pon_base + 0x80);
		s[95] = readl(pon->pon_base + 0x58400);
		s[96] = readl(pon->pon_base + 0x58414);
		s[97] = readl(pon->pon_base + 0x58800);
		s[98] = readl(pon->pon_base + 0x59200);
		s[99] = readl(pon->pon_base + 0x59400);
		s[100] = readl(pon->pon_base + 0x59408);
		s[101] = readl(pon->pon_base + 0x59410);
		s[102] = readl(pon->pon_base + 0x59800);
		s[103] = readl(pon->pon_base + 0x59484);
		s[104] = readl(pon->pon_base + 0x59488);
		s[105] = readl(pon->pon_base + 0x5949c);
		s[106] = readl(pon->pon_base + 0x594a8);
		s[107] = readl(pon->pon_base + 0x140108);
		s[108] = readl(pon->pon_base + 0x140140);
		s[109] = readl(pon->pon_base + 0x140144);
		s[110] = readl(pon->pon_base + 0x140148);
		s[111] = readl(pon->pon_base + 0x14014c);
		s[112] = readl(pon->pon_base + 0x58880);
		s[113] = readl(pon->pon_base + 0x58890);
		s[114] = readl(pon->pon_base + 0x58904);
		s[115] = readl(pon->pon_base + 0x58914);
		s[116] = readl(pon->pon_base + 0x5891c);
		s[117] = readl(pon->pon_base + 0x59014);
		s[118] = readl(pon->pon_base + 0x59020);
		s[119] = readl(pon->pon_base + 0x59024);
		s[120] = readl(pon->pon_base + 0x59028);
		s[121] = readl(pon->pon_base + 0x5902c);
		s[122] = readl(pon->pon_base + 0x59264);
		s[123] = readl(pon->pon_base + 0x140308);
		s[124] = readl(pon->pon_base + 0x140340);
		s[125] = readl(pon->pon_base + 0x140344);
		s[126] = readl(pon->pon_base + 0x140348);
		s[127] = readl(pon->pon_base + 0x14034c);
		s[128] = omcc_c4;
		s[129] = omcc_c8;
		s[130] = omcc_id;
		for (i = 0; i < 8; i++)
			s[149 + i] = readl(pon->pon_base + 0x5943c + i * 4);
		fc = min_t(u32, pon->flow_count, ZTE_PON_MAX_FLOWS);
		snap->flow_count = fc;
		for (i = 0; i < fc; i++) {
			struct zte_pon_diag_flow *df = &snap->flows[i];
			int ts = zx279133_pon_find_gem_mon_slot(pon, 0x5a25c,
								pon->flows[i].gem_id);
			int rs = zx279133_pon_find_gem_mon_slot(pon, 0x59040,
								pon->flows[i].gem_id);

			df->alloc_id = pon->flows[i].alloc_id;
			df->gem_id = pon->flows[i].gem_id;
			df->uni_vid = pon->flows[i].uni_vid;
			df->ani_vid = pon->flows[i].ani_vid;
			df->vlan_act = pon->flows[i].vlan_act;
			df->tcont_idx = pon->flows[i].tcont_idx;
			df->multicast = pon->flows[i].multicast ? 1U : 0U;
			df->aes_enable = pon->flows[i].aes_enable ? 1U : 0U;
			df->tx_slot = (s16)ts;
			df->rx_slot = (s16)rs;
		}
		s[157] = readl(pon->pon_base + 0x280000);
		s[158] = readl(pon->pon_base + 0x280050);
		s[159] = readl(pon->pon_base + 0x280054);
		s[160] = readl(pon->pon_base + 0x280058);
		s[161] = readl(pon->pon_base + 0x280060);
		s[162] = readl(pon->pon_base + 0x28007c);
		s[163] = readl(pon->pon_base + 0x280098);
		s[164] = readl(pon->pon_base + 0x2800fc);
		s[165] = readl(pon->pon_base + 0x28002c);
		s[166] = readl(pon->pon_base + 0x2800e8);
		s[167] = readl(pon->pon_base + 0x2800f4);
		s[168] = readl(pon->pon_base + 0x2800f8);
		s[169] = readl(pon->pon_base + 0x280130);
		s[170] = readl(pon->pon_base + 0x280134);
		s[171] = readl(pon->pon_base + 0x280138);
		s[172] = pon->omci_fifo_recoveries;
	}
	mutex_unlock(&pon->hw_lock);
}

static long zx279133_pon_chr_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	struct zx279133_pon_file_priv *priv = file->private_data;
	void __user *uarg = (void __user *)arg;
	struct zx279133_pon *pon;
	long ret = 0;

	down_read(&g_zte_pon_rwsem);
	pon = rcu_dereference_protected(g_zx279133_pon,
					lockdep_is_held(&g_zte_pon_rwsem));
	if (!pon || READ_ONCE(pon->stopping)) {
		up_read(&g_zte_pon_rwsem);
		return -ENODEV;
	}

	switch (cmd) {
	case ZTE_PON_IOC_GET_INFO: {
		struct zte_pon_info info;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		mutex_lock(&pon->hw_lock);
		zx279133_pon_fill_info_locked(pon, &info);
		mutex_unlock(&pon->hw_lock);

		if (copy_to_user(uarg, &info, sizeof(info))) {
			ret = -EFAULT;
			break;
		}
		if (priv)
			WRITE_ONCE(priv->seen_state_seq, info.state_seq);
		break;
	}

	case ZTE_PON_IOC_SET_CONFIG: {
		struct zte_pon_config cfg;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&cfg, uarg, sizeof(cfg))) {
			ret = -EFAULT;
			break;
		}
		ret = zx279133_pon_ioctl_set_config(pon, &cfg);
		memzero_explicit(&cfg, sizeof(cfg));
		break;
	}

	case ZTE_PON_IOC_SET_MSK: {
		struct zte_pon_msk msk;

		if (!priv || !priv->is_master || !capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&msk, uarg, sizeof(msk))) {
			ret = -EFAULT;
			break;
		}
		if (msk.ik_mode > ZTE_PON_IK_AFTER_TWO_TX) {
			memzero_explicit(&msk, sizeof(msk));
			ret = -EINVAL;
			break;
		}
		mutex_lock(&pon->hw_lock);
		WRITE_ONCE(omci_ik_mode, msk.ik_mode);
		memcpy(pon->custom_msk, msk.msk, sizeof(pon->custom_msk));
		pon->has_custom_msk = true;
		zx279133_pon_derive_keys_from_msk(pon, msk.msk, true);
		mutex_unlock(&pon->hw_lock);
		memzero_explicit(&msk, sizeof(msk));
		break;
	}

	case ZTE_PON_IOC_SET_DATAPATH: {
		struct zte_pon_datapath *dp;
		bool ready;
		int i;

		if (!priv || !priv->is_master || !capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		dp = kzalloc(sizeof(*dp), GFP_KERNEL);
		if (!dp) {
			ret = -ENOMEM;
			break;
		}
		if (copy_from_user(dp, uarg, sizeof(*dp))) {
			kfree(dp);
			ret = -EFAULT;
			break;
		}
		if (dp->count > ZTE_PON_MAX_FLOWS) {
			kfree(dp);
			ret = -EINVAL;
			break;
		}
		ready = !!dp->service_ready;

		mutex_lock(&pon->hw_lock);
		ret = zx279133_pon_apply_flows_locked(pon, dp->flows, dp->count);
		if (!ret) {
			WRITE_ONCE(pon->service_ready, ready);
			if (zx279133_pon_mmio_ready(pon) &&
			    !zx279133_pon_mode_is_epon(pon->pon_mode)) {
				void __iomem *lp = pon->pon_base + 0x280000;
				bool up_lp = !ready &&
					zx279133_pon_mode_is_lp(READ_ONCE(omci_tx_mode));

				spin_lock_bh(&pon->omci_fifo_lock);
				for (i = 0; i < 100; i++) {
					if ((readl(lp + 0x98) & 0xfff) == 0xaaa)
						break;
					udelay(2);
				}
				writel(up_lp ? 0x00000001 : 0x00000000, lp + 0x58);
				spin_unlock_bh(&pon->omci_fifo_lock);
			}
			zx279133_pon_sync_carriers(pon);
			if (zx279133_pon_ops_hw_prepared())
				zx279133_pon_ops_flush_offload();
		}
		mutex_unlock(&pon->hw_lock);
		kfree(dp);
		break;
	}

	case ZTE_PON_IOC_SET_AUTH_STATE: {
		u32 val = 0;

		if (!priv || !priv->is_master || !capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&val, uarg, sizeof(val))) {
			ret = -EFAULT;
			break;
		}
		WRITE_ONCE(pon->last_loid_auth_status, (u8)(val & 0xffU));
		break;
	}

	case ZTE_PON_IOC_GET_OMCI_CAP: {
		struct zte_pon_omci_cap *cap;
		unsigned long flags;
		u32 n, start, i;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		cap = kzalloc(sizeof(*cap), GFP_KERNEL);
		if (!cap) {
			ret = -ENOMEM;
			break;
		}
		spin_lock_irqsave(&pon->omci_rx_q_lock, flags);
		cap->total_captured = pon->cap_total;
		n = pon->cap_count;
		cap->count = n;
		start = (pon->cap_head + ZTE_PON_OMCI_CAP_RING_SIZE - n) %
			ZTE_PON_OMCI_CAP_RING_SIZE;
		for (i = 0; i < n; i++) {
			u32 idx = (start + i) % ZTE_PON_OMCI_CAP_RING_SIZE;

			cap->entries[i] = pon->cap_ring[idx];
		}
		spin_unlock_irqrestore(&pon->omci_rx_q_lock, flags);

		if (copy_to_user(uarg, cap, sizeof(*cap)))
			ret = -EFAULT;
		kfree(cap);
		break;
	}

	case ZTE_PON_IOC_GET_DIAG_SNAP: {
		struct zte_pon_diag_snap *snap;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		snap = kzalloc(sizeof(*snap), GFP_KERNEL);
		if (!snap) {
			ret = -ENOMEM;
			break;
		}
		zx279133_pon_fill_diag_snap(pon, snap);
		if (copy_to_user(uarg, snap, sizeof(*snap)))
			ret = -EFAULT;
		kfree(snap);
		break;
	}

	case ZTE_PON_IOC_GET_L2BR: {
		struct zte_pon_l2br_status *l2st;
		unsigned int k;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		l2st = kzalloc(sizeof(*l2st), GFP_KERNEL);
		if (!l2st) {
			ret = -ENOMEM;
			break;
		}
		l2st->version = ZTE_PON_L2BR_STATUS_VERSION;
		for (k = 0; k < ZTE_PON_MAX_L2BR_SLOTS; k++) {
			l2st->slots[k].tx_mon_slot = -1;
			l2st->slots[k].rx_mon_slot = -1;
		}
		if (copy_to_user(uarg, l2st, sizeof(*l2st)))
			ret = -EFAULT;
		kfree(l2st);
		break;
	}

	case ZTE_PON_IOC_SET_EPON_CHURNING: {
		struct zte_pon_epon_churning ch;

		if (!priv || !priv->is_master || !capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&ch, uarg, sizeof(ch))) {
			ret = -EFAULT;
			break;
		}
		mutex_lock(&pon->hw_lock);
		ret = zx279133_pon_epon_set_churning(pon, &ch);
		mutex_unlock(&pon->hw_lock);
		memzero_explicit(&ch, sizeof(ch));
		break;
	}

	case ZTE_PON_IOC_SET_EPON_CTRL: {
		struct zte_pon_epon_ctrl ctrl;

		if (!priv || !priv->is_master || !capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		if (copy_from_user(&ctrl, uarg, sizeof(ctrl))) {
			ret = -EFAULT;
			break;
		}
		mutex_lock(&pon->hw_lock);
		if (!zx279133_pon_mode_is_epon(pon->pon_mode)) {
			ret = -EOPNOTSUPP;
		} else if (!zx279133_pon_mmio_ready(pon)) {
			ret = -EAGAIN;
		} else {
			if (ctrl.flags & (ZTE_PON_EPON_CTRL_F_FEC_RX |
					  ZTE_PON_EPON_CTRL_F_FEC_TX))
				zx279133_pon_epon_set_fec(
					pon,
					!!(ctrl.flags & ZTE_PON_EPON_CTRL_F_FEC_RX),
					!!ctrl.fec_rx,
					!!(ctrl.flags & ZTE_PON_EPON_CTRL_F_FEC_TX),
					!!ctrl.fec_tx);
			if (ctrl.flags & ZTE_PON_EPON_CTRL_F_SILENCE) {
				if (ctrl.silence_sec > 0) {
					u32 sec = min_t(u32, ctrl.silence_sec, 600U);

					zx279133_pon_epon_set_connect(pon, false);
					pon->epon_silence_until =
						jiffies + (unsigned long)sec * HZ;
				} else {
					bool was_silenced =
						!!pon->epon_silence_until ||
						!pon->epon_connected;

					pon->epon_silence_until = 0;
					if (was_silenced &&
					    !pon->emergency_stop &&
					    !pon->disabled) {
						pon->epon_recov_stage = 0U;
						zx279133_pon_epon_soft_reset(pon);
					}
				}
			}
			if (ctrl.flags & ZTE_PON_EPON_CTRL_F_WAN_EN) {
				WRITE_ONCE(pon->service_ready, !!ctrl.wan_en);
				zx279133_pon_sync_carriers(pon);
			}
			ret = 0;
		}
		mutex_unlock(&pon->hw_lock);
		break;
	}

	case ZTE_PON_IOC_GET_EPON_INFO: {
		struct zte_pon_epon_info *ei;

		if (!capable(CAP_NET_ADMIN)) {
			ret = -EPERM;
			break;
		}
		ei = kzalloc(sizeof(*ei), GFP_KERNEL);
		if (!ei) {
			ret = -ENOMEM;
			break;
		}
		mutex_lock(&pon->hw_lock);
		zx279133_pon_epon_fill_info(pon, ei);
		mutex_unlock(&pon->hw_lock);
		if (copy_to_user(uarg, ei, sizeof(*ei)))
			ret = -EFAULT;
		kfree(ei);
		break;
	}

	default:
		ret = -ENOTTY;
		break;
	}

	up_read(&g_zte_pon_rwsem);
	return ret;
}

static const struct file_operations zx279133_pon_misc_fops = {
	.owner = THIS_MODULE,
	.open = zx279133_pon_chr_open,
	.release = zx279133_pon_chr_release,
	.read = zx279133_pon_chr_read,
	.write = zx279133_pon_chr_write,
	.poll = zx279133_pon_chr_poll,
	.unlocked_ioctl = zx279133_pon_chr_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

#ifdef CONFIG_DEBUG_FS
static const char *zx279133_pon_mode_name(u8 mode)
{
	switch (mode) {
	case ZTE_PON_MODE_EPON:
		return "epon";
	case ZTE_PON_MODE_10GEPON_ASYM:
		return "10gepon_asym";
	case ZTE_PON_MODE_10GEPON_SYM:
		return "10gepon_sym";
	case ZTE_PON_MODE_GPON:
		return "gpon";
	case ZTE_PON_MODE_XGSPON:
		return "xgspon";
	case ZTE_PON_MODE_XGPON:
	default:
		return "xgpon";
	}
}

static int zx279133_pon_parse_mode_str(const char *name)
{
	if (!strcmp(name, "epon") || !strcmp(name, "1gepon") || !strcmp(name, "0"))
		return ZTE_PON_MODE_EPON;
	if (!strcmp(name, "10gepon") || !strcmp(name, "10gepon_asym") || !strcmp(name, "1"))
		return ZTE_PON_MODE_10GEPON_ASYM;
	if (!strcmp(name, "10gepon_sym") || !strcmp(name, "4"))
		return ZTE_PON_MODE_10GEPON_SYM;
	if (!strcmp(name, "gpon") || !strcmp(name, "6"))
		return ZTE_PON_MODE_GPON;
	if (!strcmp(name, "xgpon") || !strcmp(name, "xgpon1") || !strcmp(name, "7"))
		return ZTE_PON_MODE_XGPON;
	if (!strcmp(name, "xgspon") || !strcmp(name, "8"))
		return ZTE_PON_MODE_XGSPON;
	return -EINVAL;
}

static int zx279133_pon_status_show(struct seq_file *m, void *v)
{
	struct zx279133_pon *pon = m->private;
	struct zx279133_bosa_diag bdiag;
	struct zx279133_pon_hw_npu_diag ndiag;
	struct zte_pon_info info;
	unsigned int serdes_diffs = 49;
	int bosa_ret, txp_val = -1;
	u32 irq_st = 0, irq_msk = 0xffffffffU;

	bosa_ret = zx279133_bosa_get_diag(&bdiag);

	mutex_lock(&pon->hw_lock);
	zx279133_pon_fill_info_locked(pon, &info);
	zx279133_pon_ops_read_npu_diag(&ndiag);
	if (pon->txp)
		txp_val = gpiod_get_value_cansleep(pon->txp);
	if (zx279133_pon_serdes_mmio_ready(pon))
		serdes_diffs = zx279133_pon_serdes_count_diffs(pon, info.pon_mode);
	if (pon->pon_base && READ_ONCE(pon->clks_enabled)) {
		irq_st = readl(pon->pon_base + 0x40);
		irq_msk = readl(pon->pon_base + 0x44);
	}

	seq_puts(m, "driver=zx279133-pon-hw\n");
	seq_printf(m, "abi_version=%u\n", info.abi_version);
	seq_printf(m, "active=%u\n", zx279133_pon_hw_is_active() ? 1U : 0U);
	seq_printf(m, "initialized=%u\n", info.initialized);
	seq_printf(m, "loopback_o5=%u\n", pon->loopback_o5 ? 1U : 0U);
	seq_printf(m, "mode=%u (%s)\n", info.pon_mode,
		   zx279133_pon_mode_name(info.pon_mode));
	seq_printf(m, "mac_mode=%u\n", zx279133_pon_mac_mode_for_mode(info.pon_mode));
	seq_printf(m, "init_stage=%s\n", pon->disabled ? "disabled" : pon->init_stage);
	seq_printf(m, "init_errno=%d\n", pon->init_errno);
	seq_printf(m, "init_attempts=%u\n", pon->init_attempts);
	seq_printf(m, "defer_tx_until_configured=%u\n",
		   pon->defer_tx_until_configured ? 1U : 0U);
	seq_printf(m, "user_configured=%u\n", pon->user_configured ? 1U : 0U);
	seq_printf(m, "tx_enabled=%u\n", info.tx_enabled);
	seq_printf(m, "txp_gpio=%d\n", txp_val);
	seq_printf(m, "bosa_opsd=%u\n", info.bosa_opsd);
	if (!bosa_ret && bdiag.present) {
		seq_printf(m, "bosa_present=1 bosa_chip=%s bosa_tx_disabled=%u bosa_rx_los=%u\n",
			   bdiag.chip_name, bdiag.tx_disabled ? 1U : 0U,
			   bdiag.rx_los ? 1U : 0U);
	} else {
		seq_puts(m, "bosa_present=0 bosa_tx_disabled=1 bosa_rx_los=1\n");
	}
	seq_printf(m, "clks_enabled=%u serdes_resets_deasserted=%u mac_rst=%d\n",
		   READ_ONCE(pon->clks_enabled) ? 1U : 0U,
		   READ_ONCE(pon->serdes_resets_deasserted) ? 1U : 0U,
		   pon->rst_mac ? reset_control_status(pon->rst_mac) : -1);
	seq_printf(m, "mux_rates_khz=wclk0:%lu wclk1:%lu serdes_mode:%lu pll_sel:%lu\n",
		   pon->wclk0_mux ? clk_get_rate(pon->wclk0_mux) / 1000UL : 0UL,
		   pon->wclk1_mux ? clk_get_rate(pon->wclk1_mux) / 1000UL : 0UL,
		   pon->serdes_mode_mux ? clk_get_rate(pon->serdes_mode_mux) / 1000UL : 0UL,
		   pon->pll_sel_mux ? clk_get_rate(pon->pll_sel_mux) / 1000UL : 0UL);
	if (pon->serdes_pll_base)
		seq_printf(m, "serdes_pll_cfg0=0x%08x serdes_pll_cfg1=0x%08x\n",
			   readl(pon->serdes_pll_base + 0x0),
			   readl(pon->serdes_pll_base + 0x4));
	seq_printf(m, "serdes_sequence=%s\n", pon->serdes_sequence);
	seq_printf(m, "pll_locked=%u rx_los=%u cdr_locked=%u ds_synced=%u serdes_diff_words=%u\n",
		   info.pll_locked, info.rx_los, info.cdr_locked, info.ds_synced,
		   serdes_diffs);
	seq_printf(m, "serdes_pll_reg=0x%08x serdes_rx_reg=0x%08x\n",
		   info.serdes_pll_reg, info.serdes_rx_reg);
	seq_printf(m, "irq=%d irq_cnt=%llu irq_status=0x%08x irq_mask=0x%08x\n",
		   pon->irq, pon->irq_cnt, irq_st, irq_msk);
	seq_printf(m, "onu_state=O%u onu_id=%u eqd=%u state_seq=%u\n",
		   info.onu_state, info.onu_id, info.eqd, info.state_seq);
	seq_printf(m, "ploam_rx=%u ploam_tx=%u omci_rx=%u omci_tx=%u epon_oam_rx=%u epon_oam_tx=%u idm_omci_cb=%u\n",
		   info.ploam_rx_cnt, info.ploam_tx_cnt, info.omci_rx_cnt,
		   info.omci_tx_cnt, pon->epon_oam_rx_cnt, pon->epon_oam_tx_cnt,
		   pon->idm_omci_cb_cnt);
	seq_printf(m, "service_ready=%u flow_count=%u tx_pon_control=0x%08x vlan_rewrite=%u\n",
		   info.service_ready, info.flow_count,
		   READ_ONCE(pon->tx_pon_control),
		   READ_ONCE(pon->has_vlan_rewrite) ? 1U : 0U);
	seq_printf(m, "npu_uopc_cmd=0x%08x npu_uopc_sel0=0x%08x npu_uopc_pre_gap=0x%08x npu_red_fec=%u idm_tx_done0=%u\n",
		   ndiag.uopc_tcont_cmd, ndiag.uopc_fifo_sel0,
		   ndiag.uopc_pre_gap, ndiag.red_fec_en, ndiag.idm_tx_done0);
	seq_printf(m, "sn=%s loid=%s\n", info.sn, info.loid);
	mutex_unlock(&pon->hw_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zx279133_pon_status);

static int zx279133_pon_hw_regs_show(struct seq_file *m, void *v)
{
	struct zx279133_pon *pon = m->private;
	unsigned int i;

	mutex_lock(&pon->hw_lock);
	seq_printf(m, "state=O%u onu_id=%u mode=%u irq=%d irq_cnt=%llu mmio_ready=%u\n",
		   pon->pon_onu_state, pon->pon_onu_id, pon->pon_mode,
		   pon->irq, pon->irq_cnt, zx279133_pon_mmio_ready(pon) ? 1U : 0U);
	if (zx279133_pon_mmio_ready(pon)) {
		seq_printf(m, "pon_top_018_024_040_044_068_080=%08x/%08x/%08x/%08x/%08x/%08x\n",
			   readl(pon->pon_base + 0x18),
			   readl(pon->pon_base + 0x24),
			   readl(pon->pon_base + 0x40),
			   readl(pon->pon_base + 0x44),
			   readl(pon->pon_base + 0x68),
			   readl(pon->pon_base + 0x80));
		seq_printf(m, "xgmac_58400_58414_58800_59200_59400=%08x/%08x/%08x/%08x/%08x\n",
			   readl(pon->pon_base + 0x58400),
			   readl(pon->pon_base + 0x58414),
			   readl(pon->pon_base + 0x58800),
			   readl(pon->pon_base + 0x59200),
			   readl(pon->pon_base + 0x59400));
		seq_printf(m, "lp_000_050_054_058_060_07c_098=%08x/%08x/%08x/%08x/%08x/%08x/%08x\n",
			   readl(pon->pon_base + 0x280000),
			   readl(pon->pon_base + 0x280050),
			   readl(pon->pon_base + 0x280054),
			   readl(pon->pon_base + 0x280058),
			   readl(pon->pon_base + 0x280060),
			   readl(pon->pon_base + 0x28007c),
			   readl(pon->pon_base + 0x280098));
		for (i = 0; i < 8; i++)
			seq_printf(m, "tcont_reg[%02x]=%08x\n",
				   0x5943c + i * 4,
				   readl(pon->pon_base + 0x5943c + i * 4));
		for (i = 0; i < pon->flow_count; i++)
			seq_printf(m, "flow[%u]=alloc:%u gem:%u uni:%u ani:%u act:%u tcont:%u mc:%u aes:%u\n",
				   i, pon->flows[i].alloc_id,
				   pon->flows[i].gem_id, pon->flows[i].uni_vid,
				   pon->flows[i].ani_vid, pon->flows[i].vlan_act,
				   pon->flows[i].tcont_idx,
				   pon->flows[i].multicast ? 1U : 0U,
				   pon->flows[i].aes_enable ? 1U : 0U);
	}
	mutex_unlock(&pon->hw_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zx279133_pon_hw_regs);

/*
 * inject_rx: inject synthetic 48B/extended OMCI or 0x8809 EPON OAM frame
 * directly into zx279133_pon_hw_rx_omci() for no-fiber zte-pond loopback tests.
 * Accepts ASCII hex (optional "hex:" prefix, spaces/colons/newlines ignored)
 * or raw binary ("raw:" prefix followed by frame bytes).
 */
static ssize_t zx279133_pon_inject_rx_write(struct file *file,
					    const char __user *ubuf,
					    size_t count, loff_t *ppos)
{
	struct zx279133_pon *pon = file->private_data;
	u8 *inbuf, *frame;
	size_t frame_len = 0, i;
	const u8 *p;
	size_t rem;
	int hi = -1;

	if (!pon || !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!count || count > (ZTE_PON_OMCI_MAX_PDU * 3U + 16U))
		return -EINVAL;

	inbuf = kmalloc(count + 1, GFP_KERNEL);
	frame = kmalloc(ZTE_PON_OMCI_MAX_PDU, GFP_KERNEL);
	if (!inbuf || !frame) {
		kfree(inbuf);
		kfree(frame);
		return -ENOMEM;
	}
	if (copy_from_user(inbuf, ubuf, count)) {
		kfree(inbuf);
		kfree(frame);
		return -EFAULT;
	}
	inbuf[count] = '\0';

	if (count > 4 && !memcmp(inbuf, "raw:", 4)) {
		frame_len = count - 4;
		if (frame_len < 14 || frame_len > ZTE_PON_OMCI_MAX_PDU) {
			kfree(inbuf);
			kfree(frame);
			return -EINVAL;
		}
		memcpy(frame, inbuf + 4, frame_len);
	} else {
		p = inbuf;
		rem = count;
		if (rem > 4 && !memcmp(p, "hex:", 4)) {
			p += 4;
			rem -= 4;
		}
		for (i = 0; i < rem; i++) {
			unsigned char c = p[i];
			int nib;

			if (isspace(c) || c == ':' || c == '-' || c == ',')
				continue;
			if (c >= '0' && c <= '9')
				nib = c - '0';
			else if (c >= 'a' && c <= 'f')
				nib = c - 'a' + 10;
			else if (c >= 'A' && c <= 'F')
				nib = c - 'A' + 10;
			else {
				kfree(inbuf);
				kfree(frame);
				return -EINVAL;
			}
			if (hi < 0) {
				hi = nib;
			} else {
				if (frame_len >= ZTE_PON_OMCI_MAX_PDU) {
					kfree(inbuf);
					kfree(frame);
					return -E2BIG;
				}
				frame[frame_len++] = (u8)((hi << 4) | nib);
				hi = -1;
			}
		}
		if (hi >= 0 || frame_len < 14) {
			kfree(inbuf);
			kfree(frame);
			return -EINVAL;
		}
	}

	zx279133_pon_hw_rx_omci_internal(frame, (unsigned int)frame_len,
					 BIT(15), true);

	kfree(inbuf);
	kfree(frame);
	return (ssize_t)count;
}

static const struct file_operations zx279133_pon_inject_rx_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = zx279133_pon_inject_rx_write,
	.llseek = noop_llseek,
};

/*
 * test_o5: safe no-laser loopback fixture to verify O5 + GEM/T-CONT flow
 * programming & ACL #164 offload contract (zx279133_pon_hw_flow_gem) without
 * EVER enabling txp-gpios or clearing BOSA SOFT_TX_DIS!
 */
static int zx279133_pon_test_o5_show(struct seq_file *m, void *v)
{
	struct zx279133_pon *pon = m->private;
	struct zx279133_bosa_diag bdiag;
	int bosa_ret, txp_val = -1, fg_ret;
	u16 probe_vid = 41, fg_gem = 0;
	u8 fg_tcont = 0;
	bool fg_epon = false;

	bosa_ret = zx279133_bosa_get_diag(&bdiag);

	mutex_lock(&pon->hw_lock);
	if (pon->txp)
		txp_val = gpiod_get_value_cansleep(pon->txp);
	if (pon->flow_count > 0 && pon->flows[0].ani_vid >= 1 &&
	    pon->flows[0].ani_vid < VLAN_VID_MASK)
		probe_vid = pon->flows[0].ani_vid;
	fg_ret = zx279133_pon_hw_flow_gem(probe_vid, 0, &fg_gem, &fg_tcont,
					  &fg_epon);
	seq_printf(m, "loopback_o5=%u mode=%u(%s) onu_state=O%u onu_id=%u service_ready=%u flows=%u\n",
		   pon->loopback_o5 ? 1U : 0U, pon->pon_mode,
		   zx279133_pon_mode_name(pon->pon_mode),
		   pon->pon_onu_state, pon->pon_onu_id,
		   READ_ONCE(pon->service_ready) ? 1U : 0U,
		   pon->flow_count);
	seq_printf(m, "laser_safe tx_enabled=%u txp_gpio=%d bosa_tx_disabled=%u\n",
		   pon->tx_enabled ? 1U : 0U, txp_val,
		   (!bosa_ret && bdiag.present) ? (bdiag.tx_disabled ? 1U : 0U) : 1U);
	seq_printf(m, "flow_gem_probe vid=%u ret=%d gem=%u tcont_or_llid=%u is_epon=%u out_que=0x%x\n",
		   probe_vid, fg_ret, fg_gem, fg_tcont, fg_epon ? 1U : 0U,
		   fg_ret ? 0U : (fg_epon ? ((u32)fg_tcont << 4) : ((u32)fg_tcont << 3)));
	mutex_unlock(&pon->hw_lock);
	return 0;
}

static int zx279133_pon_test_o5_open(struct inode *inode, struct file *file)
{
	return single_open(file, zx279133_pon_test_o5_show, inode->i_private);
}

static ssize_t zx279133_pon_test_o5_write(struct file *file,
					  const char __user *ubuf,
					  size_t count, loff_t *ppos)
{
	struct seq_file *sf = file->private_data;
	struct zx279133_pon *pon = sf ? sf->private : NULL;
	char buf[128];
	char *s;
	int mode, ret = 0;

	if (!pon || !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!count || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	s = strim(buf);

	mutex_lock(&pon->config_lock);

	if (!strcmp(s, "0") || !strcmp(s, "off")) {
		mutex_lock(&pon->hw_lock);
		pon->loopback_o5 = false;
		WRITE_ONCE(pon->service_ready, false);
		pon->pon_onu_state = 1;
		pon->pon_onu_id = 0x3ff;
		WRITE_ONCE(pon->tx_pon_control, ZX279133_PON_TX_IDLE);
		zx279133_pon_set_tx_power(pon, false);
		zx279133_pon_ops_flush_offload();
		zx279133_pon_ops_set_o5_state(false, pon->pon_mode);
		zx279133_pon_bump_state_seq(pon);
		mutex_unlock(&pon->hw_lock);
		mutex_unlock(&pon->config_lock);
		return (ssize_t)count;
	}

	if (strstarts(s, "flow ")) {
		unsigned int alloc_id = 0, gem_id = 0, uni_vid = 0, ani_vid = 0;
		unsigned int act = ZTE_PON_VLAN_PASS;
		struct zte_pon_flow fl = {};

		if (sscanf(s + 5, "%u %u %u %u %u", &alloc_id, &gem_id,
			   &uni_vid, &ani_vid, &act) < 4) {
			mutex_unlock(&pon->config_lock);
			return -EINVAL;
		}
		fl.alloc_id = (u16)alloc_id;
		fl.gem_id = (u16)gem_id;
		fl.uni_vid = (u16)uni_vid;
		fl.ani_vid = (u16)ani_vid;
		fl.pbit_mask = 0xffU;
		fl.vlan_act = (u8)act;

		mutex_lock(&pon->hw_lock);
		/* Enforce laser strictly OFF during test_o5 flow test */
		pon->loopback_o5 = true;
		zx279133_pon_set_tx_power(pon, false);
		ret = zx279133_pon_apply_flows_locked(pon, &fl, 1);
		if (!ret) {
			WRITE_ONCE(pon->service_ready, true);
			zx279133_pon_ops_flush_offload();
			zx279133_pon_bump_state_seq(pon);
		}
		mutex_unlock(&pon->hw_lock);
		mutex_unlock(&pon->config_lock);
		return ret ? ret : (ssize_t)count;
	}

	if (!strcmp(s, "1") || !strcmp(s, "on")) {
		mode = pon->pon_mode;
	} else {
		mode = zx279133_pon_parse_mode_str(s);
		if (mode < 0) {
			mutex_unlock(&pon->config_lock);
			return mode;
		}
	}

	/*
	 * Enter safe no-laser loopback O5:
	 *   1. Latch loopback_o5=true BEFORE hw_init so laser stays 100% OFF.
	 *   2. Initialize 0x17000000 PON MAC + SerDes for target mode.
	 *   3. Program synthetic O5 + default flow for ACL #164 contract tests.
	 */
	mutex_lock(&pon->hw_lock);
	pon->disabled = false;
	pon->loopback_o5 = true;
	zx279133_pon_set_tx_power(pon, false);
	mutex_unlock(&pon->hw_lock);

	ret = zx279133_pon_run_hw_init(pon, (u8)mode, true);

	mutex_lock(&pon->hw_lock);
	if (!ret) {
		bool is_epon = zx279133_pon_mode_is_epon((u8)mode);
		struct zte_pon_flow def_flow = {
			.alloc_id = is_epon ? 0 : 256,
			.gem_id = is_epon ? 0 : 256,
			.uni_vid = is_epon ? ZTE_PON_VLAN_UNSPEC : 41,
			.ani_vid = is_epon ? ZTE_PON_VLAN_UNSPEC : 41,
			.pbit_mask = 0xffU,
			.vlan_act = ZTE_PON_VLAN_PASS,
		};

		pon->loopback_o5 = true;
		zx279133_pon_set_tx_power(pon, false);
		pon->pon_onu_state = 5;
		pon->pon_onu_id = is_epon ? 0 : 1;
		WRITE_ONCE(pon->omcc_gem_id, pon->pon_onu_id);
		WRITE_ONCE(pon->epon_irq_offline, false);
		WRITE_ONCE(pon->epon_usch_quiesced, false);
		pon->epon_connected = is_epon;
		zx279133_pon_apply_flows_locked(pon, &def_flow, 1);
		WRITE_ONCE(pon->service_ready, true);
		zx279133_pon_ops_set_o5_state(true, (u8)mode);
		zx279133_pon_bump_state_seq(pon);
	}
	mutex_unlock(&pon->hw_lock);
	mutex_unlock(&pon->config_lock);
	return ret ? ret : (ssize_t)count;
}

static const struct file_operations zx279133_pon_test_o5_fops = {
	.owner = THIS_MODULE,
	.open = zx279133_pon_test_o5_open,
	.read = seq_read,
	.write = zx279133_pon_test_o5_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t zx279133_pon_control_write(struct file *file,
					  const char __user *ubuf,
					  size_t count, loff_t *ppos)
{
	struct zx279133_pon *pon = file->private_data;
	struct zte_pon_config cfg = {};
	char buf[256];
	char *p, *line;
	int mode, ret = 0;

	if (!pon || !capable(CAP_NET_ADMIN))
		return -EPERM;
	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	p = buf;
	while ((line = strsep(&p, "\n")) != NULL) {
		char *arg;

		line = strim(line);
		if (!*line)
			continue;
		arg = strpbrk(line, " \t");
		if (arg) {
			*arg++ = '\0';
			arg = skip_spaces(arg);
		} else {
			arg = "";
		}

		if (!strcmp(line, "stop") && !*arg) {
			cfg.flags |= ZTE_PON_CFG_F_STOP_LASER;
			break;
		} else if (!strcmp(line, "mode")) {
			mode = zx279133_pon_parse_mode_str(arg);
			if (mode < 0) {
				ret = mode;
				break;
			}
			cfg.pon_mode = (u8)mode;
			cfg.flags |= ZTE_PON_CFG_F_SET_MODE;
		} else if (!strcmp(line, "sn")) {
			if (strscpy(cfg.sn, arg, sizeof(cfg.sn)) < 0) {
				ret = -E2BIG;
				break;
			}
			cfg.flags |= ZTE_PON_CFG_F_SET_CRED;
		} else if (!strcmp(line, "loid")) {
			char *pw = strpbrk(arg, " \t");

			if (pw) {
				*pw++ = '\0';
				if (strscpy(cfg.loid_passwd, skip_spaces(pw),
					    sizeof(cfg.loid_passwd)) < 0) {
					ret = -E2BIG;
					break;
				}
			}
			if (strscpy(cfg.loid, arg, sizeof(cfg.loid)) < 0) {
				ret = -E2BIG;
				break;
			}
			cfg.flags |= ZTE_PON_CFG_F_SET_CRED;
		} else if (!strcmp(line, "regid") || !strcmp(line, "ploam")) {
			if (strscpy(cfg.regid, arg, sizeof(cfg.regid)) < 0) {
				ret = -E2BIG;
				break;
			}
			cfg.flags |= ZTE_PON_CFG_F_SET_CRED;
		} else if (!strcmp(line, "register") && !*arg) {
			cfg.flags |= ZTE_PON_CFG_F_REREGISTER;
		} else if (!strcmp(line, "reinit") && !*arg) {
			cfg.flags |= ZTE_PON_CFG_F_FORCE_REINIT;
		} else if (!*arg) {
			mode = zx279133_pon_parse_mode_str(line);
			if (mode < 0) {
				ret = mode;
				break;
			}
			cfg.pon_mode = (u8)mode;
			cfg.flags |= ZTE_PON_CFG_F_SET_MODE;
		} else {
			ret = -EINVAL;
			break;
		}
	}

	if (!ret)
		ret = zx279133_pon_ioctl_set_config(pon, &cfg);

	memzero_explicit(&cfg, sizeof(cfg));
	memzero_explicit(buf, sizeof(buf));
	return ret < 0 ? ret : (ssize_t)count;
}

static const struct file_operations zx279133_pon_control_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = zx279133_pon_control_write,
	.llseek = noop_llseek,
};
#endif /* CONFIG_DEBUG_FS */

static void zx279133_pon_quiesce(struct zx279133_pon *pon)
{
	unsigned long flags;

	if (!pon)
		return;

	mutex_lock(&pon->config_lock);
	mutex_lock(&pon->hw_lock);
	WRITE_ONCE(pon->stopping, true);
	pon->loopback_o5 = false;
	spin_lock_irqsave(&pon->irq_lock, flags);
	pon->irq_enable_mask = 0;
	if (pon->pon_base && READ_ONCE(pon->clks_enabled)) {
		writel(0xffffffffU, pon->pon_base + 0x44);
		if (zx279133_pon_mmio_ready(pon)) {
			writel(0x000001ff, pon->pon_base + 0x280054);
			writel(0x00000000, pon->pon_base + 0x280000);
		}
	}
	spin_unlock_irqrestore(&pon->irq_lock, flags);
	zx279133_pon_epon_usch_quiesce(pon, false);
	zx279133_pon_set_tx_power(pon, false);
	zx279133_pon_ops_set_o5_state(false, pon->pon_mode);
	mutex_unlock(&pon->hw_lock);

	if (pon->irq_requested) {
		free_irq(pon->irq, pon);
		pon->irq_requested = false;
	}
	cancel_delayed_work_sync(&pon->pon_work);
	wake_up_interruptible_all(&g_zte_pon_waitq);
	mutex_unlock(&pon->config_lock);
}

static int zx279133_pon_hw_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct zx279133_pon *pon;
	struct resource *res;
	unsigned int i;
	int ret;

	pon = devm_kzalloc(dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;
	pon->dev = dev;

	pon->rx_ring = devm_kcalloc(dev, ZX279133_PON_RX_RING_SIZE,
				    sizeof(*pon->rx_ring), GFP_KERNEL);
	if (!pon->rx_ring)
		return -ENOMEM;

	pon->keep_txp_gpio_mux =
		of_property_read_bool(dev->of_node, "zte,keep-txp-gpio-mux");
	pon->defer_tx_until_configured =
		defer_tx_until_configured ||
		of_property_read_bool(dev->of_node, "zte,defer-tx-until-configured");
	if (!of_property_read_u32(dev->of_node, "zte,gpon-serdes-a0",
				  &pon->gpon_serdes_a0))
		pon->has_gpon_serdes_a0 = true;

	/* Eye-safety: ALWAYS initialize txp-gpios OFF (logical 0 = laser disabled). */
	pon->txp = devm_gpiod_get_optional(dev, "txp", GPIOD_OUT_LOW);
	if (IS_ERR(pon->txp))
		return dev_err_probe(dev, PTR_ERR(pon->txp),
				     "cannot request TX power GPIO\n");

	/*
	 * Use devm_ioremap() (non-exclusive) on DT-described reg-names so
	 * 0x17000000..0x17300000, 0x10e100c0..0x10e100cf, and 0x16000000..0x1600ffff
	 * coexist cleanly with pon_route (0x17000080) and pon_serdes PHY.
	 */
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "pon");
	if (!res)
		res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return dev_err_probe(dev, -EINVAL, "missing pon MMIO resource\n");
	pon->pon_base = devm_ioremap(dev, res->start, resource_size(res));

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "serdes-pll");
	if (!res)
		return dev_err_probe(dev, -EINVAL,
				     "missing serdes-pll MMIO resource\n");
	pon->serdes_pll_base = devm_ioremap(dev, res->start, resource_size(res));

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "serdes");
	if (!res)
		return dev_err_probe(dev, -EINVAL,
				     "missing serdes MMIO resource\n");
	pon->pon_serdes_base = devm_ioremap(dev, res->start, resource_size(res));

	if (!pon->pon_base || !pon->serdes_pll_base || !pon->pon_serdes_base)
		return -ENOMEM;

	for (i = 0; i < ZX279133_PON_NUM_GATE_CLKS; i++)
		pon->gate_clks[i].id = zx279133_pon_gate_clk_names[i];
	ret = devm_clk_bulk_get(dev, ZX279133_PON_NUM_GATE_CLKS, pon->gate_clks);
	if (ret)
		return dev_err_probe(dev, ret, "cannot get PON gate clocks\n");

	pon->wclk0_mux = devm_clk_get(dev, "wclk0-mux");
	if (IS_ERR(pon->wclk0_mux))
		return dev_err_probe(dev, PTR_ERR(pon->wclk0_mux),
				     "cannot get wclk0-mux clock\n");
	pon->wclk1_mux = devm_clk_get(dev, "wclk1-mux");
	if (IS_ERR(pon->wclk1_mux))
		return dev_err_probe(dev, PTR_ERR(pon->wclk1_mux),
				     "cannot get wclk1-mux clock\n");
	pon->serdes_mode_mux = devm_clk_get(dev, "serdes-mode-mux");
	if (IS_ERR(pon->serdes_mode_mux))
		return dev_err_probe(dev, PTR_ERR(pon->serdes_mode_mux),
				     "cannot get serdes-mode-mux clock\n");
	pon->pll_sel_mux = devm_clk_get(dev, "pll-sel-mux");
	if (IS_ERR(pon->pll_sel_mux))
		return dev_err_probe(dev, PTR_ERR(pon->pll_sel_mux),
				     "cannot get pll-sel-mux clock\n");
	pon->clk_pon_125m = devm_clk_get(dev, "pon-125m");
	if (IS_ERR(pon->clk_pon_125m))
		return dev_err_probe(dev, PTR_ERR(pon->clk_pon_125m),
				     "cannot get pon-125m clock\n");

	pon->rst_mac = devm_reset_control_get_exclusive(dev, "mac");
	if (IS_ERR(pon->rst_mac))
		return dev_err_probe(dev, PTR_ERR(pon->rst_mac),
				     "cannot get mac reset\n");
	pon->rst_serdes = devm_reset_control_get_exclusive_released(dev, "serdes");
	if (IS_ERR(pon->rst_serdes))
		return dev_err_probe(dev, PTR_ERR(pon->rst_serdes),
				     "cannot get serdes reset\n");
	pon->rst_serdes_apb =
		devm_reset_control_get_exclusive_released(dev, "serdes-apb");
	if (IS_ERR(pon->rst_serdes_apb))
		return dev_err_probe(dev, PTR_ERR(pon->rst_serdes_apb),
				     "cannot get serdes-apb reset\n");

	pon->wq = alloc_workqueue("zx279133-pon-hw",
				  WQ_UNBOUND | WQ_HIGHPRI | WQ_MEM_RECLAIM, 1);
	if (!pon->wq)
		return -ENOMEM;

	mutex_init(&pon->config_lock);
	mutex_init(&pon->hw_lock);
	spin_lock_init(&pon->irq_lock);
	spin_lock_init(&pon->omci_rx_q_lock);
	spin_lock_init(&pon->path_lock);
	spin_lock_init(&pon->omci_tx_lock);
	spin_lock_init(&pon->omci_fifo_lock);
	atomic_set(&pon->master_open, 0);
	pon->state_seq = 1;

	pon->pon_mode = (initial_mode >= 0 &&
			 zx279133_pon_valid_mode((u8)initial_mode)) ?
			(u8)initial_mode : ZTE_PON_MODE_XGPON;
	pon->init_stage = "idle";
	pon->serdes_sequence = "none";
	pon->pon_onu_state = 1;
	pon->pon_onu_id = 0x3ff;
	pon->omcc_gem_id = 0x3ff;
	pon->tx_pon_control = ZX279133_PON_TX_IDLE;
	pon->omci_configured_onu_id = 0x3ff;
	pon->last_omcc_onu_id = 0x3ff;
	pon->last_loid_auth_status = 0xff;
	INIT_DELAYED_WORK(&pon->pon_work, zx279133_pon_work_fn);

	/* Strict eye-safety: force BOTH txp-gpios OFF and BOSA SOFT_TX_DIS=1. */
	zx279133_pon_set_tx_power(pon, false);

	/* Guard 0x16000000 PON SerDes against SGMII overwrite by eth0 phylink. */
	zx279133_pon_serdes_claim_hw(true);

	down_write(&g_zte_pon_rwsem);
	rcu_assign_pointer(g_zx279133_pon, pon);
	up_write(&g_zte_pon_rwsem);

	platform_set_drvdata(pdev, pon);

	pon->irq = platform_get_irq_optional(pdev, 0);
	mutex_lock(&pon->hw_lock);
	ret = zx279133_pon_clk_enable(pon, false);
	if (ret) {
		mutex_unlock(&pon->hw_lock);
		down_write(&g_zte_pon_rwsem);
		WRITE_ONCE(pon->stopping, true);
		RCU_INIT_POINTER(g_zx279133_pon, NULL);
		up_write(&g_zte_pon_rwsem);
		synchronize_net();
		zx279133_pon_serdes_claim_hw(false);
		destroy_workqueue(pon->wq);
		return ret;
	}
	writel(0xffffffffU, pon->pon_base + 0x44);
	if (pon->irq > 0) {
		int irq_ret = request_irq(pon->irq, zx279133_pon_irq,
					  IRQF_SHARED, "zx279133-pon-hw", pon);
		if (irq_ret) {
			dev_warn(dev,
				 "failed to request PON IRQ %d (%d), using timer poll\n",
				 pon->irq, irq_ret);
			pon->irq = -1;
		} else {
			pon->irq_requested = true;
			zx279133_pon_apply_irq_mask(pon);
		}
	}
	mutex_unlock(&pon->hw_lock);
	zx279133_pon_ops_sync_wan_mode(pon->pon_mode);

	pon->miscdev.minor = MISC_DYNAMIC_MINOR;
	pon->miscdev.name = "zte-pon";
	pon->miscdev.fops = &zx279133_pon_misc_fops;
	pon->miscdev.mode = 0600;
	pon->miscdev.parent = dev;
	ret = misc_register(&pon->miscdev);
	if (ret) {
		dev_err(dev, "failed to register /dev/zte-pon (%d)\n", ret);
		down_write(&g_zte_pon_rwsem);
		WRITE_ONCE(pon->stopping, true);
		RCU_INIT_POINTER(g_zx279133_pon, NULL);
		up_write(&g_zte_pon_rwsem);
		wake_up_interruptible_all(&g_zte_pon_waitq);
		synchronize_net();
		zx279133_pon_quiesce(pon);
		zx279133_pon_serdes_claim_hw(false);
		if (pon->clks_enabled) {
			WRITE_ONCE(pon->clks_enabled, false);
			clk_bulk_disable_unprepare(ZX279133_PON_NUM_GATE_CLKS,
						   pon->gate_clks);
		}
		destroy_workqueue(pon->wq);
		return ret;
	}
	pon->misc_registered = true;

#ifdef CONFIG_DEBUG_FS
	pon->pon_debugfs = debugfs_create_dir("zx279133-pon-hw", NULL);
	if (!IS_ERR_OR_NULL(pon->pon_debugfs)) {
		debugfs_create_file("status", 0400, pon->pon_debugfs, pon,
				    &zx279133_pon_status_fops);
		debugfs_create_file("inject_rx", 0200, pon->pon_debugfs, pon,
				    &zx279133_pon_inject_rx_fops);
		debugfs_create_file("test_o5", 0600, pon->pon_debugfs, pon,
				    &zx279133_pon_test_o5_fops);
		debugfs_create_file("hw_regs", 0400, pon->pon_debugfs, pon,
				    &zx279133_pon_hw_regs_fops);
		debugfs_create_file("control", 0200, pon->pon_debugfs, pon,
				    &zx279133_pon_control_fops);
	}
#endif
	dev_info(dev,
		 "ZX279133 optical PON HW MAC ready (/dev/zte-pon ABI v%u, irq=%d, defer_tx=%u, tx_en=%u)\n",
		 ZTE_PON_ABI_VERSION, pon->irq,
		 pon->defer_tx_until_configured ? 1U : 0U,
		 pon->tx_enabled ? 1U : 0U);
	return 0;
}

static void zx279133_pon_hw_shutdown(struct platform_device *pdev)
{
	struct zx279133_pon *pon = platform_get_drvdata(pdev);

	if (pon)
		zx279133_pon_quiesce(pon);
}

static void zx279133_pon_hw_remove(struct platform_device *pdev)
{
	struct zx279133_pon *pon = platform_get_drvdata(pdev);

	if (!pon)
		return;

#ifdef CONFIG_DEBUG_FS
	debugfs_remove_recursive(pon->pon_debugfs);
	pon->pon_debugfs = NULL;
#endif
	if (pon->misc_registered) {
		misc_deregister(&pon->miscdev);
		pon->misc_registered = false;
	}

	down_write(&g_zte_pon_rwsem);
	WRITE_ONCE(pon->stopping, true);
	RCU_INIT_POINTER(g_zx279133_pon, NULL);
	up_write(&g_zte_pon_rwsem);
	wake_up_interruptible_all(&g_zte_pon_waitq);

	synchronize_net();
	zx279133_pon_quiesce(pon);
	zx279133_pon_serdes_claim_hw(false);

	if (pon->clks_enabled) {
		WRITE_ONCE(pon->clks_enabled, false);
		clk_bulk_disable_unprepare(ZX279133_PON_NUM_GATE_CLKS,
					   pon->gate_clks);
	}
	if (pon->wq) {
		destroy_workqueue(pon->wq);
		pon->wq = NULL;
	}
}

static const struct of_device_id zx279133_pon_hw_of_match[] = {
	{ .compatible = "zte,zx279133-pon-hw" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx279133_pon_hw_of_match);

static struct platform_driver zx279133_pon_hw_driver = {
	.probe = zx279133_pon_hw_probe,
	.remove = zx279133_pon_hw_remove,
	.shutdown = zx279133_pon_hw_shutdown,
	.driver = {
		.name = "zx279133-pon-hw",
		.of_match_table = zx279133_pon_hw_of_match,
	},
};
module_platform_driver(zx279133_pon_hw_driver);

MODULE_DESCRIPTION("ZTE ZX279133 standalone optical PON MAC hardware driver");
MODULE_LICENSE("GPL");
