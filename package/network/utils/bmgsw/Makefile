include $(TOPDIR)/rules.mk

PKG_NAME:=bmgsw
PKG_VERSION:=1.1.0
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/BeeconMini/beeconmini_apps.git
PKG_SOURCE_VERSION:=d7245b38c96ffeba8ef165a36500ebddacea2bcf
PKG_SOURCE:=$(PKG_NAME)-$(PKG_SOURCE_VERSION).tar.zst
PKG_MIRROR_HASH:=36c4c120993766e5683eed4e702c2cbd0bf2ef74c42f7ebbac4e6bbb45997d1c

PKG_LICENSE:=Proprietary

# BeeconMini ships a prebuilt ELF without section headers.
RSTRIP:=:

include $(INCLUDE_DIR)/package.mk

define Package/bmgsw
  SECTION:=net
  CATEGORY:=Network
  TITLE:=BeeconMini switch manager
  URL:=https://github.com/BeeconMini/beeconmini_apps
  DEPENDS:=@TARGET_mediatek_filogic +libgcc +kmod-mdio-netlink +kmod-i2c-gpio
endef

define Build/Compile
endef

define Package/bmgsw/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/bmgsw/src/bmgsw $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/bmgsw/files/bmgsw.init $(1)/etc/init.d/bmgsw
endef

$(eval $(call BuildPackage,bmgsw))
