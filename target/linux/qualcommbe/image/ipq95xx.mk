DTS_DIR := $(DTS_DIR)/qcom

define Device/8devices_kiwi-dvk
	$(call Device/FitImage)
	$(call Device/EmmcImage)
	DEVICE_VENDOR := 8devices
	DEVICE_MODEL := Kiwi-DVK
	DEVICE_DTS_CONFIG := config@8dev-kiwi
	SOC := ipq9570
	DEVICE_PACKAGES := ipq-wifi-8devices_kiwi kmod-sfp \
		kmod-phy-maxlinear kmod-phy-realtek rtl826x-firmware
	IMAGE/factory.bin := qsdk-ipq-factory-nor
endef
TARGET_DEVICES += 8devices_kiwi-dvk

define Device/arista_c-460
	$(call Device/FitImage)
	$(call Device/EmmcImage)
	DEVICE_VENDOR := Arista
	DEVICE_MODEL := C-460
	SOC := ipq9570
	DEVICE_PACKAGES := airscan luci-app-airscan arista-gnss arista-platform ipq-wifi-arista_c-460 \
		kmod-ath11k-pci kmod-gpio-pca953x kmod-phy-realtek kmod-rtc-pcf85363 \
		kmod-tpm-tis-spi kmod-usb-storage rtl826x-firmware bluetooth-uart \
		ath11k-firmware-qcn9074-ddwrt arista-led
endef
TARGET_DEVICES += arista_c-460

define Device/askey_sbe1v1k
	$(call Device/FitImage)
	$(call Device/EmmcImage)
	DEVICE_VENDOR := Askey
	DEVICE_MODEL := SBE1V1K
	DEVICE_ALT0_VENDOR := Askey
	DEVICE_ALT0_MODEL := RTQ7300T
	DEVICE_ALT1_VENDOR := Spectrum
	DEVICE_ALT1_MODEL := SBE1V1K
	DEVICE_ALT2_VENDOR := Askey
	DEVICE_ALT2_MODEL := EBE1V1K
	DEVICE_ALT3_VENDOR := Spectrum
	DEVICE_ALT3_MODEL := EBE1V1K
	DEVICE_DTS_CONFIG := config@rtq7300t-rev0
	KERNEL_LOADADDR := 0x42200000
	SOC := ipq9570
	DEVICE_PACKAGES := ipq-wifi-askey_sbe1v1k \
		kmod-hwmon-pwmfan kmod-leds-pwm kmod-phy-realtek rtl826x-firmware
endef
TARGET_DEVICES += askey_sbe1v1k

define Device/jiorouter_ax6000-jidu6j11-common
	$(call Device/FitImage)
	$(call Device/UbiFit)
	DEVICE_VENDOR := JioRouter
	DEVICE_MODEL := AX6000
	SOC := ipq9554
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	DEVICE_PACKAGES := kmod-ath11k-ahb kmod-ath11k-pci \
		ath11k-firmware-ipq9574 ath11k-firmware-qcn9074
endef

define Device/jiorouter_ax6000-jidu6111
	$(call Device/jiorouter_ax6000-jidu6j11-common)
	DEVICE_VARIANT := JIDU6111
	DEVICE_DTS := ipq9554-jiorouter-ax6000-jidu6111
	DEVICE_PACKAGES += ipq-wifi-jiorouter_ax6000-jidu6111
endef
TARGET_DEVICES += jiorouter_ax6000-jidu6111

define Device/jiorouter_ax6000-jidu6411
	$(call Device/jiorouter_ax6000-jidu6j11-common)
	DEVICE_VARIANT := JIDU6411
	DEVICE_DTS := ipq9554-jiorouter-ax6000-jidu6411
	DEVICE_PACKAGES += ipq-wifi-jiorouter_ax6000-jidu6411
endef
TARGET_DEVICES += jiorouter_ax6000-jidu6411

define Device/jiorouter_ax6000-jidu6611
	$(call Device/jiorouter_ax6000-jidu6j11-common)
	DEVICE_VARIANT := JIDU6611
	DEVICE_DTS := ipq9554-jiorouter-ax6000-jidu6611
	DEVICE_PACKAGES += ipq-wifi-jiorouter_ax6000-jidu6611
endef
TARGET_DEVICES += jiorouter_ax6000-jidu6611

define Device/jiorouter_ax6000-jidu6711
	$(call Device/jiorouter_ax6000-jidu6j11-common)
	DEVICE_VARIANT := JIDU6711
	DEVICE_DTS := ipq9554-jiorouter-ax6000-jidu6711
	DEVICE_PACKAGES += ipq-wifi-jiorouter_ax6000-jidu6711
endef
TARGET_DEVICES += jiorouter_ax6000-jidu6711

define Device/jiorouter_ax6000-jidu6811
	$(call Device/jiorouter_ax6000-jidu6j11-common)
	DEVICE_VARIANT := JIDU6811
	DEVICE_DTS := ipq9554-jiorouter-ax6000-jidu6811
	DEVICE_PACKAGES += ipq-wifi-jiorouter_ax6000-jidu6811
endef
TARGET_DEVICES += jiorouter_ax6000-jidu6811

define Device/jiorouter_ax6000-jidu6911
	$(call Device/jiorouter_ax6000-jidu6j11-common)
	DEVICE_VARIANT := JIDU6911
	DEVICE_DTS := ipq9554-jiorouter-ax6000-jidu6911
	DEVICE_PACKAGES += ipq-wifi-jiorouter_ax6000-jidu6911
endef
TARGET_DEVICES += jiorouter_ax6000-jidu6911

define Device/linksys_ln6001
	$(call Device/FitImage)
	DEVICE_VENDOR := Linksys
	DEVICE_MODEL := LN6001
	DEVICE_DTS := ipq9554-linksys-ln6001
	SOC := ipq9554
	DEVICE_PACKAGES += -kmod-ath12k bluetooth-uart kmod-leds-pwm
	IMAGE/sysupgrade.bin/squashfs := append-rootfs | pad-to 64k | \
		check-size 128m | sysupgrade-tar rootfs=$$$$@ | append-metadata
endef
TARGET_DEVICES += linksys_ln6001

define Device/qcom_rdp433
	$(call Device/FitImageLzma)
	DEVICE_VENDOR := Qualcomm Technologies, Inc.
	DEVICE_MODEL := RDP433
	DEVICE_VARIANT := AP-AL02-C4
	BOARD_NAME := ap-al02.1-c4
	DEVICE_DTS_CONFIG := config@rdp433
	DEVICE_DTS_DIR := $(DTS_DIR)
	SOC := ipq9574
	KERNEL_INSTALL := 1
	KERNEL_SIZE := 6096k
	IMAGE_SIZE := 25344k
	IMAGE/sysupgrade.bin := append-kernel | pad-to 64k | append-rootfs | pad-rootfs | check-size | append-metadata
endef
TARGET_DEVICES += qcom_rdp433

define Device/nokia_beacon-10
	$(call Device/FitImage)
	$(call Device/EmmcImage)
	DEVICE_VENDOR := Nokia
	DEVICE_MODEL := Beacon 10
	DEVICE_DTS_CONFIG := config@al02-c2
	KERNEL_SIZE := 10240k
	SOC := ipq9574
	SUPPORTED_DEVICES += nokia,beacon-10
	DEVICE_PACKAGES := -kmod-ath12k -ath12k-firmware-qcn9274-ddwrt \
		kmod-ath11k-ahb kmod-ath11k-pci ath11k-firmware-qcn9074-ddwrt \
		ipq-wifi-nokia_beacon-10 kmod-phy-realtek rtl826x-firmware
	IMAGE/factory.bin := append-kernel | pad-to $$(KERNEL_SIZE) | append-rootfs | append-metadata
endef
TARGET_DEVICES += nokia_beacon-10

define Device/xiaomi_be7000-common
	$(call Device/FitImage)
	$(call Device/UbiFit)
	DEVICE_VENDOR := Xiaomi
	DEVICE_DTS_CONFIG := config@al02-c6
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	DEVICE_PACKAGES := kmod-ath11k-ahb kmod-usb-storage
endef

define Device/xiaomi_be7000
	$(call Device/xiaomi_be7000-common)
	DEVICE_MODEL := BE7000
	SOC := ipq9554
	DEVICE_PACKAGES += ipq-wifi-xiaomi_be7000 \
		luci-app-xiaomi-controller luci-i18n-xiaomi-controller-zh-cn
	SUPPORTED_DEVICES += xiaomi,be7000
endef
TARGET_DEVICES += xiaomi_be7000

define Device/xiaomi_be7000-es
	$(call Device/xiaomi_be7000-common)
	DEVICE_MODEL := BE7000 ES
	SOC := ipq9574
	DEVICE_PACKAGES += ipq-wifi-xiaomi_be7000-es
	SUPPORTED_DEVICES += xiaomi,be7000-es
endef
TARGET_DEVICES += xiaomi_be7000-es

define Device/xiaomi_be10000-common
	$(call Device/FitImage)
	$(call Device/UbiFit)
	DEVICE_VENDOR := Xiaomi
	DEVICE_DTS_CONFIG := config@al02-c4
	BLOCKSIZE := 128k
	PAGESIZE := 2048
	DEVICE_PACKAGES := kmod-sfp kmod-usb-storage
endef

define Device/xiaomi_be10000
	$(call Device/xiaomi_be10000-common)
	DEVICE_MODEL := BE10000
	SOC := ipq9570
	DEVICE_PACKAGES += ipq-wifi-xiaomi_be10000 \
		luci-app-xiaomi-controller luci-i18n-xiaomi-controller-zh-cn
endef
TARGET_DEVICES += xiaomi_be10000

define Device/xiaomi_be10000-es
	$(call Device/xiaomi_be10000-common)
	DEVICE_MODEL := BE10000 ES
	SOC := ipq9574
	DEVICE_PACKAGES += ipq-wifi-xiaomi_be10000-es
endef
TARGET_DEVICES += xiaomi_be10000-es
