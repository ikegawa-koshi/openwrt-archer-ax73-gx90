# SPDX-License-Identifier: GPL-2.0-only
#
# The base MAC address of the TP-Link boards. It is the file "default-mac" in
# the UBIFS volume "tp_data" of the vendor's partition for the data of the unit.
# That partition is read-only in the device tree, so UBI attaches it read-only.

TPLINK_MAC=/etc/tplink-base-mac

tplink_read_mac() {
	local mtd ubi=7 dir="/tmp/tp_data.$$" mac

	mtd="$(find_mtd_index stock_tp_data)"
	[ -n "$mtd" ] || return 1
	ubiattach -m "$mtd" -d $ubi > /dev/null 2>&1 || return 1
	mkdir -p "$dir"
	if mount -t ubifs -o ro ubi$ubi:tp_data "$dir" 2> /dev/null; then
		mac="$(hexdump -v -n 6 -e '5/1 "%02x:" 1/1 "%02x"' "$dir/default-mac" 2> /dev/null)"
		umount "$dir"
	fi
	rmdir "$dir"
	ubidetach -d $ubi > /dev/null 2>&1
	[ -n "$mac" ] && echo "$mac"
}

# Print the address, and keep it for the next time
tplink_base_mac() {
	[ -s "$TPLINK_MAC" ] || tplink_read_mac > "$TPLINK_MAC"
	cat "$TPLINK_MAC"
}
