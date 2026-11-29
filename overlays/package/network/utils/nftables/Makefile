# SPDX-License-Identifier: GPL-2.0-only
#
# The feed's own nftables package, with one dependency changed: the
# +kmod-nft-core dependency is gone.
#
# Why: the kernel this image boots is built with nf_tables *in* (the symbols
# are pinned =y by scripts/configure-sk-d840n.sh), so there is no
# nf_tables.ko for a kmod package to ship - and this feed has no netfilter
# kmod packages at all: package/kernel/modules/nf_tables.ko, nft_masq.ko,
# nf_nat.ko and nf_conntrack.ko are all 404 in this branch. A package that
# depends on a kmod that does not exist cannot be selected at all, so the
# feed's nftables package is unusable as it stands and the NAT the plan asks
# for would have neither a kernel half nor a userspace half.
#
# Upgrade nftables to 1.1.7 (paired with overlays/package/libs/libnftnl 1.3.2)
# and isolate PATCH_DIR so the base tree's 1.1.6/fullcone patches are not applied.
# Enable libnftables JSON and jansson for firewall4; the concrete package also
# provides nftables-json.
include $(TOPDIR)/rules.mk

PKG_NAME:=nftables
PKG_VERSION:=1.1.7
PKG_RELEASE:=1

PKG_SOURCE:=$(PKG_NAME)-$(PKG_VERSION).tar.xz
PKG_SOURCE_URL:=https://netfilter.org/projects/$(PKG_NAME)/files
PKG_HASH:=a6fbf060d8d4fff001517a2b94f356bb4366bfbf0ba366366f9d27cc38caa58f

PKG_MAINTAINER:=
PKG_LICENSE:=GPL-2.0
PKG_LICENSE_FILES:=COPYING

PATCH_DIR:=./sk-patches
PKG_INSTALL:=1

PKG_BUILD_FLAGS:=lto

include $(INCLUDE_DIR)/package.mk

DISABLE_NLS:=

CONFIGURE_ARGS += \
        --disable-debug \
        --disable-man-doc \
        --with-mini-gmp \
        --without-cli \
        --disable-python \
        --with-json

define Package/nftables
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Firewall
  TITLE:=nftables userspace utility
  DEPENDS:=+libnftnl +jansson
  PROVIDES:=nftables-json
  URL:=http://netfilter.org/projects/nftables/
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/lib $(1)/usr/include
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/*.so* $(1)/usr/lib/
	$(CP) $(PKG_INSTALL_DIR)/usr/include/nftables $(1)/usr/include/
	$(INSTALL_DIR) $(1)/usr/lib/pkgconfig
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/pkgconfig/libnftables.pc \
		$(1)/usr/lib/pkgconfig/
endef

define Package/nftables/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(CP) $(PKG_INSTALL_DIR)/usr/sbin/nft $(1)/usr/sbin/
	$(INSTALL_DIR) $(1)/usr/lib
	$(CP) $(PKG_INSTALL_DIR)/usr/lib/*.so* $(1)/usr/lib/
endef

$(eval $(call BuildPackage,nftables))
