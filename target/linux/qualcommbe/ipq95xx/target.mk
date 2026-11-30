SUBTARGET:=ipq95xx
BOARDNAME:=Qualcomm Atheros IPQ95xx
DEFAULT_PACKAGES += ath11k-firmware-ipq9574-ddwrt ath12k-firmware-qcn9274-ddwrt

define Target/Description
	Build firmware images for Qualcomm Atheros IPQ95XX based boards.
endef
