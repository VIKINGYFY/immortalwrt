include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-poe-controller
PKG_VERSION:=20261208
PKG_RELEASE:=2
PKG_PO_VERSION:=$(PKG_VERSION)-r$(PKG_RELEASE)
PKG_LICENSE:=GPL-2.0-only

LUCI_TITLE:=LuCI PoE controller
LUCI_DEPENDS:=+poe-controller +luci-base +rpcd-mod-file
LUCI_DESCRIPTION:=LuCI interface for the PoE controller service.

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
