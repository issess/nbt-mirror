#!/usr/bin/env bash
# Turns a Raspberry Pi Zero 2 W (Raspberry Pi OS Lite 64-bit or 32-bit) or
# Zero W (Raspberry Pi OS Lite 32-bit) into the screen mirror dongle: USB
# device mode, the daemon as a service and a Wi-Fi access point for the phone.
#
# Usage: sudo deploy/install.sh [options]
#   --ssid NAME        Wi-Fi name of the access point (default: NBTMirror-xxxx)
#   --psk PASSPHRASE   WPA2 passphrase, 8 to 63 characters (default: generated)
#   --country CC       Wi-Fi country code (default: KR)
#   --channel N        2.4 GHz channel, 1 to 13 (default: 6)
#   --no-ap            leave the network alone (e.g. the Pi joins the phone's hotspot)
#   --dry-run          only print what would be done
#   --uninstall        remove everything this script installed
#
# Safe to run again; a new run replaces the access point settings.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$(dirname "$HERE")"

SSID=""
PSK=""
COUNTRY="KR"
CHANNEL="6"
AP=1
DRY_RUN=0
UNINSTALL=0

BIN=/usr/local/bin/nbtmirrord
UNIT=/etc/systemd/system/nbtmirror.service
DEFAULTS=/etc/default/nbtmirror
MODULES=/etc/modules-load.d/nbtmirror.conf
AP_NAME=nbtmirror-ap
AP_ADDRESS=192.168.77.1/24
MARKER="# nbtmirror: USB device mode"

die() {
    echo "install.sh: $*" >&2
    exit 1
}

need_value() {
    [ "$#" -ge 2 ] || die "$1 needs a value"
}

while [ "$#" -gt 0 ]; do
    case "$1" in
    --ssid) need_value "$@"; SSID="$2"; shift ;;
    --psk) need_value "$@"; PSK="$2"; shift ;;
    --country) need_value "$@"; COUNTRY="$2"; shift ;;
    --channel) need_value "$@"; CHANNEL="$2"; shift ;;
    --no-ap) AP=0 ;;
    --dry-run) DRY_RUN=1 ;;
    --uninstall) UNINSTALL=1 ;;
    -h | --help)
        sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'
        exit 0
        ;;
    *) die "unknown option: $1" ;;
    esac
    shift
done

run() {
    if [ "$DRY_RUN" = 1 ]; then
        printf '+'
        printf ' %q' "$@"
        printf '\n'
    else
        "$@"
    fi
}

# append_to FILE TEXT...: adds lines to a file.
append_to() {
    local file="$1"
    shift
    if [ "$DRY_RUN" = 1 ]; then
        echo "+ append to $file:"
        printf '    %s\n' "$@"
    else
        printf '%s\n' "$@" >> "$file"
    fi
}

boot_config() {
    local f
    for f in /boot/firmware/config.txt /boot/config.txt; do
        if [ -f "$f" ]; then
            echo "$f"
            return
        fi
    done
}

[ "$DRY_RUN" = 1 ] || [ "$(id -u)" = 0 ] || die "run as root (sudo)"

# ---- uninstall -------------------------------------------------------------

if [ "$UNINSTALL" = 1 ]; then
    run systemctl disable --now nbtmirror.service || true
    run rm -f "$UNIT" "$BIN" "$MODULES"
    run systemctl daemon-reload
    if command -v nmcli >/dev/null && nmcli -t -f NAME connection show | grep -qx "$AP_NAME"; then
        run nmcli connection delete "$AP_NAME"
    fi
    cfg="$(boot_config)"
    if [ -n "$cfg" ] && grep -qxF "$MARKER" "$cfg"; then
        # The marker and the two lines this script wrote after it.
        run sed -i "/^$MARKER\$/,+2d" "$cfg"
    fi
    echo "Removed. $DEFAULTS is kept; delete it by hand if you like. Reboot to leave USB device mode."
    exit 0
fi

# ---- checks ----------------------------------------------------------------

case "$CHANNEL" in
[1-9] | 1[0-3]) ;;
*) die "--channel must be 1 to 13" ;;
esac
case "$COUNTRY" in
[A-Z][A-Z]) ;;
*) die "--country must be a two-letter code such as KR" ;;
esac
if [ "$AP" = 1 ]; then
    if [ -z "$SSID" ]; then
        SSID="NBTMirror-$(tr -dc 'a-z0-9' < /dev/urandom | head -c 4 || true)"
    fi
    if [ -z "$PSK" ]; then
        PSK="$(tr -dc 'a-z0-9' < /dev/urandom | head -c 12 || true)"
    fi
    [ "${#SSID}" -ge 1 ] && [ "${#SSID}" -le 32 ] || die "--ssid must be 1 to 32 characters"
    [ "${#PSK}" -ge 8 ] && [ "${#PSK}" -le 63 ] || die "--psk must be 8 to 63 characters"
    command -v nmcli >/dev/null || [ "$DRY_RUN" = 1 ] ||
        die "NetworkManager (nmcli) not found; set the access point up yourself and use --no-ap"
fi

# ---- the daemon ------------------------------------------------------------

MACHINE="$(uname -m)"
if [ "$MACHINE" = armv6l ]; then
    # Zero W (ARMv6). A 32-bit binary from another machine is usually built for
    # ARMv7 and may start but die later on an instruction this CPU lacks, so a
    # successful --help proves nothing here: always build on the board itself.
    echo "Raspberry Pi Zero W class board (ARMv6): building nbtmirrord here; this can take a while on a single core."
    REBUILD=1
elif [ ! -x "$SRC/build/nbtmirrord" ] || ! "$SRC/build/nbtmirrord" --help >/dev/null 2>&1; then
    REBUILD=1
else
    REBUILD=0
fi
if [ "$REBUILD" = 1 ]; then
    # No binary for this machine yet: build it here.
    if ! command -v cc >/dev/null || ! command -v make >/dev/null; then
        run apt-get update -qq
        run env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq build-essential
    fi
    run make -C "$SRC" clean
    run make -C "$SRC"
fi
# The service may be running the old binary; replacing a file in use needs it stopped.
run systemctl stop nbtmirror.service 2>/dev/null || true
run install -m 755 "$SRC/build/nbtmirrord" "$BIN"

# ---- USB device mode ---------------------------------------------------------

cfg="$(boot_config)"
if [ -z "$cfg" ]; then
    echo "Note: no Raspberry Pi boot configuration found. Put the board's USB port"
    echo "      into device (peripheral) mode yourself."
elif ! grep -qxF "$MARKER" "$cfg"; then
    append_to "$cfg" "$MARKER" "[all]" "dtoverlay=dwc2,dr_mode=peripheral"
fi
if [ "$DRY_RUN" = 1 ]; then
    echo "+ write $MODULES: libcomposite"
else
    echo libcomposite > "$MODULES"
fi

# ---- service -----------------------------------------------------------------

if [ ! -f "$DEFAULTS" ]; then
    run install -m 644 "$HERE/nbtmirror.default" "$DEFAULTS"
fi
run install -m 644 "$HERE/nbtmirror.service" "$UNIT"
run systemctl daemon-reload
run systemctl enable nbtmirror.service

# ---- Wi-Fi access point ------------------------------------------------------

if [ "$AP" = 1 ]; then
    # NetworkManager hands out addresses to the phone with dnsmasq.
    if ! command -v dnsmasq >/dev/null; then
        run apt-get update -qq
        run env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq dnsmasq-base
    fi
    # Without a country the radio stays switched off.
    if command -v raspi-config >/dev/null; then
        run raspi-config nonint do_wifi_country "$COUNTRY"
    else
        run iw reg set "$COUNTRY" || true
    fi
    if command -v nmcli >/dev/null && nmcli -t -f NAME connection show | grep -qx "$AP_NAME"; then
        run nmcli connection delete "$AP_NAME"
    fi
    # Not activated now: that would cut off a Wi-Fi session this script may be
    # running in. It comes up at the next boot, ahead of other Wi-Fi profiles.
    run nmcli connection add type wifi ifname wlan0 con-name "$AP_NAME" \
        autoconnect yes connection.autoconnect-priority 100 \
        ssid "$SSID" 802-11-wireless.mode ap 802-11-wireless.band bg \
        802-11-wireless.channel "$CHANNEL" \
        wifi-sec.key-mgmt wpa-psk wifi-sec.proto rsn wifi-sec.pairwise ccmp wifi-sec.psk "$PSK" \
        ipv4.method shared ipv4.addresses "$AP_ADDRESS" ipv6.method disabled
fi

# ---- done --------------------------------------------------------------------

echo
echo "Installed. Reboot the Pi, then plug its USB data port into the car."
if [ "$AP" = 1 ]; then
    echo
    echo "Enter these in the phone app:"
    echo "  Wi-Fi name:     $SSID"
    echo "  Wi-Fi password: $PSK"
    echo "  (the dongle's address on this network is ${AP_ADDRESS%/*})"
fi
echo
echo "Status: systemctl status nbtmirror    Log: journalctl -u nbtmirror -f"
