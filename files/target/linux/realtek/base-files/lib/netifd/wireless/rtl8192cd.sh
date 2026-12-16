#!/bin/sh
. /lib/functions.sh
. /lib/netifd/netifd-wireless.sh

# ★ MANDATORY, and its absence is silent. netifd-wireless.sh ships a NO-OP stub
#   `add_driver() { return; }` (netifd-wireless.sh:12). The real implementation is
#   installed only by init_wireless_driver() (netifd-wireless.sh:367), which each
#   handler must call with "$@". Without this line the `add_driver rtl8192cd` at the
#   bottom of this file expands to the stub, so netifd's driver probe
#   (`popen("./rtl8192cd.sh '' dump")`, handler.c:96) reads ZERO bytes, no JSON is
#   parsed, wireless_add_handler() is never reached, and the driver is never
#   registered. config_parse_wireless_device() (config.c:332) then fails its
#   avl_find_element() lookup for type='rtl8192cd' and `return`s WITHOUT LOGGING
#   ANYTHING -- radio1 simply never becomes a wireless device, so `wifi up`,
#   `wifi down`, and `ubus call network.wireless status` all ignore it entirely and
#   wlan0 is never brought up. mac80211.sh:6 has this same call.
init_wireless_driver "$@"

# netifd wireless handler for the Realtek vendor rtl8192cd driver (WEXT build,
# i.e. built WITHOUT -DRTK_NL80211).
#
# Why this exists: in its WEXT configuration rtl8192cd registers no cfg80211
# wiphy, so /lib/netifd/wireless/mac80211.sh cannot see or drive it, and
# hostapd has no WEXT AP backend (hostapd/Makefile references only
# driver_nl80211 / driver_hostap / driver_atheros / driver_bsd / driver_wired;
# driver_wext.c is wpa_supplicant-only). The WPA2-PSK 4-way handshake
# therefore runs IN-KERNEL (8192cd_psk.c, enabled by INCLUDE_WPA_PSK, which is
# #undef'd only under RTK_NL80211).
#
# Configuration mechanism: rather than issuing ~20 separate `iwpriv set_mib`
# round-trips, this writes the driver's own config file and lets the driver
# ingest it atomically. CONFIRMED in-tree:
#   8192cd_comapi.c:3431  #define CFG_FILE_PATH "/etc/Wireless/RTL8192CD.dat"
#   8192cd_comapi.c:3436  int CfgFileProc(struct net_device *dev)
#   8192cd_osdep.c:7703   CfgFileProc(dev) -- runs for the root dev on open
#   8192cd_ioctl.c:589    { SIOCCOMAPIFILE, ..., "cfgfile" } -- reload on demand
# Each line is "<ifname>_<mib>=<value>" and is applied as a set_mib. This is
# byte-for-byte the mechanism D-Link's stock firmware uses (its libdhal.so
# writes the same file, and /etc/Wireless is a symlink to /tmp so it lands in
# tmpfs rather than causing a flash write).
#
# The 5 GHz RTL8822BE stays on mac80211.sh + hostapd. netifd runs one handler
# per wifi-device, so the two are fully independent.
#
# MIB names verified against 8192cd_ioctl.c:
#   channel:1195  ssid:1282  regdomain:1296  authtype:1386  encmode:1387
#   psk_enable:1389  wpa_cipher:1391  wpa2_cipher:1393  passphrase:1395
#   gk_rekey:1396  opmode:1414 (WIFI_AP_STATE=0x10, 8192cd.h:757)
#   hiddenAP:1415  band:1481  use40M:1730
#   phyBandSelect, 2ndchoffset, dtimperiod, bcnint, stanum, dot11IEEE80211W

IFCONFIG=/sbin/ifconfig
CFGDIR=/etc/Wireless
CFGDIR_RAM=/tmp         # /etc/Wireless must be a symlink to this tmpfs dir (stock does the same)
CFGFILE="$CFGDIR/RTL8192CD.dat"
BOARDFILE=/tmp/sysinfo/board_name
# boot clearance, created by /etc/init.d/dir846-wifi (S99)
WIFI_OK=/tmp/dir846-wifi.ok

# DIR-846 only: the radio waits for the boot guard. netifd first runs this handler at
# S20, when the overlay may still be in RAM and nobody has counted this boot yet; the
# guard counts it on flash at S99 and only then asks netifd to bring the radio up.
# An unknown board fails closed.
rtl_boot_liberado() {
	local board

	[ -e "$WIFI_OK" ] && return 0
	board="$(cat "$BOARDFILE" 2>/dev/null)"
	[ -n "$board" ] && [ "$board" != dir-846-a1 ]
}

# An open network is refused on the DIR-846 (its seed config is open and on the LAN, one
# `disabled=0` away from the air) and on an unknown board.
rtl_aberta_ok() {
	local board

	board="$(cat "$BOARDFILE" 2>/dev/null)"
	[ -n "$board" ] && [ "$board" != dir-846-a1 ]
}

# ── What may go between quotes in the .dat ───────────────────────────────────
# One value = one line there, so a newline in a key would inject a line of its own (e.g.
# encmode=0, an open AP). set_mib() also drops a leading 0x/0X from ANY value without a
# word (8192cd_ioctl.c, set_mib): the AP would come up with another key or ssid.
#
# ${#x} and the patterns below work on BYTES on the target: BusyBox 1.31.1 is built
# without LOCALE_SUPPORT/UNICODE_SUPPORT, and ash matches with musl's fnmatch()
# (shell/ash.c:6289), which in the C locale keeps bytes >= 0x80 out of both [:cntrl:]
# and the " "-"~" range.
rtl_texto_ok() {
	case "$1" in
		""|0[xX]*|*\"*|*[[:cntrl:]]*) return 1 ;;
	esac
	return 0
}

rtl_ssid_ok() {
	rtl_texto_ok "$1" && [ ${#1} -le 32 ]
}

# 8-63 printable ASCII characters, or the 64 hex digits of a raw PSK.
rtl_psk_ok() {
	rtl_texto_ok "$1" || return 1
	case "$1" in *[!\ -~]*) return 1 ;; esac
	[ ${#1} -ge 8 ] && [ ${#1} -le 63 ] && return 0
	[ ${#1} -eq 64 ] || return 1
	case "$1" in *[!0-9A-Fa-f]*) return 1 ;; esac
	return 0
}

# One line, exactly, for each MIB that decides whether the network is protected: a second
# one (a `list mib` entry, two vifs on one ifname) would win silently, the last one applies.
rtl_dat_ok() {
	local p="$1" enc="$2" k chaves="ssid encmode psk_enable"

	[ "$enc" = none ] || chaves="$chaves passphrase"
	for k in $chaves; do
		[ "$(grep -c "^${p}_$k=" "$CFGFILE")" = 1 ] || return 1
	done
	return 0
}

rtl_vif_recusada() {	# $1 = netifd error, $2 = the rule, never the value
	_rtl_vif_failed=1
	logger -t rtl8192cd "$1: $2; radio not brought up"
	wireless_setup_vif_failed "$1"
}

drv_rtl8192cd_init_device_config() {
	config_add_string path phy 'macaddr:macaddr'
	config_add_string country
	config_add_int band            # 1=11b 2=11g 11=b/g/n 4=11a 12=a/n 76=ac/a/n
	config_add_int beacon_int dtim_period
	config_add_boolean noscan
	config_add_int led_type          # panel LED policy, vendor enum led_type (docs/LEDS.md)
	# Board MIBs pushed before the radio comes up, one 'name=value' per entry, e.g.
	# DIR-846: list mib 'rfe_type=1' (external 2.4 GHz PA/LNA, the stock value).
	# Names are vendor MIB names (/proc/wlanN/mib_*). An entry the driver rejects
	# keeps the radio down: the driver refuses a config file it cannot apply in full.
	config_add_array mib
}

drv_rtl8192cd_init_iface_config() {
	config_add_string ifname
	config_add_boolean hidden isolate
	config_add_int maxassoc
	# 802.11r. Same UCI option names OpenWrt's own mac80211/hostapd 802.11r
	# support uses, so a wifi-iface in a roaming domain reads identically
	# whether this radio or a mac80211 one is the other end. They map onto the
	# vendor MIB keys in rtl8192cd_emit_vif (ft_enable/ft_mdid/...), which the
	# driver exposes via its set_mib table (8192cd_ioctl.c:1851-1861).
	config_add_boolean ieee80211r ft_over_ds
	config_add_string mobility_domain nasid
	config_add_int reassociation_deadline
}

drv_rtl8192cd_cleanup() {
	return 0
}

# UCI htmode -> use40M (0=20MHz, 1=40MHz, 2=auto 20/40)
rtl_htmode_to_use40m() {
	case "$1" in
		HT40*|VHT40*) echo 1 ;;
		HT20|VHT20|NONE|"") echo 0 ;;
		*) echo 2 ;;
	esac
}

# HT40+/HT40- -> 2ndchoffset (1=above, 2=below, 0=auto)
rtl_htmode_to_offset() {
	case "$1" in
		HT40+) echo 1 ;;
		HT40-) echo 2 ;;
		*) echo 0 ;;
	esac
}

# UCI encryption -> .dat security lines. WPA Enterprise (wpa, wpa2, wpa-mixed) is refused:
# there is no 802.1X here, and it used to come up as WPA-PSK with the RADIUS secret as key.
# The key goes through printf: echo may interpret a backslash in it.
# encmode: 0=none 1=wep40 5=wep104 2=TKIP 4=CCMP 6=mixed (dot11PrivacyAlgrthm)
# psk_enable bitmask: 1=WPA 2=WPA2 3=WPA+WPA2. (8=WPA3 exists only in newer
#   vendor drops -- this driver vintage has no wpa3/ tree and no wpa3_cipher
#   MIB, so SAE is NOT available on this radio.)
# wpa_cipher/wpa2_cipher: 2=TKIP 8=CCMP 10=both
rtl_emit_encryption() {
	local p="$1" enc="$2" key="$3"

	case "$enc" in
		none)
			echo "${p}_authtype=0"
			echo "${p}_encmode=0"
			echo "${p}_psk_enable=0"
			;;
		psk2|psk2+*)
			echo "${p}_authtype=0"
			echo "${p}_encmode=4"
			echo "${p}_psk_enable=2"
			echo "${p}_wpa2_cipher=8"
			printf "${p}_passphrase=\"%s\"\n" "$key"
			;;
		psk-mixed|psk-mixed+*)
			echo "${p}_authtype=0"
			echo "${p}_encmode=6"
			echo "${p}_psk_enable=3"
			echo "${p}_wpa_cipher=10"
			echo "${p}_wpa2_cipher=10"
			printf "${p}_passphrase=\"%s\"\n" "$key"
			;;
		psk|psk+*)
			echo "${p}_authtype=0"
			echo "${p}_encmode=2"
			echo "${p}_psk_enable=1"
			echo "${p}_wpa_cipher=2"
			printf "${p}_passphrase=\"%s\"\n" "$key"
			;;
		*)
			return 1
			;;
	esac
	return 0
}

rtl8192cd_emit_vif() {
	local name="$1"
	local mode ssid encryption key hidden maxassoc ifname
	local ieee80211r mobility_domain ft_over_ds reassociation_deadline nasid

	# for_each_interface() has already json_select'ed this interface object.
	# On first setup there is no "data" section yet, so ifname comes from
	# "config" (it is a plain UCI option on the wifi-iface).
	json_select config
	json_get_vars mode ssid encryption key hidden maxassoc ifname
	json_get_vars ieee80211r mobility_domain ft_over_ds reassociation_deadline nasid
	json_select ..

	[ -n "$ifname" ] || ifname="$phy_ifname"
	[ -n "$encryption" ] || encryption=none		# netifd's own default

	# Everything is checked BEFORE the first line of this vif is written.
	[ "$mode" = "ap" ] || {
		rtl_vif_recusada UNSUPPORTED_MODE "only mode ap"
		return 1
	}
	case "$encryption" in
		none)
			rtl_aberta_ok || {
				rtl_vif_recusada OPEN_NOT_ALLOWED "encryption none is not accepted on this board, use psk2"
				return 1
			} ;;
		psk|psk+*|psk2|psk2+*|psk-mixed|psk-mixed+*) ;;
		*)
			rtl_vif_recusada UNSUPPORTED_ENCRYPTION "only psk2, psk-mixed and psk"
			return 1 ;;
	esac
	rtl_ssid_ok "$ssid" || {
		rtl_vif_recusada INVALID_SSID "1 to 32 bytes, no double quote or control character, not starting with 0x"
		return 1
	}
	[ "$encryption" = none ] || rtl_psk_ok "$key" || {
		rtl_vif_recusada INVALID_KEY "8 to 63 printable ASCII characters or 64 hex digits, no double quote, not starting with 0x"
		return 1
	}

	{
		echo "${ifname}_opmode=16"
		printf "${ifname}_ssid=\"%s\"\n" "$ssid"
		# always written: the driver keeps its MIBs between opens, so an option that is
		# removed from uci would otherwise stay in force until a reboot
		echo "${ifname}_hiddenAP=${hidden:-0}"
		[ -n "$maxassoc" ] && echo "${ifname}_stanum=$maxassoc"
		# ── 802.11r ──────────────────────────────────────────────────────────
		# EMITTED BEFORE rtl_emit_encryption ON PURPOSE. The driver builds its
		# advertised RSN IE when the encryption MIBs are applied; if ft_enable
		# arrives after that, the IE can already be finalised without the
		# FT-PSK AKM (00-0F-AC:4) and clients never attempt fast transition.
		# Read the result back with:  cat /proc/wlan0/mib_auth  -> "rsnie:".
		#
		# ft_mdid is BYTE_ARRAY_T: the MIB parser reads it as a HEX STRING,
		# 2 chars per byte (8192cd_ioctl.c:3641 get_array_val), so a
		# mobility_domain like 'b1a0' passes through verbatim and means the
		# same two bytes hostapd puts in the MDIE. Do not "helpfully"
		# 0x-prefix it.
		if [ "$ieee80211r" = "1" ]; then
			echo "${ifname}_ft_enable=1"
			[ -n "$mobility_domain" ] && echo "${ifname}_ft_mdid=$mobility_domain"
			echo "${ifname}_ft_over_ds=${ft_over_ds:-0}"
			[ -n "$reassociation_deadline" ] && \
				echo "${ifname}_ft_reasoc_timeout=$reassociation_deadline"
			# R0 key holder id. Unique per radio, like nas_identifier upstream.
			[ -n "$nasid" ] && echo "${ifname}_ft_r0kh_id=$nasid"
		fi
		rtl_emit_encryption "$ifname" "$encryption" "$key"
	} >> "$CFGFILE" || {
		# The ssid/opmode lines are ALREADY in the .dat at this point: the caller must
		# not bring the radio up (it would be an open AP with this ssid). See _rtl_vif_failed.
		rtl_vif_recusada VIF_WRITE_FAILED "could not write the config file"
		return 1
	}

	case "$ifname" in
		"$phy_ifname") _rtl_raizes="${_rtl_raizes}1" ;;
		"$phy_ifname"-va*) ;;
		*) _rtl_raizes=estranha ;;
	esac
	rtl_dat_ok "$ifname" "$encryption" || _rtl_dat_ruim=1
	_rtl_vifs="$_rtl_vifs $name:$ifname"
	return 0
}


# ── Resolve the vendor radio's netdev by IDENTITY, never by name ──────────────
# Which wlanN this driver gets depends on module load order relative to rtw88.
# MEASURED on this board: rtw88's 5 GHz AP takes **wlan1** and the vendor root
# device takes **wlan0** — the OPPOSITE of stock's convention. Hardcoding a name
# is therefore actively dangerous: guessing wrong makes netifd down and
# reconfigure rtw88's interface, silently killing the working 5 GHz AP.
#
# The vendor driver is uniquely identifiable by its procfs — only it creates
# /proc/<ifname>/mib_all (8192cd_proc.c: proc_mkdir(dev->name) then
# an unconditional "mib_all" entry). rtw88 creates no /proc/wlanN at all. An explicit uci 'phy' is honoured, but only if it really
# is a vendor radio; otherwise we search. If nothing matches we return the
# requested name unchanged so the caller reports NO_DEVICE rather than guessing.
rtl_find_phy() {
	local want="$1" i
	[ -n "$want" ] && [ -e "/proc/$want/mib_all" ] && {
		echo "$want"; return 0
	}
	for i in /sys/class/net/wlan*; do
		[ -e "$i" ] || continue
		i="${i##*/}"
		# skip VAPs: the driver proc_mkdir()s one dir per netdev, so virtual
		# interfaces (wlan0-va0, wlan0-vxd) match mib_all too. We want the root
		# radio. Glob order happens to put the root first, but don't rely on it.
		case "$i" in *-*) continue ;; esac
		[ -e "/proc/$i/mib_all" ] && { echo "$i"; return 0; }
	done
	echo "${want:-wlan0}"
}

drv_rtl8192cd_setup() {
	local phy_ifname _rtl_vifs="" _rtl_vif_failed="" _rtl_raizes="" _rtl_dat_ruim=""
	local channel htmode country band phy macaddr
	local beacon_int dtim_period v mibs m

	json_select config
	json_get_vars channel htmode country band phy macaddr beacon_int dtim_period led_type
	json_get_values mibs mib
	json_select ..

	# 'phy' here is the vendor netdev, not a cfg80211 phy. Resolved by identity
	# (see rtl_find_phy) because the name depends on load order and rtw88 takes
	# wlan1 on this board.
	phy_ifname="$(rtl_find_phy "$phy")"

	# Deliberately NOT just [ -d /sys/class/net/$phy_ifname ]: if the vendor
	# module is not loaded, rtl_find_phy falls back to the requested name, and a
	# bare netdev test would then happily pass on rtw88's interface and push
	# vendor MIBs into the 5 GHz AP. Require the vendor procfs so a missing
	# driver reports NO_DEVICE instead of clobbering the other radio.
	[ -e "/proc/$phy_ifname/mib_all" ] || {
		wireless_set_retry 0
		wireless_setup_failed NO_DEVICE
		return 1
	}

	rtl_boot_liberado || {
		logger -t rtl8192cd "radio waits for the boot clearance ($WIFI_OK, /etc/init.d/dir846-wifi)"
		wireless_setup_failed BOOT_NAO_LIBERADO
		return 1
	}

	# Down before any check of the config: a refused one must not leave the previous one on the air.
	$IFCONFIG "$phy_ifname" down

	# Stock symlinks /etc/Wireless -> /tmp so this never touches flash. Never mkdir it
	# here: a real directory lives on the overlay (a flash write on every `wifi up`), and
	# with a broken link every write below fails and the driver comes up on its own
	# defaults (channel 1, rfe_type 0: the unplanned emission of the DIR-846 W0 run 1).
	# 09_wireless-dir846 creates the link. (DIR-846 review W1b I-4/S-2.)
	[ -L "$CFGDIR" ] && [ "$(readlink "$CFGDIR")" = "$CFGDIR_RAM" ] && [ -d "$CFGDIR/" ] || {
		logger -t rtl8192cd "$CFGDIR is not a symlink to $CFGDIR_RAM: radio not brought up"
		wireless_set_retry 0
		wireless_setup_failed CFGDIR_NOT_TMPFS
		return 1
	}

	# Radio-level MIBs. phyBandSelect: 1 = 2.4 GHz, 2 = 5 GHz.
	{
		echo "${phy_ifname}_phyBandSelect=1"
		echo "${phy_ifname}_band=${band:-11}"
		[ -n "$country" ] && echo "${phy_ifname}_regdomain=$country"
		echo "${phy_ifname}_channel=${channel:-0}"
		# ★ Panel LED (issue #3). led_type 0 = LEDTYPE_HW_TX_RX leaves the 2.4 GHz LED
		# dark on this board; a software type makes enable_sw_LED() set LED2EN|LED2SV on
		# open and the driver's LED task blink it with link/traffic, as stock does.
		# 11 = LEDTYPE_SW_LED2_GPIO8_LINKTXRX (8192cd.h enum led_type; the vendor default
		# in one of the two set_mib tables, 8192cd_ioctl.c:1429). Verified on hardware:
		# `echo 1 > /proc/wlan0/led` alone gave only a faint glow (SV without EN).
		echo "${phy_ifname}_led_type=${led_type:-11}"
		echo "${phy_ifname}_use40M=$(rtl_htmode_to_use40m "$htmode")"
		echo "${phy_ifname}_2ndchoffset=$(rtl_htmode_to_offset "$htmode")"
		for m in $mibs; do
			case "$m" in
				[A-Za-z]*=*)
					case "${m%%=*}" in
						*[!A-Za-z0-9_]*) logger -t rtl8192cd "mib ignorada: ${m%%=*}" ;;
						*) case "${m#*=}" in
							""|*[!A-Za-z0-9_.:-]*) logger -t rtl8192cd "mib ignorada: ${m%%=*}" ;;
							*) echo "${phy_ifname}_$m" ;;
						   esac ;;
					esac ;;
				*) logger -t rtl8192cd "mib ignorada: ${m%%=*}" ;;
			esac
		done
		[ -n "$beacon_int" ]  && echo "${phy_ifname}_bcnint=$beacon_int"
		[ -n "$dtim_period" ] && echo "${phy_ifname}_dtimperiod=$dtim_period"
		:	# the group's status must be the redirection's, not the last [ -n ] test
	} > "$CFGFILE" || {
		rm -f "$CFGFILE"
		wireless_setup_failed CFGFILE_FAILED
		return 1
	}

	for_each_interface "ap" rtl8192cd_emit_vif

	# All or nothing: any failed vif (its ssid may already be in the .dat without the
	# encryption lines) or no vif at all (the driver would beacon its default ssid,
	# open) keeps the radio down.
	[ -z "$_rtl_vif_failed" ] && [ -n "$_rtl_vifs" ] || {
		rm -f "$CFGFILE"
		wireless_setup_failed VIF_FAILED
		return 1
	}

	# The driver skips, without a word, lines meant for another interface. Without exactly
	# one vif on the root device it would beacon its probe-time default: an OPEN network.
	[ "$_rtl_raizes" = 1 ] && [ -z "$_rtl_dat_ruim" ] || {
		rm -f "$CFGFILE"
		logger -t rtl8192cd "config file refused: needs one wifi-iface on $phy_ifname (others only on $phy_ifname-va*) and one ssid/encryption line for each; radio not brought up"
		wireless_setup_failed DAT_INVALIDO
		return 1
	}

	[ -n "$macaddr" ] && $IFCONFIG "$phy_ifname" hw ether "$macaddr"

	# Bringing the root device up makes the driver read RTL8192CD.dat and apply
	# every line (8192cd_osdep.c:7703 -> CfgFileProc). Look for
	# "-------> Set MIB from /etc/Wireless/RTL8192CD.dat" in dmesg.
	$IFCONFIG "$phy_ifname" up || {
		rm -f "$CFGFILE"
		wireless_setup_failed IFUP_FAILED
		return 1
	}

	for v in $_rtl_vifs; do
		wireless_add_vif "${v%%:*}" "${v##*:}"
	done

	wireless_set_up
}

drv_rtl8192cd_teardown() {
	local phy_ifname

	json_select config
	json_get_vars phy
	json_select ..

	phy_ifname="$(rtl_find_phy "$phy")"
	# same identity check as setup -- never down an interface that is not ours
	[ -e "/proc/$phy_ifname/mib_all" ] && $IFCONFIG "$phy_ifname" down
	rm -f "$CFGFILE"

	return 0
}

add_driver rtl8192cd
