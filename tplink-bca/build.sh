#!/bin/sh
# SPDX-FileCopyrightText: 2026 mlody1212 <kudzo51@gmail.com>
# SPDX-License-Identifier: GPL-2.0-only
#
# Builds OpenWrt for one router, with all that it needs:
#
#   tplink-bca/build.sh ax73|gx90 [options for make]
#
# The vendor files come from the vendors' own servers and are compared with
# firmware.sha256, see FIRMWARE.md. Downloads that you have already can go into
# dl/vendor, under the names they came with. A .config for the same router is
# kept, so you can change something with "make menuconfig" and run this again.

set -e
cd "$(dirname "$0")/.."

NETGEAR=https://www.downloads.netgear.com/files/GDC/RAXE500
TPLINK=https://static.tp-link.com/upload
ASUS=https://dlcdnets.asus.com/pub/ASUS/wireless
DOWNLOADS=dl/vendor

usage() {
	sed -n 's/^# \{0,1\}//; 5,12p' tplink-bca/build.sh >&2
	exit 1
}

# Is the vendor file with this end of the name in the tree, and the right one?
have() {
	grep -- "$1\$" tplink-bca/firmware.sha256 | sha256sum -c --status 2> /dev/null
}

# Path of a download, URL without its name, name. It comes from there if it is
# not here yet.
download() {
	[ -f "$DOWNLOADS/$2" ] || {
		mkdir -p "$DOWNLOADS"
		echo "Downloading $2" >&2
		curl -fL -o "$DOWNLOADS/$2.part" \
			"$1/$(echo "$2" | sed 's/ /%20/g; s/\[/%5B/g; s/\]/%5D/g')" >&2
		mv "$DOWNLOADS/$2.part" "$DOWNLOADS/$2"
	}
	echo "$DOWNLOADS/$2"
}

extract() {
	tplink-bca/scripts/extract-firmware.py "$@"
}

router="$1"
[ $# -gt 0 ] && shift

case "$router" in
ax73)
	if ! have archer-ax73-v1-cferam.000 || ! have archer-ax73-v1.txt ||
	   ! have archer-ax73-v1-2g.txt; then
		file="$(download $TPLINK/firmware/2024/202407/20240702 \
			"Archer AX73_V1_240407.zip")"
		extract --ax73 "$file"
	fi
	;;
gx90)
	if ! have archer-gx90-v1.txt || ! have archer-gx90-v1-2g.txt ||
	   ! have archer-gx90-v1-5g.txt; then
		file="$(download $TPLINK/firmware/2025/202507/20250704 \
			"gx90v1-up-ver1-2-3-P1[20250603-rel66228].zip")"
		extract --gx90 "$file"
	fi
	if ! have bcm5499x-b0.bin; then
		file="$DOWNLOADS/GPL_Archer_BE900v2.tar.gz"
		if [ -f "$file" ]; then
			extract --be900v2-gpl "$file"
		else
			# The file is in the first third of 2.2 GB, stop there
			echo "Downloading the first 730 MB of ${file##*/}" >&2
			curl -fLs "$TPLINK/gpl-code/2024/202405/20240517/${file##*/}" |
				extract --be900v2-gpl -
		fi
	fi
	;;
*)
	usage
	;;
esac
if ! have brcmfmac43684-pcie.bin; then
	file="$(download $NETGEAR RAXE500-V1.2.14.114_2.0.67.zip)"
	extract --raxe500 "$file"
fi
if ! have ucode_mu130.fw || ! have ucode_mu130_1.fw; then
	file="$(download $ASUS/RT-AX55 FW_RT_AX55_300438653244.zip)"
	extract --rt-ax55 "$file"
fi

./scripts/feeds update -a
./scripts/feeds install -a

device="CONFIG_TARGET_bcmbca_cortexa7_hwfpe_DEVICE_tplink_archer-$router-v1=y"
grep -qx "$device" .config 2> /dev/null || cp "tplink-bca/profiles/$router.seed" .config
make defconfig

make -j"$(nproc)" "$@" || {
	echo "The build failed, this shows where: make -j1 V=s" >&2
	exit 1
}
ls -l bin/targets/bcmbca/cortexa7_hwfpe/*"archer-$router-v1"*.elf
[ "$router" != ax73 ] || ls -l bin/targets/bcmbca/cortexa7_hwfpe/*"archer-$router-v1"*-sysupgrade.bin
