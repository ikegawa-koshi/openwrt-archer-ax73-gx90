# SPDX-License-Identifier: GPL-2.0-only
#
# Microcode and board data for the b67 driver. The files are proprietary and not
# in this repository, tplink-bca/scripts/extract-firmware.py takes them out of
# the vendors' downloads.

include $(TOPDIR)/rules.mk

PKG_NAME:=b67-firmware
PKG_RELEASE:=1
PKG_FLAGS:=nonshared
PKG_MAINTAINER:=mlody1212 <kudzo51@gmail.com>

DEVICESB67:=tplink_archer-ax73-v1 tplink_archer-gx90-v1
# Without its data the driver leaves a radio alone. Those of the 5 GHz radio of
# the GX90 are there, too (5g.txt), but nobody has tried it on the air yet.
RADIOS_tplink_archer-ax73-v1:=2g.txt
RADIOS_tplink_archer-gx90-v1:=2g.txt
SELECTEDB67=CONFIG_TARGET_bcmbca_cortexa7_hwfpe_DEVICE_$(1) \
	CONFIG_TARGET_DEVICE_bcmbca_cortexa7_hwfpe_DEVICE_$(1)
# Another router needs another package
PKG_CONFIG_DEPENDS:=$(foreach d,$(DEVICESB67),$(call SELECTEDB67,$(d)))

include $(INCLUDE_DIR)/package.mk

# The files without a suffix are for the minor revision 0 of the 802.11 core, the
# ones with _1 for 1, which the BCM6755 of the ASUS RT-AX55 has. The board data
# only for the routers that the image is for.
FILES_B67:=smc1.fw vasip_11ax_2x2_dmw.fw vasip_11ax_2x2_pmw.fw \
	$(foreach f,ucode_mu130 ucodex_mu130 ax51initvals130 ax51initvalsx130 \
		ax51bsinitvals130,$(f).fw $(f)_1.fw) \
	$(foreach d,$(DEVICESB67), \
		$(if $(strip $(foreach c,$(call SELECTEDB67,$(d)),$($(c)))), \
			$(addprefix $(subst _,$(comma),$(d))-,$(RADIOS_$(d)))))

define Package/b67-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  TITLE:=Microcode for the radios inside the BCM6750 and BCM6755
  DEPENDS:=@TARGET_bcmbca
endef

define Package/b67-firmware/description
  Microcode of the release 17.10.157 for the b67 driver, and the data of the
  boards that b67 can transmit on.
endef

define Build/Prepare
	for f in $(FILES_B67); do \
		[ -f ./files/$$$$f ] && continue; \
		echo "$$$$f is missing, see tplink-bca/FIRMWARE.md" >&2; exit 1; \
	done
endef

define Build/Compile
endef

define Package/b67-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/b67
	$(INSTALL_DATA) $(foreach f,$(FILES_B67),./files/$(f)) $(1)/lib/firmware/b67/
endef

$(eval $(call BuildPackage,b67-firmware))
