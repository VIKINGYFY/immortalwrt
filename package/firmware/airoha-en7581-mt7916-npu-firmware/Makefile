include $(TOPDIR)/rules.mk

PKG_NAME:=airoha-en7581-mt7916-npu-firmware
PKG_VERSION:=2026.12.19
PKG_RELEASE:=5

PKG_CONFIG_DEPENDS:=CONFIG_AIROHA_MT7916_TDMA_LENGTH_GUARD
PKG_CONFIG_DEPENDS+=CONFIG_AIROHA_MT7916_PIPELINE_ORDER
PKG_CONFIG_DEPENDS+=CONFIG_AIROHA_MT7916_TDMA_ENQUEUE_LOCK

include $(INCLUDE_DIR)/package.mk

define Package/airoha-en7581-mt7916-npu-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Airoha EN7581 MT7916 NPU firmware
  DEPENDS:=@TARGET_airoha_an7581
endef

define Package/airoha-en7581-mt7916-npu-firmware/description
  Vendor 98K Airoha EN7581 NPU RV32 firmware (npu_rv32.bin + npu_data.bin)
  for MT7916 WiFi RX hardware offload.
endef

define Package/airoha-en7581-mt7916-npu-firmware/config
	config AIROHA_MT7916_TDMA_LENGTH_GUARD
		bool "Reject invalid MT7916 NPU TDMA packet lengths"
		depends on PACKAGE_airoha-en7581-mt7916-npu-firmware
		default y
		help
		  Drop packets whose RX length is at most the parsed header length
		  plus two bytes, before the vendor NPU can submit a wrapped TDMA
		  length. The original firmware files remain unchanged.
	config AIROHA_MT7916_PIPELINE_ORDER
		bool "Order the MT7916 NPU dual-core RX handoff"
		depends on AIROHA_MT7916_TDMA_LENGTH_GUARD
		default y
		help
		  Publish the packet length before the ready buffer ID, and finish
		  reading a slot before releasing it to the producer. Add RV32 fences
		  around these ownership transfers. Requires the TDMA length guard.
	config AIROHA_MT7916_TDMA_ENQUEUE_LOCK
		bool "Serialize MT7916 NPU TDMA enqueue"
		depends on AIROHA_MT7916_PIPELINE_ORDER
		default y
		help
		  Serialize shared TDMA ring producers with firmware hardware lock 10.
		  Fence lock acquisition, descriptor publication and the TDMA doorbell.
		  Reject invalid buffer IDs and descriptor lengths. The trampoline
		  occupies reserved instruction memory above the per-core stacks.
endef

NPU_URL:=https://raw.githubusercontent.com/pbs05/ponwrt/22ef18f93797d21144bf9d47aac69e314372ee30/package/firmware/airoha-en7581-mt7916-npu-firmware/files

define Download/rv32
  URL:=$(NPU_URL)
  URL_FILE:=en7581_MT7916_npu_rv32.bin
  FILE:=$(PKG_NAME)-$(PKG_VERSION)-rv32.bin
  HASH:=d74aa2f81214fda24725529a6000bb05c22c2da6f40dfd63f0c20ef067db08af
endef
$(eval $(call Download,rv32))

define Download/data
  URL:=$(NPU_URL)
  URL_FILE:=en7581_MT7916_npu_data.bin
  FILE:=$(PKG_NAME)-$(PKG_VERSION)-data.bin
  HASH:=11013d492120f406586413bad2689305f2713da2f0ebdde21feaf03fc93b0e3a
endef
$(eval $(call Download,data))

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
	$(if $(CONFIG_AIROHA_MT7916_TDMA_LENGTH_GUARD),$(STAGING_DIR_HOST)/bin/python3 \
		./tools/tdma_length_guard.py $(DL_DIR)/$(PKG_NAME)-$(PKG_VERSION)-rv32.bin \
		$(PKG_BUILD_DIR)/en7581_MT7916_npu_rv32.bin)
	$(if $(CONFIG_AIROHA_MT7916_PIPELINE_ORDER),$(STAGING_DIR_HOST)/bin/python3 \
		./tools/pipeline_order.py $(PKG_BUILD_DIR)/en7581_MT7916_npu_rv32.bin \
		$(PKG_BUILD_DIR)/en7581_MT7916_npu_rv32.bin)
	$(if $(CONFIG_AIROHA_MT7916_TDMA_ENQUEUE_LOCK),$(STAGING_DIR_HOST)/bin/python3 \
		./tools/tdma_enqueue_lock.py $(PKG_BUILD_DIR)/en7581_MT7916_npu_rv32.bin \
		$(PKG_BUILD_DIR)/en7581_MT7916_npu_rv32.bin)
endef

define Package/airoha-en7581-mt7916-npu-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/airoha
	$(INSTALL_DATA) $(if $(CONFIG_AIROHA_MT7916_TDMA_LENGTH_GUARD),$(PKG_BUILD_DIR)/en7581_MT7916_npu_rv32.bin,$(DL_DIR)/$(PKG_NAME)-$(PKG_VERSION)-rv32.bin) \
		$(1)/lib/firmware/airoha/en7581_MT7916_npu_rv32.bin
	$(INSTALL_DATA) $(DL_DIR)/$(PKG_NAME)-$(PKG_VERSION)-data.bin \
		$(1)/lib/firmware/airoha/en7581_MT7916_npu_data.bin
endef

$(eval $(call BuildPackage,airoha-en7581-mt7916-npu-firmware))
