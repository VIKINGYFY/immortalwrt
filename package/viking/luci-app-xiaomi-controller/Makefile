# SPDX-License-Identifier: GPL-2.0-or-later

include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-xiaomi-controller
PKG_VERSION:=20261224
PKG_RELEASE:=3
PKG_PO_VERSION:=$(PKG_VERSION)-r$(PKG_RELEASE)
PKG_LICENSE:=GPL-2.0-or-later
PKG_MAINTAINER:=ViKing <viking.yfy@qq.com>

LUCI_TITLE:=LuCI Xiaomi fan, RGB lighting and NFC control
LUCI_DEPENDS:=@TARGET_qualcommbe_ipq95xx +luci-base +rpcd-mod-file \
	+ucode +ucode-mod-fs +ucode-mod-uci +ucode-mod-uloop +ucode-mod-ubus \
	+kmod-hwmon-emc2305 +kmod-leds-pwm +i2c-tools +kmod-i2c-core
LUCI_PKGARCH:=all

define Package/$(PKG_NAME)/conffiles
/etc/config/xiaomi-controller
endef

# Use the current package's defaults even on an overlay with an older ROM.
define Build/Prepare/luci-app-xiaomi-controller
	$(INSTALL_DIR) $(PKG_BUILD_DIR)/root/usr/share/xiaomi-controller
	$(INSTALL_DATA) ./root/etc/config/xiaomi-controller $(PKG_BUILD_DIR)/root/usr/share/xiaomi-controller/defaults
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
