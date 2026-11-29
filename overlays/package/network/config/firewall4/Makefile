# OpenWrt firewall4 3722eadc (ISC). Kernel nft components are BUILT IN on this
# external-kernel target, not represented by nonexistent kmod packages.
# scripts/configure-sk-d840n.sh selects and verifies the required kernel features.
include $(TOPDIR)/rules.mk

PKG_NAME:=firewall4
PKG_RELEASE:=1
PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://git.openwrt.org/project/firewall4.git
PKG_SOURCE_DATE:=2026-11-08
PKG_SOURCE_VERSION:=3722eadc088c3ab81389596ca9796112b436583a
PKG_MIRROR_HASH:=a95c6cfe419c7d4e22bda5608aa6e46c67dadc9c7096879702d614cc498759d0
PKG_MAINTAINER:=Jo-Philipp Wich <jo@mein.io>
PKG_LICENSE:=ISC
# The final-image rule/RPC tests need the recipe's native interpreter as well
# as the target runtime. Selecting +ucode alone builds only the target binary.
PKG_BUILD_DEPENDS:=ucode/host
# Do not silently inherit a changing patch directory from the base checkout.
# Keep the base tree's macvlan/multicast/per-device fixes. Fullcone and its
# implicit offload defaults are not part of this hardware-unverified port.
PATCH_DIR:=./sk-patches

include $(INCLUDE_DIR)/package.mk
define Package/firewall4
  SECTION:=net
  CATEGORY:=Base system
  TITLE:=OpenWrt 4th gen firewall (ZX279133 built-in nft backend)
  DEPENDS:=+nftables +ucode +ucode-mod-fs +ucode-mod-ubus +ucode-mod-uci
  EXTRA_DEPENDS:=ucode (>=2022.03.22)
  PROVIDES:=uci-firewall
endef
define Package/firewall4/conffiles
/etc/config/firewall
/etc/nftables.d/
endef
define Package/firewall4/install
	$(CP) -a $(PKG_BUILD_DIR)/root/* $(1)/
endef
define Build/Compile
endef
$(eval $(call BuildPackage,firewall4))
