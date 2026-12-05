// SPDX-License-Identifier: GPL-2.0-only
/*
 * Multi-protocol PON control glue for the ZX279133 WAN netdev.
 *
 * Supports configuring all 6 ZX279133 physical PON modes (GPON, XG-PON,
 * XGS-PON, EPON, 10G-EPON asymmetric, 10G-EPON symmetric) plus auto mode
 * through the PON SerDes driver (0x16000000), reports honest chip vs BOSA
 * hardware capability bitmasks, exposes optical BOSA diagnostics, and hosts
 * the raw management netdevs ("omci" and "oam").
 *
 * The 0x17000000 hardware PON MAC (PLOAM/MPCP/T-CONT/GEM/LLID) is NOT
 * programmed here yet, so activation state remains honest (O1 without fiber,
 * OAM/OMCI TX return -ENOLINK until link activation exists).
 */

#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/leds.h>
#include <linux/phy/phy.h>
#include <linux/phy/phy-zx279133-pon.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/zx279133-bosa.h>
#include <net/genetlink.h>
#include <net/netlink.h>

#include "zx279133.h"
#include "zxpon.h"

static const struct nla_policy zxpon_policy[ZXPON_A_MAX] = {
	[ZXPON_A_STATE] = { .type = NLA_NUL_STRING },
	[ZXPON_A_SN] = NLA_POLICY_EXACT_LEN(ZXPON_SN_LEN),
	[ZXPON_A_REGID] = NLA_POLICY_EXACT_LEN(ZXPON_REGID_LEN),
	[ZXPON_A_ALLOC] = { .type = NLA_U16 },
	[ZXPON_A_GEM] = { .type = NLA_U16 },
	[ZXPON_A_OMCC] = { .type = NLA_U8 },
	[ZXPON_A_KEY] = NLA_POLICY_EXACT_LEN(ZXPON_KEY_LEN),
	[ZXPON_A_OMCI_FRAME] = NLA_POLICY_EXACT_LEN(ZXPON_OMCI_LEN),
	[ZXPON_A_MODE] = { .type = NLA_U8 },
	[ZXPON_A_ACTIVE_MODE] = { .type = NLA_U8 },
	[ZXPON_A_CHIP_CAPS] = { .type = NLA_U32 },
	[ZXPON_A_BOSA_CAPS] = { .type = NLA_U32 },
	[ZXPON_A_OAM_FRAME] = NLA_POLICY_RANGE(NLA_BINARY, ZXPON_OAM_MIN_LEN,
					       ZXPON_OAM_MAX_LEN),
	[ZXPON_A_OMCI_EXT_FRAME] = NLA_POLICY_RANGE(NLA_BINARY,
						    ZXPON_OMCI_EXT_MIN_LEN,
						    ZXPON_OMCI_EXT_MAX_LEN),
	[ZXPON_A_GPON_PWD] = NLA_POLICY_EXACT_LEN(ZXPON_GPON_PWD_LEN),
	[ZXPON_A_ONU_MAC] = NLA_POLICY_EXACT_LEN(ZXPON_MAC_LEN),
};

static struct zxpon zx_state;
static DEFINE_MUTEX(zx_pon_lock);
static struct net_device *zx_wan;
static struct net_device *zx_omci;
static struct net_device *zx_oam;
static struct led_trigger *zx_green;

static enum zxpon_mode zx_configured_mode = ZXPON_MODE_XGPON;
static enum zxpon_mode zx_active_mode = ZXPON_MODE_XGPON;
/* Software shadow of ONU credentials until 0x17000000 PON MAC hardware binding lands. */
static uint8_t zx_gpon_pwd[ZXPON_GPON_PWD_LEN];
static uint8_t zx_onu_mac[ZXPON_MAC_LEN];
static u64 zx_oam_submitted;
static u64 zx_oam_completed;
static int zx_oam_error = -ENOLINK;

/*
 * The family is filled in further down, next to the ops table that has to
 * exist before it can be named - and the reply path below needs the family
 * before that.  A tentative definition is the C way of saying "it comes
 * later": the tentative one here, the real one next to zxpon_ops.
 */
static struct genl_family zxpon_family;
static struct delayed_work zx_tick;
static int zx_alive;
static int zx_family_ok;
static int zx_nb_ok;

static enum zx279133_pon_serdes_mode zxpon_to_serdes_mode(enum zxpon_mode mode)
{
	switch (mode) {
	case ZXPON_MODE_GPON:
		return ZX279133_PON_SERDES_GPON;
	case ZXPON_MODE_XGPON:
		return ZX279133_PON_SERDES_XGPON;
	case ZXPON_MODE_XGSPON:
		return ZX279133_PON_SERDES_XGSPON;
	case ZXPON_MODE_EPON:
		return ZX279133_PON_SERDES_EPON;
	case ZXPON_MODE_10GEPON_ASYM:
		return ZX279133_PON_SERDES_10GEPON_ASYM;
	case ZXPON_MODE_10GEPON_SYM:
		return ZX279133_PON_SERDES_10GEPON_SYM;
	default:
		return ZX279133_PON_SERDES_NONE;
	}
}

static enum zxpon_mode zxpon_auto_default_mode(u32 bosa_caps)
{
	if (bosa_caps & ZXPON_CAP_XGPON)
		return ZXPON_MODE_XGPON;
	if (bosa_caps & ZXPON_CAP_XGSPON)
		return ZXPON_MODE_XGSPON;
	if (bosa_caps & ZXPON_CAP_10GEPON_ASYM)
		return ZXPON_MODE_10GEPON_ASYM;
	if (bosa_caps & ZXPON_CAP_10GEPON_SYM)
		return ZXPON_MODE_10GEPON_SYM;
	if (bosa_caps & ZXPON_CAP_GPON)
		return ZXPON_MODE_GPON;
	if (bosa_caps & ZXPON_CAP_EPON)
		return ZXPON_MODE_EPON;
	return ZXPON_MODE_XGPON;
}

static void zxpon_apply_carrier(void)
{
	struct net_device *wan = NULL;
	int o5 = 0;

	mutex_lock(&zx_pon_lock);
	if (zx_alive) {
		o5 = zxpon_state(&zx_state) == ZXPON_O5;
		if (zx_wan) {
			wan = zx_wan;
			dev_hold(wan);
		}
		if (zx_green)
			led_trigger_event(zx_green, o5 ? LED_FULL : LED_OFF);
	}
	mutex_unlock(&zx_pon_lock);

	if (wan) {
		if (o5)
			netif_carrier_on(wan);
		else if (netif_carrier_ok(wan))
			netif_carrier_off(wan);
		dev_put(wan);
	}
}

static void zxpon_tick_work(struct work_struct *work)
{
	bool alive;

	mutex_lock(&zx_pon_lock);
	alive = zx_alive;
	if (alive)
		zxpon_tick(&zx_state, 100);
	mutex_unlock(&zx_pon_lock);

	if (!alive)
		return;

	zxpon_apply_carrier();

	mutex_lock(&zx_pon_lock);
	if (zx_alive)
		queue_delayed_work(system_dfl_wq, &zx_tick, msecs_to_jiffies(100));
	mutex_unlock(&zx_pon_lock);
}

static int zxpon_net_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct net_device *oam = NULL;
	bool match;

	mutex_lock(&zx_pon_lock);
	match = zx_alive && zx_wan && dev == zx_wan;
	if (match && event == NETDEV_CHANGEADDR && zx_oam) {
		oam = zx_oam;
		dev_hold(oam);
	}
	mutex_unlock(&zx_pon_lock);
	if (!match)
		return NOTIFY_DONE;
	if (event == NETDEV_CHANGEADDR && oam) {
		if (oam->reg_state == NETREG_REGISTERED)
			eth_hw_addr_inherit(oam, dev);
		dev_put(oam);
		return NOTIFY_DONE;
	}
	if (event == NETDEV_CHANGE || event == NETDEV_UP)
		zxpon_apply_carrier();
	return NOTIFY_DONE;
}

static struct notifier_block zxpon_net_nb = {
	.notifier_call = zxpon_net_event,
};

static ssize_t pon_state_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	const char *name;

	mutex_lock(&zx_pon_lock);
	name = zxpon_state_name(&zx_state);
	mutex_unlock(&zx_pon_lock);
	return sysfs_emit(buf, "%s\n", name);
}
static DEVICE_ATTR_RO(pon_state);

static ssize_t pon_mode_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	enum zxpon_mode cfg, act;
	const char *family;

	mutex_lock(&zx_pon_lock);
	cfg = zx_configured_mode;
	act = zx_active_mode;
	mutex_unlock(&zx_pon_lock);

	if (zxpon_mode_is_ieee(act))
		family = "ieee";
	else if (zxpon_mode_is_itu(act))
		family = "itu";
	else
		family = "auto";

	return sysfs_emit(buf, "configured=%s active=%s family=%s\n",
			  zxpon_mode_name(cfg), zxpon_mode_name(act), family);
}
static DEVICE_ATTR_RO(pon_mode);

static ssize_t pon_caps_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	enum zxpon_mode act;
	u32 bosa_caps;
	unsigned int compat;

	mutex_lock(&zx_pon_lock);
	act = zx_active_mode;
	mutex_unlock(&zx_pon_lock);

	bosa_caps = zx279133_bosa_get_caps();
	if (!bosa_caps)
		compat = 1;
	else
		compat = !!(bosa_caps & (1U << act));

	return sysfs_emit(buf, "chip=0x%02x bosa=0x%02x compatible=%u\n",
			  ZXPON_CAP_ALL_CHIP, bosa_caps, compat);
}
static DEVICE_ATTR_RO(pon_caps);

static ssize_t pon_serdes_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct zx279133_eth *eth = netdev_priv(to_net_dev(dev));
	struct zx279133_pon_serdes_status st;
	int ret;

	memset(&st, 0, sizeof(st));
	if (!eth || !eth->serdes)
		return sysfs_emit(buf, "profile=none mode=0 pll_lock=0 cdr_lock=0 rx_los=1 pll_reg=0x00000000 rx_reg=0x00000000 diff=0\n");

	ret = zx279133_pon_serdes_get_status(eth->serdes, &st);
	if (ret)
		return sysfs_emit(buf, "profile=unavailable mode=0 pll_lock=0 cdr_lock=0 rx_los=1 pll_reg=0x00000000 rx_reg=0x00000000 diff=0\n");

	return sysfs_emit(buf,
			  "profile=%s mode=%u pll_lock=%u cdr_lock=%u rx_los=%u pll_reg=0x%08x rx_reg=0x%08x diff=%u\n",
			  st.profile_name ? st.profile_name : "unknown",
			  st.mode, st.pll_locked, st.cdr_locked, st.rx_los,
			  st.pll_status, st.rx_status, st.diff_words);
}
static DEVICE_ATTR_RO(pon_serdes);

static ssize_t pon_bosa_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct zx279133_bosa_diag diag;
	int ret;

	memset(&diag, 0, sizeof(diag));
	ret = zx279133_bosa_get_diag(&diag);
	if (ret || !diag.present)
		return sysfs_emit(buf,
				  "present=0 chip=none pn=none id=0x00 caps=0x00 temp_mc=0 vcc_mv=0 bias_ua=0 tx_01uw=0 rx_01uw=0 tx_disable=1 rx_los=1\n");

	return sysfs_emit(buf,
			  "present=1 chip=%s pn=%s id=0x%02x caps=0x%02x temp_mc=%d vcc_mv=%u bias_ua=%u tx_01uw=%u rx_01uw=%u tx_disable=%u rx_los=%u\n",
			  diag.chip_name[0] ? diag.chip_name : "unknown",
			  diag.part_number[0] ? diag.part_number : "unknown",
			  diag.chip_id, diag.supported_modes,
			  diag.temp_mc, diag.vcc_mv, diag.bias_ua,
			  diag.tx_power_01uw, diag.rx_power_01uw,
			  diag.tx_disabled, diag.rx_los);
}
static DEVICE_ATTR_RO(pon_bosa);

static bool zxpon_omci_channel(u16 *gem)
{
	bool ready;

	mutex_lock(&zx_pon_lock);
	ready = zx_alive &&
		zxpon_state(&zx_state) == ZXPON_O5 &&
		zxpon_omcc_gem(&zx_state, gem);
	mutex_unlock(&zx_pon_lock);
	return ready;
}

static ssize_t omci_transport_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct zx279133_eth *eth = netdev_priv(to_net_dev(dev));
	u16 gem;
	bool ready = zxpon_omci_channel(&gem);
	u64 submitted, completed;
	int error;

	mutex_lock(&eth->datapath_lock);
	spin_lock_bh(&eth->tx_lock);
	ready = ready && eth->tx_prepared && !eth->tx_stopping;
	submitted = eth->omci_submitted;
	completed = eth->omci_completed;
	error = eth->omci_error;
	spin_unlock_bh(&eth->tx_lock);
	mutex_unlock(&eth->datapath_lock);
	return sysfs_emit(buf, "implemented=1 ready=%u rx_ready=0 mic_ready=0 submitted=%llu completed=%llu error=%d\n",
			  ready, submitted, completed,
			  ready ? error : -ENOLINK);
}
static DEVICE_ATTR_RO(omci_transport);

static ssize_t oam_transport_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	u64 sub, comp;
	int err;

	mutex_lock(&zx_pon_lock);
	sub = zx_oam_submitted;
	comp = zx_oam_completed;
	err = zx_oam_error;
	mutex_unlock(&zx_pon_lock);

	/* IEEE MPCP/OAM hardware MAC (0x17000000) is not wired yet: ready=0. */
	return sysfs_emit(buf, "implemented=1 ready=0 rx_ready=0 submitted=%llu completed=%llu error=%d\n",
			  sub, comp, err);
}
static DEVICE_ATTR_RO(oam_transport);

static int zxpon_get_state(struct sk_buff *skb, struct genl_info *info)
{
	struct sk_buff *msg;
	void *hdr;
	const char *name;
	enum zxpon_mode cfg, act;
	u32 bosa_caps;

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put_reply(msg, info, &zxpon_family, 0, info->genlhdr->cmd);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	mutex_lock(&zx_pon_lock);
	name = zxpon_state_name(&zx_state);
	cfg = zx_configured_mode;
	act = zx_active_mode;
	mutex_unlock(&zx_pon_lock);
	bosa_caps = zx279133_bosa_get_caps();

	if (nla_put_string(msg, ZXPON_A_STATE, name) ||
	    nla_put_u8(msg, ZXPON_A_MODE, (u8)cfg) ||
	    nla_put_u8(msg, ZXPON_A_ACTIVE_MODE, (u8)act) ||
	    nla_put_u32(msg, ZXPON_A_CHIP_CAPS, ZXPON_CAP_ALL_CHIP) ||
	    nla_put_u32(msg, ZXPON_A_BOSA_CAPS, bosa_caps)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int zxpon_get_caps_cmd(struct sk_buff *skb, struct genl_info *info)
{
	struct sk_buff *msg;
	void *hdr;
	enum zxpon_mode cfg, act;
	u32 bosa_caps;

	msg = genlmsg_new(NLMSG_GOODSIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put_reply(msg, info, &zxpon_family, 0, info->genlhdr->cmd);
	if (!hdr) {
		nlmsg_free(msg);
		return -ENOMEM;
	}
	mutex_lock(&zx_pon_lock);
	cfg = zx_configured_mode;
	act = zx_active_mode;
	mutex_unlock(&zx_pon_lock);
	bosa_caps = zx279133_bosa_get_caps();

	if (nla_put_u8(msg, ZXPON_A_MODE, (u8)cfg) ||
	    nla_put_u8(msg, ZXPON_A_ACTIVE_MODE, (u8)act) ||
	    nla_put_u32(msg, ZXPON_A_CHIP_CAPS, ZXPON_CAP_ALL_CHIP) ||
	    nla_put_u32(msg, ZXPON_A_BOSA_CAPS, bosa_caps)) {
		genlmsg_cancel(msg, hdr);
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int zxpon_set_mode_cmd(struct sk_buff *skb, struct genl_info *info)
{
	struct net_device *wan = NULL;
	struct zx279133_eth *eth;
	enum zxpon_mode req_mode, target_mode;
	enum zx279133_pon_serdes_mode serdes_mode;
	u32 bosa_caps;
	u8 raw_mode;
	int ret = 0;

	if (!info->attrs[ZXPON_A_MODE])
		return -EINVAL;

	raw_mode = nla_get_u8(info->attrs[ZXPON_A_MODE]);
	if (raw_mode >= ZXPON_MODE_MAX)
		return -EINVAL;

	req_mode = (enum zxpon_mode)raw_mode;
	bosa_caps = zx279133_bosa_get_caps();
	target_mode = (req_mode == ZXPON_MODE_AUTO) ?
		      zxpon_auto_default_mode(bosa_caps) : req_mode;
	serdes_mode = zxpon_to_serdes_mode(target_mode);

	mutex_lock(&zx_pon_lock);
	if (zx_alive && zx_wan) {
		wan = zx_wan;
		dev_hold(wan);
	}
	mutex_unlock(&zx_pon_lock);

	if (wan) {
		eth = netdev_priv(wan);
		if (eth && eth->serdes && serdes_mode != ZX279133_PON_SERDES_NONE) {
			/* Keep lock order datapath_lock -> xmac_lock. */
			mutex_lock(&eth->datapath_lock);
			mutex_lock(&eth->xmac_lock);
			ret = zx279133_pon_serdes_set_pon_mode(eth->serdes,
							       serdes_mode);
			mutex_unlock(&eth->xmac_lock);
			mutex_unlock(&eth->datapath_lock);
			if (ret) {
				dev_put(wan);
				return ret;
			}
		}
	}

	mutex_lock(&zx_pon_lock);
	if (!zx_alive) {
		mutex_unlock(&zx_pon_lock);
		if (wan)
			dev_put(wan);
		return -ENODEV;
	}
	zx_configured_mode = req_mode;
	zx_active_mode = target_mode;
	mutex_unlock(&zx_pon_lock);

	if (wan) {
		dev_info(&wan->dev, "PON mode set: configured=%s active=%s (bosa_caps=0x%02x)\n",
			 zxpon_mode_name(req_mode), zxpon_mode_name(target_mode),
			 bosa_caps);
		dev_put(wan);
	}

	zxpon_apply_carrier();
	return 0;
}

/*
 * The netlink handler, not the setter: zxpon.c already owns
 * zxpon_set_identity(zxpon *, sn, regid), and a handler with the same name
 * made the two one function - the call below then read as "too many
 * arguments to function 'zxpon_set_identity'" and the definition as a
 * conflicting type.  The nl_ prefix says which of the two this is.
 */
static int zxpon_nl_set_identity(struct sk_buff *skb, struct genl_info *info)
{
	const uint8_t *sn, *regid;

	if (!info->attrs[ZXPON_A_SN] || !info->attrs[ZXPON_A_REGID])
		return -EINVAL;
	sn = nla_data(info->attrs[ZXPON_A_SN]);
	regid = nla_data(info->attrs[ZXPON_A_REGID]);
	mutex_lock(&zx_pon_lock);
	zxpon_set_identity(&zx_state, sn, regid);
	if (info->attrs[ZXPON_A_GPON_PWD])
		memcpy(zx_gpon_pwd, nla_data(info->attrs[ZXPON_A_GPON_PWD]),
		       ZXPON_GPON_PWD_LEN);
	if (info->attrs[ZXPON_A_ONU_MAC])
		memcpy(zx_onu_mac, nla_data(info->attrs[ZXPON_A_ONU_MAC]),
		       ZXPON_MAC_LEN);
	mutex_unlock(&zx_pon_lock);
	zxpon_apply_carrier();
	return 0;
}

static int zxpon_add_tcont_cmd(struct sk_buff *skb, struct genl_info *info)
{
	/* No ZX279133 T-CONT table backend yet: do not ACK a software-only write. */
	return -EOPNOTSUPP;
}

static int zxpon_map_cmd(struct sk_buff *skb, struct genl_info *info)
{
	return -EOPNOTSUPP;
}

static int zxpon_set_key_cmd(struct sk_buff *skb, struct genl_info *info)
{
	return -EOPNOTSUPP;
}

static int zxpon_omci_tx_cmd(struct sk_buff *skb, struct genl_info *info)
{
	struct net_device *wan = NULL;
	const u8 *frame;
	size_t frame_len;
	u16 gem;
	int ret;

	if (info->attrs[ZXPON_A_OMCI_FRAME]) {
		frame = nla_data(info->attrs[ZXPON_A_OMCI_FRAME]);
		frame_len = ZXPON_OMCI_LEN;
		/* Baseline response/notification with an already supplied MIC. */
		if (frame[3] != 0x0a || (frame[2] & 0xc0) ||
		    frame[40] || frame[41] || frame[42] || frame[43] != 0x28)
			return -EBADMSG;
	} else if (info->attrs[ZXPON_A_OMCI_EXT_FRAME]) {
		u16 declared_len;

		frame = nla_data(info->attrs[ZXPON_A_OMCI_EXT_FRAME]);
		frame_len = nla_len(info->attrs[ZXPON_A_OMCI_EXT_FRAME]);
		if (frame_len < ZXPON_OMCI_EXT_MIN_LEN ||
		    frame_len > ZXPON_OMCI_EXT_MAX_LEN)
			return -EBADMSG;
		if (frame[3] != 0x0b || (frame[2] & 0xc0))
			return -EBADMSG;
		declared_len = ((u16)frame[8] << 8) | frame[9];
		if ((size_t)declared_len + 14 != frame_len)
			return -EBADMSG;
	} else {
		return -EINVAL;
	}

	mutex_lock(&zx_pon_lock);
	if (zx_alive && zx_wan &&
	    zxpon_state(&zx_state) == ZXPON_O5 &&
	    zxpon_omcc_gem(&zx_state, &gem)) {
		wan = zx_wan;
		dev_hold(wan);
	}
	mutex_unlock(&zx_pon_lock);

	if (!wan)
		return -ENOLINK;

	ret = zx279133_omci_send(netdev_priv(wan), gem, frame, frame_len);
	dev_put(wan);
	return ret;
}

static int zxpon_oam_tx_cmd(struct sk_buff *skb, struct genl_info *info)
{
	static const u8 slow_proto_dst[6] = { 0x01, 0x80, 0xc2, 0x00, 0x00, 0x02 };
	const u8 *frame;
	size_t len;

	if (!info->attrs[ZXPON_A_OAM_FRAME])
		return -EINVAL;

	frame = nla_data(info->attrs[ZXPON_A_OAM_FRAME]);
	len = nla_len(info->attrs[ZXPON_A_OAM_FRAME]);
	if (len < ZXPON_OAM_MIN_LEN || len > ZXPON_OAM_MAX_LEN)
		return -EBADMSG;

	/* IEEE 802.3ah Slow Protocols OAMPDU: dst 01:80:c2:00:00:02, ethertype 0x8809, subtype 0x03. */
	if (memcmp(frame, slow_proto_dst, sizeof(slow_proto_dst)) != 0 ||
	    frame[12] != 0x88 || frame[13] != 0x09 || frame[14] != 0x03)
		return -EBADMSG;

	/* Hardware EPON/10G-EPON MPCP/OAM MAC (0x17000000) is not wired yet. */
	mutex_lock(&zx_pon_lock);
	zx_oam_error = -ENOLINK;
	mutex_unlock(&zx_pon_lock);
	return -ENOLINK;
}

static const struct genl_ops zxpon_ops[] = {
	{
		.cmd = ZXPON_CMD_OMCI_TX,
		.flags = GENL_ADMIN_PERM,
		.policy = zxpon_policy,
		.doit = zxpon_omci_tx_cmd,
	},
	{
		.cmd = ZXPON_CMD_OAM_TX,
		.flags = GENL_ADMIN_PERM,
		.policy = zxpon_policy,
		.doit = zxpon_oam_tx_cmd,
	},
	{
		.cmd = ZXPON_CMD_GET_STATE,
		.policy = zxpon_policy,
		.doit = zxpon_get_state,
	},
	{
		.cmd = ZXPON_CMD_GET_CAPS,
		.policy = zxpon_policy,
		.doit = zxpon_get_caps_cmd,
	},
	{
		.cmd = ZXPON_CMD_SET_MODE,
		.flags = GENL_ADMIN_PERM,
		.policy = zxpon_policy,
		.doit = zxpon_set_mode_cmd,
	},
	{
		.cmd = ZXPON_CMD_SET_IDENTITY,
		.flags = GENL_ADMIN_PERM,
		.policy = zxpon_policy,
		.doit = zxpon_nl_set_identity,
	},
	{
		.cmd = ZXPON_CMD_ADD_TCONT,
		.flags = GENL_ADMIN_PERM,
		.policy = zxpon_policy,
		.doit = zxpon_add_tcont_cmd,
	},
	{
		.cmd = ZXPON_CMD_ADD_GEM,
		.flags = GENL_ADMIN_PERM,
		.policy = zxpon_policy,
		.doit = zxpon_map_cmd,
	},
	{
		.cmd = ZXPON_CMD_MAP_GEM,
		.flags = GENL_ADMIN_PERM,
		.policy = zxpon_policy,
		.doit = zxpon_map_cmd,
	},
	{
		.cmd = ZXPON_CMD_SET_KEY,
		.flags = GENL_ADMIN_PERM,
		.policy = zxpon_policy,
		.doit = zxpon_set_key_cmd,
	},
};

static struct genl_family zxpon_family = {
	.name = "zxpon",
	.version = 1,
	.maxattr = ZXPON_A_MAX - 1,
	.ops = zxpon_ops,
	.n_ops = ARRAY_SIZE(zxpon_ops),
	.resv_start_op = ZXPON_CMD_MAX,
	.module = THIS_MODULE,
};

/* These netdevs are raw RX endpoints. TX uses the privileged zxpon genl
 * commands whose ACK follows hardware submission instead of packet enqueue.
 */
static netdev_tx_t zxpon_mgmt_xmit(struct sk_buff *skb, struct net_device *dev)
{
	dev_kfree_skb(skb);
	dev->stats.tx_dropped++;
	dev->stats.tx_errors++;
	return NETDEV_TX_OK;
}

static int zxpon_mgmt_open(struct net_device *dev)
{
	/* No Ethernet carrier is invented for management endpoints. */
	netif_carrier_off(dev);
	netif_start_queue(dev);
	return 0;
}

static int zxpon_mgmt_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	netif_carrier_off(dev);
	return 0;
}

static const struct net_device_ops zxpon_mgmt_ops = {
	.ndo_open = zxpon_mgmt_open,
	.ndo_stop = zxpon_mgmt_stop,
	.ndo_start_xmit = zxpon_mgmt_xmit,
};

static void zxpon_omci_setup(struct net_device *dev)
{
	dev->netdev_ops = &zxpon_mgmt_ops;
	dev->mtu = ZXPON_OMCI_LEN;
	dev->min_mtu = ZXPON_OMCI_EXT_MIN_LEN;
	dev->max_mtu = ZXPON_OMCI_EXT_MAX_LEN;
	dev->hard_header_len = 0;
	dev->addr_len = 0;
	dev->type = ARPHRD_NONE;
	dev->flags = IFF_POINTOPOINT | IFF_NOARP;
	dev->priv_flags |= IFF_NO_QUEUE;
	dev->needs_free_netdev = true;
}

static void zxpon_oam_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &zxpon_mgmt_ops;
	dev->min_mtu = ZXPON_OAM_MIN_LEN;
	dev->max_mtu = ZXPON_OAM_MAX_LEN;
	dev->flags |= IFF_NOARP;
	dev->priv_flags |= IFF_NO_QUEUE;
	dev->needs_free_netdev = true;
}

void zx279133_pon_note_rxsd(int light)
{
	bool alive;

	mutex_lock(&zx_pon_lock);
	alive = zx_alive;
	if (alive)
		zxpon_set_los(&zx_state, light ? 0 : 1);
	mutex_unlock(&zx_pon_lock);
	if (alive)
		zxpon_apply_carrier();
}

void zx279133_pon_carrier_kick(struct net_device *ndev)
{
	bool alive;

	mutex_lock(&zx_pon_lock);
	alive = zx_alive;
	if (alive && ndev && !zx_wan)
		zx_wan = ndev;
	mutex_unlock(&zx_pon_lock);
	if (alive)
		zxpon_apply_carrier();
}

void zx279133_pon_attach(struct net_device *ndev)
{
	struct led_trigger *green = NULL;
	struct net_device *omci = NULL;
	struct net_device *oam = NULL;
	int rc;

	mutex_lock(&zx_pon_lock);
	if (zx_alive) {
		mutex_unlock(&zx_pon_lock);
		return;
	}
	zxpon_init(&zx_state);
	zx_wan = ndev;
	mutex_unlock(&zx_pon_lock);

	led_trigger_register_simple("zx279133-pon", &green);
	if (!green)
		dev_warn(&ndev->dev, "PON LED trigger unavailable\n");
	if (device_create_file(&ndev->dev, &dev_attr_pon_state))
		dev_warn(&ndev->dev, "pon_state sysfs not created\n");
	if (device_create_file(&ndev->dev, &dev_attr_pon_mode))
		dev_warn(&ndev->dev, "pon_mode sysfs not created\n");
	if (device_create_file(&ndev->dev, &dev_attr_pon_caps))
		dev_warn(&ndev->dev, "pon_caps sysfs not created\n");
	if (device_create_file(&ndev->dev, &dev_attr_pon_serdes))
		dev_warn(&ndev->dev, "pon_serdes sysfs not created\n");
	if (device_create_file(&ndev->dev, &dev_attr_pon_bosa))
		dev_warn(&ndev->dev, "pon_bosa sysfs not created\n");
	if (device_create_file(&ndev->dev, &dev_attr_omci_transport))
		dev_warn(&ndev->dev, "omci_transport sysfs not created\n");
	if (device_create_file(&ndev->dev, &dev_attr_oam_transport))
		dev_warn(&ndev->dev, "oam_transport sysfs not created\n");
	omci = alloc_netdev(0, "omci", NET_NAME_UNKNOWN, zxpon_omci_setup);
	if (omci) {
		omci->dev.parent = ndev->dev.parent;
		rc = register_netdev(omci);
		if (rc) {
			free_netdev(omci);
			omci = NULL;
			dev_warn(&ndev->dev, "omci netdev failed: %d\n", rc);
		}
	}
	oam = alloc_netdev(0, "oam", NET_NAME_UNKNOWN, zxpon_oam_setup);
	if (oam) {
		oam->dev.parent = ndev->dev.parent;
		eth_hw_addr_inherit(oam, ndev);
		rc = register_netdev(oam);
		if (rc) {
			free_netdev(oam);
			oam = NULL;
			dev_warn(&ndev->dev, "oam netdev failed: %d\n", rc);
		}
	}

	mutex_lock(&zx_pon_lock);
	zx_green = green;
	zx_omci = omci;
	zx_oam = oam;
	zx_alive = 1;
	mutex_unlock(&zx_pon_lock);

	if (!zx_family_ok) {
		rc = genl_register_family(&zxpon_family);
		if (!rc)
			zx_family_ok = 1;
		else
			dev_warn(&ndev->dev, "zxpon genl failed: %d\n", rc);
	}
	rc = register_netdevice_notifier(&zxpon_net_nb);
	if (rc)
		dev_warn(&ndev->dev, "pon notifier failed: %d\n", rc);
	else
		zx_nb_ok = 1;
	INIT_DELAYED_WORK(&zx_tick, zxpon_tick_work);
	mutex_lock(&zx_pon_lock);
	if (zx_alive)
		queue_delayed_work(system_dfl_wq, &zx_tick, msecs_to_jiffies(100));
	mutex_unlock(&zx_pon_lock);
	zxpon_apply_carrier();
}

void zx279133_pon_stop(void)
{
	struct net_device *wan;
	struct net_device *omci;
	struct net_device *oam;
	struct led_trigger *green;

	mutex_lock(&zx_pon_lock);
	if (!zx_alive) {
		mutex_unlock(&zx_pon_lock);
		return;
	}
	zx_alive = 0;
	wan = zx_wan;
	zx_wan = NULL;
	omci = zx_omci;
	zx_omci = NULL;
	oam = zx_oam;
	zx_oam = NULL;
	green = zx_green;
	zx_green = NULL;
	mutex_unlock(&zx_pon_lock);

	cancel_delayed_work_sync(&zx_tick);
	if (zx_family_ok) {
		genl_unregister_family(&zxpon_family);
		zx_family_ok = 0;
	}
	if (zx_nb_ok) {
		unregister_netdevice_notifier(&zxpon_net_nb);
		zx_nb_ok = 0;
	}
	if (wan) {
		device_remove_file(&wan->dev, &dev_attr_pon_state);
		device_remove_file(&wan->dev, &dev_attr_pon_mode);
		device_remove_file(&wan->dev, &dev_attr_pon_caps);
		device_remove_file(&wan->dev, &dev_attr_pon_serdes);
		device_remove_file(&wan->dev, &dev_attr_pon_bosa);
		device_remove_file(&wan->dev, &dev_attr_omci_transport);
		device_remove_file(&wan->dev, &dev_attr_oam_transport);
	}
	if (omci)
		unregister_netdev(omci);
	if (oam)
		unregister_netdev(oam);
	if (green)
		led_trigger_unregister_simple(green);
}
