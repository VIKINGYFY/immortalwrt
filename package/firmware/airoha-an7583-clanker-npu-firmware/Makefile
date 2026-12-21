# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=airoha-an7583-clanker-npu-firmware
PKG_VERSION:=2026.12.02
PKG_RELEASE:=1
PKGARCH:=all

include $(INCLUDE_DIR)/package.mk

define Package/airoha-an7583-clanker-npu-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=ClankerNPU firmware for AN7583
  DEPENDS:=@TARGET_airoha_an7583
endef

# The RV32 code and local SRAM data share a firmware ABI.
NPU_URL:=https://raw.githubusercontent.com/Li-tian-suo/ponwrt/c1637672fecc036f7ae4e564dc8ac280b188e0d4/target/linux/airoha/base-files/lib/firmware/airoha

define Download/rv32
  URL:=$(NPU_URL)
  URL_FILE:=an7583_npu_rv32_clanker.bin
  FILE:=$(PKG_NAME)-$(PKG_VERSION)-rv32.bin
  HASH:=06cd743bab6d67460566bb25fd21b847cf6ef726098d0452c804724dc8ce5b78
endef
$(eval $(call Download,rv32))

define Download/data
  URL:=$(NPU_URL)
  URL_FILE:=an7583_npu_data_clanker.bin
  FILE:=$(PKG_NAME)-$(PKG_VERSION)-data.bin
  HASH:=b36601eae934fc1c83858929a5c26c0c5c21970d6a690a8ef7c8ca49571e42c3
endef
$(eval $(call Download,data))

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
endef

define Package/airoha-an7583-clanker-npu-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/airoha
	$(INSTALL_DATA) $(DL_DIR)/$(PKG_NAME)-$(PKG_VERSION)-rv32.bin \
		$(1)/lib/firmware/airoha/an7583_npu_rv32_clanker.bin
	$(INSTALL_DATA) $(DL_DIR)/$(PKG_NAME)-$(PKG_VERSION)-data.bin \
		$(1)/lib/firmware/airoha/an7583_npu_data_clanker.bin
endef

$(eval $(call BuildPackage,airoha-an7583-clanker-npu-firmware))
