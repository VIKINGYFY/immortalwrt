include $(TOPDIR)/rules.mk

PKG_NAME:=poe-controller
PKG_VERSION:=20261224
PKG_RELEASE:=4
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/poe-controller
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=PoE controller for TMI and Realtek PSEs
  DEPENDS:=+libuci +kmod-i2c-core
endef

define Package/poe-controller/conffiles
/etc/config/poe-controller
endef

define Build/Prepare
	$(call Build/Prepare/Default)
	$(CP) ./src/. $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(call Build/Compile/Default,compile)
endef

define Package/poe-controller/install
	$(CP) ./root/. $(1)/
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/poe-controller $(1)/usr/sbin/
	$(INSTALL_DIR) $(1)/usr/share/poe-controller/boards $(1)/lib/firmware/realtek
	$(INSTALL_DATA) ./root/etc/config/poe-controller $(1)/usr/share/poe-controller/defaults
	$(INSTALL_DATA) ./files/boards/* $(1)/usr/share/poe-controller/boards/
	$(INSTALL_DATA) ./files/firmware/* $(1)/lib/firmware/realtek/
endef

$(eval $(call BuildPackage,poe-controller))
