# SPDX-License-Identifier: GPL-2.0-only
#
# Firmware and board data of the BCM43684. The files are proprietary and not in
# this repository, tplink-bca/scripts/extract-firmware.py takes them out of the
# vendors' downloads.

include $(TOPDIR)/rules.mk

PKG_NAME:=bcm43684-firmware
PKG_RELEASE:=1
PKG_FLAGS:=nonshared
PKG_MAINTAINER:=mlody1212 <kudzo51@gmail.com>

DEVICES43684:=tplink_archer-ax73-v1 tplink_archer-gx90-v1
SELECTED43684=CONFIG_TARGET_bcmbca_cortexa7_hwfpe_DEVICE_$(1) \
	CONFIG_TARGET_DEVICE_bcmbca_cortexa7_hwfpe_DEVICE_$(1)
# Another router needs another package
PKG_CONFIG_DEPENDS:=$(foreach d,$(DEVICES43684),$(call SELECTED43684,$(d)))

include $(INCLUDE_DIR)/package.mk

NAME43684:=brcmfmac43684-pcie
# Only the routers that the image is for, so nobody needs the files of the others
BOARDS43684:=$(foreach d,$(DEVICES43684), \
	$(if $(strip $(foreach c,$(call SELECTED43684,$(d)),$($(c)))),$(subst _,$(comma),$(d))))

define Package/bcm43684-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Broadcom BCM43684 firmware for access points
  # brcmfmac is built into the kernel, so there is no kmod package that makes
  # hostapd support 802.11ac and 802.11ax
  DEPENDS:=@TARGET_bcmbca +@DRIVER_11AC_SUPPORT +@DRIVER_11AX_SUPPORT
endef

define Package/bcm43684-firmware/description
  Firmware 17.10.188.75 of the Broadcom BCM43684 (802.11ax, 4x4) and the board
  data of the routers that have it.
endef

define Build/Prepare
	for f in $(NAME43684).bin $(foreach b,$(BOARDS43684),$(NAME43684).$(b).txt); do \
		[ -f ./files/$$$$f ] && continue; \
		echo "$$$$f is missing, see tplink-bca/FIRMWARE.md" >&2; exit 1; \
	done
endef

define Build/Compile
endef

# The driver asks for the files with the name of the board first
define Package/bcm43684-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/brcm
	$(INSTALL_DATA) ./files/$(NAME43684).bin $(1)/lib/firmware/brcm/
	$(foreach b,$(BOARDS43684), \
		$(INSTALL_DATA) ./files/$(NAME43684).$(b).txt $(1)/lib/firmware/brcm/; \
		$(LN) $(NAME43684).bin $(1)/lib/firmware/brcm/$(NAME43684).$(b).bin;)
endef

$(eval $(call BuildPackage,bcm43684-firmware))
