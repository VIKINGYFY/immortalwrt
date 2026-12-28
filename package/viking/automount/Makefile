# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2010-2011 OpenWrt.org

include $(TOPDIR)/rules.mk

PKG_NAME:=automount
PKG_FLAGS:=nonshared
PKG_VERSION:=20261220
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

PKG_CONFIG_DEPENDS:= \
	CONFIG_TARGET_ramips \
	CONFIG_USB_SUPPORT

include $(INCLUDE_DIR)/package.mk

define Package/automount
  TITLE:=Automatic mounting with block-mount
  MAINTAINER:=Lean
  DEPENDS:= \
    +block-mount \
    +e2fsprogs \
    +USB_SUPPORT:kmod-usb-storage \
    +USB_SUPPORT:kmod-usb-storage-extras \
    +(!TARGET_ramips&&USB_SUPPORT):kmod-usb-storage-uas \
    +kmod-fs-ext4 \
    +kmod-fs-exfat \
    +kmod-fs-ntfs \
    +kmod-fs-vfat
  PKGARCH:=all
endef

define Package/ntfs3-mount
  SECTION:=utils
  CATEGORY:=Utilities
  SUBMENU:=Filesystem
  TITLE:=NTFS mount script for Paragon NTFS3 driver
  DEPENDS:=+kmod-fs-ntfs3
  VARIANT:=ntfs3-mount
  PKGARCH:=all
endef

define Build/Compile
endef

define Package/automount/install
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_CONF) ./files/09-anonmount $(1)/etc/uci-defaults/
endef

define Package/ntfs3-mount/install
	$(INSTALL_DIR) $(1)/sbin
	$(INSTALL_BIN) ./files/mount.ntfs $(1)/sbin
endef

$(eval $(call BuildPackage,automount))
$(eval $(call BuildPackage,ntfs3-mount))
