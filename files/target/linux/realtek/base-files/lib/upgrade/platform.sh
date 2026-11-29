#
# Copyright (C) 2011 OpenWrt.org
#

. /lib/functions.sh
. /lib/functions/system.sh
. /lib/realtek.sh

PART_NAME=firmware

dir846_proc_mtd() { cat /proc/mtd; }

platform_check_image() {
	local board=$(board_name)

	case "$board" in
	gwr1200ac-v1)
		# DIR-842 R1: the on-flash firmware is a Realtek "cr6b" image
		# (16-byte header the v3.4.11B loader validates + boots). Reject
		# anything without that signature so a wrong-target image can't be
		# written. The header is at offset 0 even when sysupgrade metadata
		# is appended (metadata rides at the tail), so offset-0 is robust.
		local magic
		magic=$(get_magic_long "$1")
		if [ "$magic" != "63723662" ]; then
			echo "Invalid image: expected cr6b firmware header, got 0x$magic"
			return 1
		fi
		return 0
		;;
	dir-846-a1)
		# D-Link DIR-846 A1: um único header cs6c (0x63733663), burnAddr 0x60000, cabendo antes de
		# dlink_config (0xFB0000). Mesmas regras do scripts/dir846_lint_imagem.py do projeto (revisão B3).
		local magic burn size
		magic=$(get_magic_long "$1")
		if [ "$magic" != "63733663" ]; then
			echo "Invalid image: expected cs6c firmware header, got 0x$magic"
			return 1
		fi
		burn=$(dd if="$1" bs=1 skip=8 count=4 2>/dev/null | hexdump -v -e '1/1 "%02x"')
		if [ "$burn" != "00060000" ]; then
			echo "Invalid image: burnAddr 0x$burn, expected 0x00060000"
			return 1
		fi
		size=$(wc -c < "$1")
		if [ "$size" -gt $((0xF50000)) ]; then
			echo "Invalid image: $size bytes > 0xF50000"
			return 1
		fi
		# Só a unidade testada (design §8.1): bloco H601 (MACs/RF) em boot+0x20000 e geometria de
		# 16 MB — numa flash menor o kernel trunca as partições do DTS e estes tamanhos mudam.
		local h601
		h601=$(dd if="$(find_mtd_part boot)" bs=4 skip=$((0x20000 / 4)) count=1 2>/dev/null)
		if [ "$h601" != "H601" ]; then
			echo "Invalid device: H601 block not found at boot+0x20000"
			return 1
		fi
		if ! dir846_proc_mtd | grep -q '^mtd[0-9]*: 00f50000 [0-9a-f]* "firmware"$' ||
		   ! dir846_proc_mtd | grep -q '^mtd[0-9]*: 00050000 [0-9a-f]* "dlink_config"$'; then
			echo "Invalid device: /proc/mtd is not the 16 MB DIR-846 layout"
			return 1
		fi
		return 0
		;;
	esac

	return 0
}

platform_do_upgrade() {
	# Writes the image to the "firmware" mtd (PART_NAME). The per-device MAC
	# and RF calibration live in separate read-only partitions (boot/MAC) and
	# are never touched; config is preserved by the sysupgrade framework.
	default_do_upgrade "$1"
}
