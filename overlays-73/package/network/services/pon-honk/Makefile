# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=pon-honk
PKG_VERSION:=0.1.0_beta7
PKG_RELEASE:=2
PKG_LICENSE:=GPL-3.0-only
PKG_LICENSE_FILES:=LICENSE

# Official lean static build with the actual eBPF object, no bundled web UI.
HONK_TAG:=v0.1.0-beta.7
PKG_SOURCE:=honk-core-$(HONK_TAG)-aarch64-unknown-linux-musl-stock-native-api.tar.gz
PKG_SOURCE_URL:=https://github.com/daeuniverse/honk/releases/download/$(HONK_TAG)
PKG_HASH:=ca14eb70689aa14c2928e1d7b73454b35005bc2f9581695e2062e3f0c4b5b4ef
HONK_CORE_HASH:=1a0ba0c5c9711e7c2f559a258795bedb001720c66c2ab98692e9850b726f7935

include $(INCLUDE_DIR)/package.mk

# The release ELF is already stripped. Keep it byte-identical for offline audit.
RSTRIP:=:

define Package/pon-honk
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Honk core for SK-D840N (experimental, manual only)
  URL:=https://github.com/daeuniverse/honk
  DEPENDS:=@TARGET_zte_zx279133 @aarch64 +ca-bundle
  CONFLICTS:=honk
  DEFAULT:=n
  # Explicit =y overrides do not emit a negative override when unselected.
  KCONFIG:=CONFIG_BPF=y CONFIG_BPF_SYSCALL=y CONFIG_BPF_JIT=y \
	CONFIG_CGROUPS=y CONFIG_CGROUP_BPF=y CONFIG_NAMESPACES=y CONFIG_NET_NS=y \
	CONFIG_NETFILTER_NETLINK_QUEUE=y CONFIG_NFT_QUEUE=y
endef

define Package/pon-honk/description
  AArch64 musl stock/native-api. No service, firewall edits, or automount.
  Requires TCX, cgroup v2, bpffs and matching raw BTF. Run honk-preflight
  before any manual configuration. This does not enable NPU offload.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	echo "$(PKG_HASH)  $(DL_DIR)/$(PKG_SOURCE)" | sha256sum -c -
	tar -xzf "$(DL_DIR)/$(PKG_SOURCE)" --strip-components=1 -C "$(PKG_BUILD_DIR)"
endef

define Build/Configure
endef

define Build/Compile
	echo "$(HONK_CORE_HASH)  $(PKG_BUILD_DIR)/honk-core" | sha256sum -c -
endef

define Package/pon-honk/install
	$(INSTALL_DIR) $(1)/usr/bin $(1)/usr/sbin $(1)/usr/share/licenses/pon-honk
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/honk-core $(1)/usr/bin/honk-core
	$(INSTALL_BIN) ./files/honk-preflight $(1)/usr/sbin/honk-preflight
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/LICENSE $(1)/usr/share/licenses/pon-honk/LICENSE
endef

$(eval $(call BuildPackage,pon-honk))
