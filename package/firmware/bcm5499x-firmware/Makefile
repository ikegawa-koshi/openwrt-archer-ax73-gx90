# SPDX-License-Identifier: GPL-2.0-only
#
# Firmware of the BCM54991E, a 2.5G PHY without a flash. It is proprietary and
# not in this repository, tplink-bca/scripts/extract-firmware.py takes it out of
# a vendor's download.

include $(TOPDIR)/rules.mk

PKG_NAME:=bcm5499x-firmware
PKG_VERSION:=2.3.3
PKG_RELEASE:=1
PKG_FLAGS:=nonshared
PKG_MAINTAINER:=mlody1212 <kudzo51@gmail.com>

include $(INCLUDE_DIR)/package.mk

define Package/bcm5499x-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Broadcom BCM54991E 2.5G PHY firmware
  DEPENDS:=@TARGET_bcmbca
endef

define Package/bcm5499x-firmware/description
  Firmware of the revision B0 of the Broadcom BCM54991E, which the driver sends
  to the PHY each time the interface starts.
endef

define Build/Prepare
	[ -f ./files/bcm5499x-b0.bin ] || { \
		echo "bcm5499x-b0.bin is missing, see tplink-bca/FIRMWARE.md" >&2; exit 1; }
endef

define Build/Compile
endef

define Package/bcm5499x-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware
	$(INSTALL_DATA) ./files/bcm5499x-b0.bin $(1)/lib/firmware/
endef

$(eval $(call BuildPackage,bcm5499x-firmware))
