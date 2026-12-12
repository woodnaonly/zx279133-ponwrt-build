# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=pon-honk-tun
PKG_VERSION:=1
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/pon-honk-tun
  SECTION:=net
  CATEGORY:=Network
  TITLE:=SK-D840N isolated UDP/443 TUN experiment for Honk
  DEPENDS:=@TARGET_zte_zx279133 @aarch64 +pon-honk +nftables
  DEFAULT:=n
endef

define Package/pon-honk-tun/description
  Manual single-flow TUN bridge for a 7.3 RAM lab, never a startup service.
  No traffic selector, automatic routing, DNS rewrite or kernel activation.
endef

define Build/Prepare
	$(INSTALL_DIR) $(PKG_BUILD_DIR)
	$(CP) ./src/. $(PKG_BUILD_DIR)/
endef

define Build/Configure
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CPPFLAGS) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra \
		-o $(PKG_BUILD_DIR)/sk-honk-tun $(PKG_BUILD_DIR)/sk-honk-tun.c $(TARGET_LDFLAGS)
endef

define Package/pon-honk-tun/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/sk-honk-tun $(1)/usr/sbin/sk-honk-tun
endef

$(eval $(call BuildPackage,pon-honk-tun))
