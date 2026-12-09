include $(TOPDIR)/rules.mk

PKG_NAME:=zte-pon-tools
PKG_VERSION:=2.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=zx279133-ponwrt-build

include $(INCLUDE_DIR)/package.mk

define Package/zte-pon-tools
  SECTION:=net
  CATEGORY:=Network
  TITLE:=SK-D840N unified PON OMCI/OAM daemon and control CLI
  DEPENDS:=@TARGET_zte_zx279133
endef

define Package/zte-pon-tools/description
  Pure-C11 userspace PON protocol daemon (zte-pond) and control CLI (zte-ponctl)
  for ZX279133 SK-D840N. Drives /dev/zte-pon for ITU-T G.988 OMCI, IEEE 802.3ah
  and CTC 2.0/2.1/3.0 EPON OAM, BOSA optical DDM, and UCI/factory identity sync.
endef

define Package/zte-pon-tools/conffiles
/etc/pon/identity
endef

# Single-source build: prefer synced ./src (populated by CI overlay sync) and
# fall back to the authoritative tools/zte-pon-tools/src directory in the repo.
ZTE_PON_SRC_DIR:=$(if $(wildcard ./src/main.c),./src,$(TOPDIR)/../tools/zte-pon-tools/src)
ZTE_PON_UAPI_H:=$(firstword $(wildcard \
	./uapi/linux/zte_pon.h \
	$(TOPDIR)/../kernel-overlays-73/include/uapi/linux/zte_pon.h \
	$(if $(LINUX_DIR),$(LINUX_DIR)/include/uapi/linux/zte_pon.h) \
	$(if $(LINUX_DIR),$(LINUX_DIR)/user_headers/include/linux/zte_pon.h)))

ZTE_PON_INCLUDES:=-I$(PKG_BUILD_DIR)/uapi -I$(PKG_BUILD_DIR)/src
ZTE_PON_CFLAGS:=-std=c11 -D_GNU_SOURCE -Os -Wall -Wextra -Wshadow -Wformat=2 \
	-ffunction-sections -fdata-sections

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/src $(PKG_BUILD_DIR)/uapi/linux
	test -f "$(ZTE_PON_SRC_DIR)/main.c"
	$(CP) $(ZTE_PON_SRC_DIR)/*.c $(ZTE_PON_SRC_DIR)/*.h $(PKG_BUILD_DIR)/src/
	test -f "$(ZTE_PON_UAPI_H)"
	$(CP) "$(ZTE_PON_UAPI_H)" $(PKG_BUILD_DIR)/uapi/linux/zte_pon.h
endef

define Build/Compile
	$(TARGET_CC) $(ZTE_PON_INCLUDES) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) $(ZTE_PON_CFLAGS) \
		-o $(PKG_BUILD_DIR)/zte-pond \
		$(PKG_BUILD_DIR)/src/uci_cfg.c \
		$(PKG_BUILD_DIR)/src/omci_mib.c \
		$(PKG_BUILD_DIR)/src/omci_flow.c \
		$(PKG_BUILD_DIR)/src/epon_oam.c \
		$(PKG_BUILD_DIR)/src/main.c \
		$(TARGET_LDFLAGS) -Wl,--gc-sections -lm
	$(TARGET_CC) $(ZTE_PON_INCLUDES) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) $(ZTE_PON_CFLAGS) \
		-o $(PKG_BUILD_DIR)/zte-ponctl \
		$(PKG_BUILD_DIR)/src/uci_cfg.c \
		$(PKG_BUILD_DIR)/src/ponctl.c \
		$(TARGET_LDFLAGS) -Wl,--gc-sections -lm
endef

define Package/zte-pon-tools/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/pon $(1)/etc/init.d $(1)/lib/upgrade/keep.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-pond $(1)/usr/sbin/zte-pond
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-ponctl $(1)/usr/sbin/zte-ponctl
	$(INSTALL_DATA) -m0600 ./files/identity $(1)/etc/pon/identity
	$(INSTALL_BIN) ./files/zte-pond.init $(1)/etc/init.d/zte-pond
	$(INSTALL_DATA) ./files/zte-pon-tools.keep $(1)/lib/upgrade/keep.d/zte-pon-tools
endef

$(eval $(call BuildPackage,zte-pon-tools))
