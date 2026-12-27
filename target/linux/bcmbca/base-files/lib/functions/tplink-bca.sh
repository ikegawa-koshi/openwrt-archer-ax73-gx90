# SPDX-License-Identifier: GPL-2.0-only
#
# Data of the unit on the TP-Link boards: the UBIFS volume "tp_data" in the
# vendor's partition of that name. It is read-only in the device tree, so UBI
# attaches it read-only. The files OpenWrt needs are copied to /tmp once.

TPLINK_DATA=/tmp/tp_data

tplink_read_data() {
	local mtd ubi=7 dir="/tmp/tp_data.$$" file

	[ -d "$TPLINK_DATA" ] && return 0
	mtd="$(find_mtd_index stock_tp_data)"
	[ -n "$mtd" ] || return 1
	ubiattach -m "$mtd" -d $ubi > /dev/null 2>&1 || return 1
	mkdir -p "$dir"
	if mount -t ubifs -o ro ubi$ubi:tp_data "$dir" 2> /dev/null; then
		mkdir -p "$TPLINK_DATA"
		for file in default-mac radio_bk; do
			cp "$dir/$file" "$TPLINK_DATA/" 2> /dev/null
		done
		umount "$dir"
	fi
	rmdir "$dir"
	ubidetach -d $ubi > /dev/null 2>&1
	[ -d "$TPLINK_DATA" ]
}

# Print the base MAC address
tplink_base_mac() {
	tplink_read_data && [ -s "$TPLINK_DATA/default-mac" ] || return 1
	hexdump -v -n 6 -e '5/1 "%02x:" 1/1 "%02x"' "$TPLINK_DATA/default-mac"
}

# Print the values measured on this unit in the factory for the radio number $2
# of the vendor's firmware, as key=value lines. radio_bk begins with a header of
# 20 bytes: "rado", the length of the data, the model (here its upper half as
# $1), 1 and the inverted CRC-32 of the data.
tplink_radio_cal() {
	local file="$TPLINK_DATA/radio_bk" len crc

	tplink_read_data && [ "$(head -c 4 "$file" 2> /dev/null)" = rado ] || return 1
	[ "$(hexdump -v -s 10 -n 2 -e '1/2 "%04x"' "$file")" = "$1" ] || return 1
	len="$(hexdump -v -s 4 -n 4 -e '1/4 "%u"' "$file")"
	[ "$((len + 20))" -le "$(wc -c < "$file")" ] || return 1
	# gzip ends its output with the CRC-32 and the length of the input
	crc="$(tail -c +21 "$file" | head -c "$len" | gzip -c | tail -c 8 | \
		hexdump -v -n 4 -e '1/4 "%08x"')"
	[ "$(printf '%08x' "$((0x$crc ^ 0xffffffff))")" = \
		"$(hexdump -v -s 16 -n 4 -e '1/4 "%08x"' "$file")" ] || return 1
	tail -c +21 "$file" | head -c "$len" | tr '\0' '\n' | \
		sed -nE "s/^$2:((pa[25]g|rpcal|rxgainerr)[0-9a-z]*=[-0-9A-Fa-fx,]+)\$/\1/p"
}
