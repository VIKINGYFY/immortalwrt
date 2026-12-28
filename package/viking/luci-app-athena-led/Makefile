include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-athena-led
PKG_VERSION:=20261224
PKG_RELEASE:=2
PKG_PO_VERSION:=$(PKG_VERSION)-r$(PKG_RELEASE)

LUCI_TITLE:=LuCI Support for JDCloud Athena LED Screen Control
LUCI_DEPENDS:=+luci-base @aarch64
LUCI_PKGARCH:=

# The supplied Go executable is already stripped. Preserve its ELF sections.
RSTRIP:=:

define Package/$(PKG_NAME)/conffiles
/etc/config/athena_led
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
