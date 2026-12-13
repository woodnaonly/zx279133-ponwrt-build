# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=pon-honk-flash
PKG_VERSION:=0.1.0_beta7
PKG_RELEASE:=1
PKG_LICENSE:=GPL-3.0-only
PKG_LICENSE_FILES:=LICENSE

# Official lean static build (stock-native-api) paired with pinned external
# doona web UI and an out-of-kernel raw BTF file staged during flash builds.
HONK_TAG:=v0.1.0-beta.7
PKG_SOURCE:=honk-core-$(HONK_TAG)-aarch64-unknown-linux-musl-stock-native-api.tar.gz
PKG_SOURCE_URL:=https://github.com/daeuniverse/honk/releases/download/$(HONK_TAG)
PKG_HASH:=ca14eb70689aa14c2928e1d7b73454b35005bc2f9581695e2062e3f0c4b5b4ef
HONK_CORE_HASH:=1a0ba0c5c9711e7c2f559a258795bedb001720c66c2ab98692e9850b726f7935

DOONA_VERSION:=0.1.0-rc.7
DOONA_SOURCE:=doona-$(DOONA_VERSION).tar.gz
DOONA_HASH:=5e59bef470c70b1cdd304b211ff1e127f8216ea45993cf4ec21d3b7f6ef630e3

include $(INCLUDE_DIR)/package.mk

# Keep the upstream release ELF byte-identical for offline hash auditing.
RSTRIP:=:

define Download/doona
  URL:=https://github.com/Zakkaus/doona/releases/download/v$(DOONA_VERSION)
  FILE:=$(DOONA_SOURCE)
  HASH:=$(DOONA_HASH)
endef
$(eval $(call Download,doona))

define Package/pon-honk-flash
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Honk core + doona Web UI + LuCI manager for SK-D840N flash builds
  URL:=https://github.com/daeuniverse/honk
  DEPENDS:=@TARGET_zte_zx279133 @aarch64 +ca-bundle +rpcd-mod-ucode +ucode-mod-fs
  CONFLICTS:=honk pon-honk
  DEFAULT:=n
endef

define Package/pon-honk-flash/description
  AArch64 musl stock/native-api honk-core with pinned doona web UI, LuCI
  management page (Services -> Honk) and disabled-by-default procd init
  script. Uses external raw BTF at /usr/lib/debug/boot/vmlinux so the 8 MiB
  flash kernel stays compact. Does not enable NPU offload.
endef

define Package/pon-honk-flash/conffiles
/etc/honk/config.dae
endef

define Package/pon-honk-flash/postinst
#!/bin/sh
# Keep honk disabled by default until the operator configures nodes/rules.
rm -f "$${IPKG_INSTROOT}/etc/rc.d/"*honk*
exit 0
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/honk $(PKG_BUILD_DIR)/doona
	echo "$(PKG_HASH)  $(DL_DIR)/$(PKG_SOURCE)" | sha256sum -c -
	echo "$(DOONA_HASH)  $(DL_DIR)/$(DOONA_SOURCE)" | sha256sum -c -
	tar -xzf "$(DL_DIR)/$(PKG_SOURCE)" --strip-components=1 -C "$(PKG_BUILD_DIR)/honk"
	tar -xzf "$(DL_DIR)/$(DOONA_SOURCE)" -C "$(PKG_BUILD_DIR)/doona"
endef

define Build/Configure
endef

define Build/Compile
	echo "$(HONK_CORE_HASH)  $(PKG_BUILD_DIR)/honk/honk-core" | sha256sum -c -
	test -f "$(PKG_BUILD_DIR)/doona/index.html"
endef

define Package/pon-honk-flash/install
	$(INSTALL_DIR) \
		$(1)/usr/bin \
		$(1)/usr/sbin \
		$(1)/usr/share/licenses/pon-honk \
		$(1)/usr/share/doona \
		$(1)/etc/init.d \
		$(1)/etc/honk \
		$(1)/lib/upgrade/keep.d \
		$(1)/usr/share/luci/menu.d \
		$(1)/usr/share/rpcd/acl.d \
		$(1)/usr/share/rpcd/ucode \
		$(1)/www/luci-static/resources/view/honk
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/honk/honk-core $(1)/usr/bin/honk-core
	$(INSTALL_BIN) ../pon-honk/files/honk-preflight $(1)/usr/sbin/honk-preflight
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/honk/LICENSE $(1)/usr/share/licenses/pon-honk/LICENSE
	cp -a $(PKG_BUILD_DIR)/doona/. $(1)/usr/share/doona/
	chmod -R a+rX $(1)/usr/share/doona
	$(INSTALL_BIN) ./files/etc/init.d/honk $(1)/etc/init.d/honk
	$(INSTALL_DATA) -m0600 ./files/etc/honk/config.dae $(1)/etc/honk/config.dae
	printf '/etc/honk/\n' > $(1)/lib/upgrade/keep.d/pon-honk-flash
	chmod 0644 $(1)/lib/upgrade/keep.d/pon-honk-flash
	$(INSTALL_DATA) ./files/usr/share/luci/menu.d/luci-app-honk.json $(1)/usr/share/luci/menu.d/luci-app-honk.json
	$(INSTALL_DATA) ./files/usr/share/rpcd/acl.d/luci-app-honk.json $(1)/usr/share/rpcd/acl.d/luci-app-honk.json
	$(INSTALL_BIN) ./files/usr/share/rpcd/ucode/luci.honk $(1)/usr/share/rpcd/ucode/luci.honk
	$(INSTALL_DATA) ./files/www/luci-static/resources/view/honk/index.js $(1)/www/luci-static/resources/view/honk/index.js
	chmod 0644 $(1)/www/luci-static/resources/view/honk/index.js
endef

$(eval $(call BuildPackage,pon-honk-flash))
