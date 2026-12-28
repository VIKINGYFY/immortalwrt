# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2020 Lean <coolsnowwolf@gmail.com>
# Copyright (C) 2021-2023 ImmortalWrt.org

include $(TOPDIR)/rules.mk

PKG_NAME:=autocore
PKG_FLAGS:=nonshared
PKG_VERSION:=20261224
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

PKG_CONFIG_DEPENDS:= \
	CONFIG_TARGET_bcm27xx \
	CONFIG_TARGET_bcm53xx \
	CONFIG_TARGET_x86

include $(INCLUDE_DIR)/package.mk

define Package/autocore
	TITLE:=CPU and temperature status with x86 network tuning
	DEPENDS:=@(aarch64||arm||i386||i686||x86_64) \
		+TARGET_bcm27xx:bcm27xx-utils \
		+TARGET_bcm53xx:nvram \
		+TARGET_x86:ethtool
endef

define Build/Compile
endef

ifeq ($(CONFIG_TARGET_x86),y)
define Install/x86
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/autocore $(1)/etc/init.d/
endef
endif

define Package/autocore/install
	$(call Install/x86,$(1))
	$(INSTALL_DIR) $(1)/sbin
	$(INSTALL_BIN) ./files/cpuinfo $(1)/sbin/
	$(INSTALL_BIN) ./files/tempinfo $(1)/sbin/

	$(INSTALL_DIR) $(1)/usr/share/rpcd/acl.d
	$(INSTALL_DATA) ./files/luci-mod-status-autocore.json $(1)/usr/share/rpcd/acl.d/
endef

$(eval $(call BuildPackage,autocore))
