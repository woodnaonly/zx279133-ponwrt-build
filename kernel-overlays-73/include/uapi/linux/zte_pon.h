/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_ZTE_PON_H
#define _UAPI_LINUX_ZTE_PON_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define ZTE_PON_ABI_VERSION		2U
#define ZTE_PON_IOC_MAGIC		'Z'
#define ZTE_PON_DEV_PATH		"/dev/zte-pon"

#define ZTE_PON_MAX_FLOWS		32U
#define ZTE_PON_OMCI_CAP_RING_SIZE	32U
#define ZTE_PON_OMCI_MAX_PDU		1980U

#define ZTE_PON_VLAN_UNSPEC		0xffffU
#define ZTE_PON_VLAN_UNTAGGED		0xfffeU

enum zte_pon_mode {
	ZTE_PON_MODE_EPON		= 0, /* 1.25G/1.25G EPON */
	ZTE_PON_MODE_10GEPON_ASYM	= 1, /* 10G/1.25G 10G-EPON */
	ZTE_PON_MODE_10GEPON_SYM	= 4, /* 10G/10G 10G-EPON */
	ZTE_PON_MODE_GPON		= 6, /* 2.5G/1.25G GPON */
	ZTE_PON_MODE_XGPON		= 7, /* 10G/2.5G XG-PON1 */
	ZTE_PON_MODE_XGSPON		= 8, /* 10G/10G XGS-PON */
};

enum zte_pon_vlan_action {
	ZTE_PON_VLAN_PASS		= 0, /* uni_vid == ani_vid, zero-modify hardware fastpath */
	ZTE_PON_VLAN_TRANSLATE		= 1, /* 1:1 C-tag VID rewrite: uni_vid <-> ani_vid */
	ZTE_PON_VLAN_PUSH_ANI		= 2, /* untagged host <-> tagged ani_vid on GEM */
};

enum zte_pon_cfg_flags {
	ZTE_PON_CFG_F_SET_MODE		= (1U << 0),
	ZTE_PON_CFG_F_SET_CRED		= (1U << 1),
	ZTE_PON_CFG_F_FORCE_REINIT	= (1U << 2),
	ZTE_PON_CFG_F_REREGISTER	= (1U << 3),
	ZTE_PON_CFG_F_STOP_LASER	= (1U << 4),
	ZTE_PON_CFG_F_SET_TUNING	= (1U << 5),
};

enum zte_pon_ik_mode {
	ZTE_PON_IK_IMMEDIATE		= 0,
	ZTE_PON_IK_AFTER_NEXT_TX	= 1, /* ITU-T G.988 9.13.11 ME 332 Set Resp */
	ZTE_PON_IK_AFTER_TWO_TX		= 2,
};

struct zte_pon_info {
	__u32 abi_version;
	__u8  pon_mode;
	__u8  onu_state;        /* 1..7 (O1..O7) */
	__u8  initialized;
	__u8  tx_enabled;
	__u8  rx_los;
	__u8  cdr_locked;
	__u8  pll_locked;
	__u8  ds_synced;
	__u8  keys_derived;
	__u8  omci_mic_verified;
	__u8  service_ready;
	__u8  loid_auth_status; /* 0xff=unset, 0=init, 1=ok, 2=loid_err, 3=pwd_err, 4=conflict */
	__u16 onu_id;
	__u16 flow_count;
	__u32 eqd;
	__u32 state_seq;        /* Increments on every O-state / ONU-ID / reset transition */
	__u32 ploam_rx_cnt;
	__u32 ploam_tx_cnt;
	__u32 omci_rx_cnt;
	__u32 omci_tx_cnt;
	__u32 omci_fifo_recoveries;
	__u32 deactivate_cnt;
	__u32 disable_sn_cnt;
	__u32 o5_stall_recoveries;
	__u32 ugem_omcc_tx_pkts;
	__u32 serdes_pll_reg;
	__u32 serdes_rx_reg;
	__u8  active_tx_path;   /* 0=probing, 1=idm_native, 2=lp_oem */
	__u8  omci_tx_mode;
	__u8  omci_ik_mode;
	__u8  bosa_opsd;
	char  sn[20];
	char  loid[28];
	__u8  pon_tag[8];
};

struct zte_pon_config {
	__u32 flags;            /* bitmask of enum zte_pon_cfg_flags */
	__u8  pon_mode;
	__u8  omci_tx_mode;     /* 5=dual_auto (default), 0=idm48, 3=lp_oem */
	__u8  omci_ik_mode;     /* 1=after_next_tx (default) */
	__u8  reserved;
	char  sn[20];           /* 12-char ASCII+Hex or 16-char Hex */
	char  loid[28];
	char  loid_passwd[16];
	char  regid[76];        /* ASCII (<=36) or "0x" + 72 hex */
};

struct zte_pon_msk {
	__u8  msk[16];
	__u8  ik_mode;          /* enum zte_pon_ik_mode */
	__u8  reserved[3];
};

struct zte_pon_flow {
	__u16 alloc_id;
	__u16 gem_id;
	__u16 uni_vid;          /* Host/Linux side VID or ZTE_PON_VLAN_UNTAGGED/UNSPEC */
	__u16 ani_vid;          /* Optical GEM wire side VID or ZTE_PON_VLAN_UNTAGGED/UNSPEC */
	__u8  pbit_mask;        /* 8-bit PCP bitmap (0xff = all priorities) */
	__u8  vlan_act;         /* enum zte_pon_vlan_action */
	__u8  multicast;
	__u8  aes_enable;
};

struct zte_pon_datapath {
	__u32 count;
	__u8  service_ready;
	__u8  reserved[3];
	struct zte_pon_flow flows[ZTE_PON_MAX_FLOWS];
};

struct zte_pon_omci_cap_entry {
	__u64 mono_ns;
	__u16 len;
	__u8  dir;              /* 1 = RX downstream, 2 = TX upstream */
	__u8  mic_ok;
	__u8  pdu[64];          /* First 64B header + payload preview for diagnostics */
	__u8  reserved[4];      /* Explicit 8-byte struct alignment; zeroed by kernel */
};

struct zte_pon_omci_cap {
	__u32 total_captured;
	__u32 count;
	struct zte_pon_omci_cap_entry entries[ZTE_PON_OMCI_CAP_RING_SIZE];
};

#define ZTE_PON_DIAG_SNAP_VERSION	1U
#define ZTE_PON_DIAG_SCALAR_COUNT	176U

struct zte_pon_diag_flow {
	__u16 alloc_id;
	__u16 gem_id;
	__u16 uni_vid;
	__u16 ani_vid;
	__u8  vlan_act;
	__u8  tcont_idx;
	__u8  multicast;
	__u8  aes_enable;
	__s16 tx_slot;
	__s16 rx_slot;
	__u32 ugem_cnt[4];
	__u32 drsmt_cnt[2];
};

struct zte_pon_diag_snap {
	__u32 version;          /* ZTE_PON_DIAG_SNAP_VERSION */
	__u32 flags;            /* bit0=hw_prepared, bit1=pon_mmio_ready, bit2=is_zx279132 */
	__u64 irq_cnt;
	__u64 omci_tx_packets;
	__u64 omci_tx_drops;
	__u32 flow_count;
	__u32 scalar_count;
	__u8  last_omci_hdr[8];
	__u32 scalars[ZTE_PON_DIAG_SCALAR_COUNT];
	struct zte_pon_diag_flow flows[ZTE_PON_MAX_FLOWS];
};

#define ZTE_PON_IOC_GET_INFO		_IOR(ZTE_PON_IOC_MAGIC, 0x01, struct zte_pon_info)
#define ZTE_PON_IOC_SET_CONFIG		_IOW(ZTE_PON_IOC_MAGIC, 0x02, struct zte_pon_config)
#define ZTE_PON_IOC_SET_MSK		_IOW(ZTE_PON_IOC_MAGIC, 0x03, struct zte_pon_msk)
#define ZTE_PON_IOC_SET_DATAPATH	_IOW(ZTE_PON_IOC_MAGIC, 0x04, struct zte_pon_datapath)
#define ZTE_PON_IOC_SET_AUTH_STATE	_IOW(ZTE_PON_IOC_MAGIC, 0x05, __u32)
#define ZTE_PON_L2BR_STATUS_VERSION	2U
#define ZTE_PON_MAX_L2BR_SLOTS		4U

struct zte_pon_l2br_slot_info {
	__u8  active;
	__u8  vlan_filtered;
	__u8  vlan_act;
	__u8  pon_pcp;
	__u8  lan_pcp;
	__u8  tcont_idx;
	__u8  lan_port_mask;
	__u8  lan_tag_mask;
	__u16 br_vid;
	__u16 uni_vid;
	__u16 wire_vid;
	__u16 mcast_vid;
	__u16 lan_vid;
	__u16 gem_id;
	__u16 usch_qid;
	__u16 pon_tci;
	__u16 lan_tci;
	__u16 fdb_learned;
	__u16 fdb_hw_active;
	__s16 tx_mon_slot;
	__s16 rx_mon_slot;
	__u16 reserved;
	__u32 ugem_cnt[4];
	__u32 drsmt_cnt[2];
	char  br_name[16];
	char  pon_ifname[16];
	char  mcast_ifname[16];
	char  lan_ports[64];
};

struct zte_pon_l2br_status {
	__u32 version;
	__u8  ppu_armed;
	__u8  vid_key_active;
	__u8  active_wan_port;
	__u8  active_count;
	__u16 fdb_cache_used;
	__u16 fdb_hw_programmed;
	__u32 sdet_pon_in_ok;
	__u32 sdet_pon_eop_out;
	__u32 pon_sta_tx_pkts;
	__u32 pon_sta_rx_pkts;
	struct zte_pon_l2br_slot_info slots[ZTE_PON_MAX_L2BR_SLOTS];
};

#define ZTE_PON_EPON_CTRL_F_FEC_TX	(1U << 0)
#define ZTE_PON_EPON_CTRL_F_FEC_RX	(1U << 1)
#define ZTE_PON_EPON_CTRL_F_SILENCE	(1U << 2)
#define ZTE_PON_EPON_CTRL_F_WAN_EN	(1U << 3)

struct zte_pon_epon_churning {
	__u8  llid_idx;   /* 0..7 */
	__u8  key_idx;    /* 0 or 1 */
	__u8  key_len;    /* 3 (1G-EPON), 9 (10G-EPON Triple Churning), 16 (AES-128) */
	__u8  mode;       /* 0 = Triple Churning, 1 = AES-128 */
	__u8  key[16];
};

struct zte_pon_epon_ctrl {
	__u32 flags;      /* bitmask of ZTE_PON_EPON_CTRL_F_* */
	__u8  fec_tx;
	__u8  fec_rx;
	__u8  wan_en;
	__u8  reserved;
	__u32 silence_sec; /* >0 silences TX/RX for N seconds, 0 reconnects */
};

#define ZTE_PON_EPON_INFO_VERSION	2U

struct zte_pon_epon_info {
	__u32 version;
	__u8  pon_mode;
	__u8  llid_idx;
	__u8  registered;
	__u8  ds_sync;
	__u8  fec_rx_en;
	__u8  fec_tx_en;
	__u8  churning_active;
	__u8  churning_key_idx;
	__u16 assigned_llid;     /* OLT-assigned 16-bit LLID (0xffff if unregistered) */
	__u16 reserved;
	__u8  mac_addr[6];
	__u8  pad[2];
	__u32 mpcp_rx_disgate;
	__u32 mpcp_rx_norgate;
	__u32 mpcp_rx_register;
	__u32 mpcp_tx_reg_req;
	__u32 mpcp_tx_reg_ack;
	__u32 mpcp_tx_report;
	__u32 fec_ok_blocks;
	__u32 fec_corr_cwds;
	__u32 fec_uncorr_blks;
	__u32 rx_crc32_errs;
	__u32 rx_oam_cnt;
	__u32 tx_oam_cnt;
	__u32 mpcp_nack_cnt;
	__u32 mpcp_dereg_cnt;
	__u32 churning_keys_set;
	__u32 reg_state_reg;     /* raw 0x1c0008 (10G Sym) or 0x180004 (Asym/1G) */
	__u32 dn_sync_reg;       /* raw 0x200804 (10G) or 0x180160 (1G) */
	__u32 los_reg;           /* raw 0x20083c / 0x180034 / 0x0c4014 */
	__u32 eop_err_cnt;       /* cumulative EMAC EOP ERR (0x180010/1c0010 BIT(2)) */
	__u32 l1_recov_cnt;      /* L1 XEDMAC RX pulse + 0x180368=0x50 recoveries */
	__u32 l2_recov_cnt;      /* L2 EMAC 0x18 BIT(8) + 0x24=0xc9 soft resets */
	__u32 uopc_pre_gap;      /* raw NPPT 0x30254 UOPC_PRE_AFULL_GAP0 */
	__u32 uopc_fifo_sel0;    /* raw NPPT 0x3020c UOPC_FIFO_SELECT0 */
	__u32 red_fec_en;        /* raw NPPT 0x20080 RED 10G US FEC overhead */
};

#define ZTE_PON_IOC_GET_OMCI_CAP	_IOR(ZTE_PON_IOC_MAGIC, 0x06, struct zte_pon_omci_cap)
#define ZTE_PON_IOC_GET_DIAG_SNAP	_IOR(ZTE_PON_IOC_MAGIC, 0x07, struct zte_pon_diag_snap)
#define ZTE_PON_IOC_GET_L2BR		_IOR(ZTE_PON_IOC_MAGIC, 0x08, struct zte_pon_l2br_status)
#define ZTE_PON_IOC_SET_EPON_CHURNING	_IOW(ZTE_PON_IOC_MAGIC, 0x09, struct zte_pon_epon_churning)
#define ZTE_PON_IOC_SET_EPON_CTRL	_IOW(ZTE_PON_IOC_MAGIC, 0x0a, struct zte_pon_epon_ctrl)
#define ZTE_PON_IOC_GET_EPON_INFO	_IOR(ZTE_PON_IOC_MAGIC, 0x0b, struct zte_pon_epon_info)

#endif /* _UAPI_LINUX_ZTE_PON_H */
