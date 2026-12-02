#!/usr/bin/env bash
# Full-stack check without a car and without a USB cable.
#
# The real daemon binds its gadget to the kernel's virtual USB device
# controller (usbip-vudc). USB/IP then plugs that device into this same
# machine's virtual host controller (vhci-hcd), where the stock usb-storage
# driver finds a flash drive. From there on it is the same as with the head
# unit: the host enumerates the device, speaks Bulk-Only Transport and SCSI to
# it, mounts the FAT32 volume and plays the file.
#
#   ffmpeg (encoder) -> nbtfeed -> TCP -> nbtmirrord -> FunctionFS -> usbip-vudc
#       -> USB/IP -> vhci-hcd -> usb-storage -> sd -> vfat -> ffmpeg (decoder)
#
# Needs root (sudo), the modules usbip-vudc, vhci-hcd, usb-storage, usb_f_fs
# and libcomposite, the usbip tools (linux-tools), ffmpeg with libx264,
# dosfstools and sg3-utils.
#
#   tests/usb_loopback.sh [output-directory]
#
# With VIA_SYSTEMD=1 the daemon runs as a service made from
# deploy/nbtmirror.service (only the paths differ).
#
# WARNING: this loads kernel modules and virtual USB controllers. Run it on a
# machine you can afford to reboot, never on one that matters.
#
# The daemon must only ever be stopped cleanly here (SIGTERM, after the USB/IP
# detach), which is what cleanup() does. Killing it with SIGKILL while the
# drive is attached crashed the kernel on the development server (Linux 7.0,
# aarch64): a NULL pointer dereference in vudc_shutdown() of usbip_vudc, after
# which the machine hung and had to be rebooted. That is a fault of the virtual
# controller used by this test, not of the daemon, but it means crash recovery
# cannot be tested on this rig. Test it on the real board instead.
set -euo pipefail

cd "$(dirname "$0")/.."
OUT=${1:-$(mktemp -d)}
PHONE_PORT=${PHONE_PORT:-47830}
VIA_SYSTEMD=${VIA_SYSTEMD:-0}
TEST_UNIT=nbtmirror-loopback.service
TRACE="$OUT/scsi.log"
started=$(date '+%Y-%m-%d %H:%M:%S') # journal entries of this run only
MNT="$OUT/mnt"
mkdir -p "$OUT" "$MNT"

make -s all tools

attached=0
pids=()
cleanup() {
    set +e
    mountpoint -q "$MNT" && sudo umount "$MNT"
    [ "$attached" = 1 ] && sudo usbip detach -p 0 >/dev/null 2>&1
    sleep 0.3
    if [ "$VIA_SYSTEMD" = 1 ]; then
        sudo systemctl stop "$TEST_UNIT" 2>/dev/null
        daemon_log
        sudo rm -f "/run/systemd/system/$TEST_UNIT"
        sudo systemctl daemon-reload
    fi
    sudo pkill -TERM -x nbtmirrord
    sudo pkill -TERM -x usbipd
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null; done
    wait 2>/dev/null
}
trap cleanup EXIT

# Under systemd the daemon's output is in the journal.
daemon_log() {
    if [ "$VIA_SYSTEMD" = 1 ]; then
        sudo journalctl -u "$TEST_UNIT" -o cat --no-pager --since "$started" >"$OUT/daemon.log" 2>/dev/null
    fi
}

wait_ready() { # number of times the daemon must have come up
    for _ in $(seq 1 50); do
        daemon_log
        [ "$(grep -c "ready:" "$OUT/daemon.log" || true)" -ge "$1" ] && return 0
        sleep 0.2
    done
    return 1
}

plug_in() {
    sudo usbip attach -r 127.0.0.1 -d "$UDC" || fail "usbip attach failed"
    attached=1
    DISK=
    for _ in $(seq 1 100); do
        DISK=$(lsblk -dn -o NAME,SERIAL | awk '$2 == "LOOPBACK0001" {print $1; exit}')
        [ -n "$DISK" ] && [ -b "/dev/${DISK}1" ] && break
        sleep 0.2
    done
    [ -n "$DISK" ] && [ -b "/dev/${DISK}1" ] || fail "the host did not find the disk and its partition"
}

fail() {
    daemon_log
    echo "FAIL: $*" >&2
    echo "--- daemon log" >&2
    tail -15 "$OUT/daemon.log" >&2 || true
    exit 1
}

decode() { # file frames picture
    timeout 60 ffmpeg -hide_banner -nostdin -y -v warning \
        -i "$1" -frames:v "$2" -update 1 "$3" 2>"$3.log" || true
    [ -s "$3" ] || fail "no picture decoded from $1"
    local errs
    errs=$(grep -vc swscaler "$3.log" || true)
    echo "   decoded $2 frames; decoder messages: $errs"
    [ "$errs" -eq 0 ] || fail "the decoder complained (see $3.log)"
}

echo "== loading the virtual USB controllers"
sudo modprobe libcomposite
sudo modprobe usb_f_fs
sudo modprobe usbip-core
sudo modprobe usbip-vudc num=1
sudo modprobe vhci-hcd
sudo modprobe usb-storage
UDC=$(ls /sys/class/udc | grep usbip-vudc | head -1)
[ -n "$UDC" ] || fail "no usbip-vudc controller"
sudo dmesg -C

started=$(date '+%Y-%m-%d %H:%M:%S')
: >"$OUT/daemon.log"
if [ "$VIA_SYSTEMD" = 1 ]; then
    echo "== starting the daemon on $UDC as a systemd service"
    echo "NBTMIRROR_OPTS=\"--udc $UDC --port $PHONE_PORT --serial LOOPBACK0001 --trace $TRACE\"" >"$OUT/nbtmirror.env"
    sed -e "s|/usr/local/bin/nbtmirrord|$PWD/build/nbtmirrord|" \
        -e "s|-/etc/default/nbtmirror|$OUT/nbtmirror.env|" deploy/nbtmirror.service |
        sudo tee "/run/systemd/system/$TEST_UNIT" >/dev/null
    sudo systemctl daemon-reload
    sudo systemctl start "$TEST_UNIT" || fail "the service did not start"
else
    echo "== starting the daemon on $UDC"
    sudo build/nbtmirrord --udc "$UDC" --port "$PHONE_PORT" --serial LOOPBACK0001 \
        --trace "$TRACE" >"$OUT/daemon.log" 2>&1 &
fi
wait_ready 1 || fail "the daemon did not come up"

echo "== plugging it in (USB/IP)"
sudo usbipd --device >"$OUT/usbipd.log" 2>&1 &
sleep 1
plug_in
echo "   host sees /dev/$DISK: $(lsblk -dn -o VENDOR,MODEL,SIZE,RO "/dev/$DISK" | tr -s ' ')"

echo "== checking the file system through USB"
sudo fsck.fat -n "/dev/${DISK}1" >"$OUT/fsck.log" 2>&1 || fail "fsck.fat reports errors"
tail -1 "$OUT/fsck.log"
echo 128 | sudo tee "/sys/block/$DISK/queue/read_ahead_kb" >/dev/null
sudo mount -t vfat -o ro,uid="$(id -u)" "/dev/${DISK}1" "$MNT"
ls -l "$MNT"

echo "== playing the standby clip from MIRROR.h264"
decode "$MNT/MIRROR.h264" 60 "$OUT/standby.png"

echo "== streaming a live test pattern"
ffmpeg -hide_banner -nostdin -v error -re \
    -f lavfi -i "testsrc2=size=848x480:rate=30" \
    -vf "drawtext=fontfile=/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf:text='USB %{n}':fontcolor=white:fontsize=64:box=1:boxcolor=black@0.6:x=40:y=380" \
    -c:v libx264 -profile:v baseline -preset veryfast -tune zerolatency -b:v 2500k \
    -g 30 -bf 0 -x264-params "aud=1:repeat-headers=1" -flush_packets 1 -f h264 - 2>"$OUT/encoder.log" |
    build/nbtfeed -p "$PHONE_PORT" 127.0.0.1 2>"$OUT/feed.log" &
pids+=($!)
sleep 3

echo "== playing the live stream from MIRROR.MP4"
t0=$(date +%s.%N)
decode "$MNT/MIRROR.MP4" 150 "$OUT/live.png"
echo "   took $(echo "$(date +%s.%N) - $t0" | bc) s for 5.0 s of video"

echo "== a write must be refused without upsetting the device"
# The host driver honours the write-protect flag and never sends a write, so
# send the WRITE(10) command and its eight sectors of data as a raw command.
head -c 4096 /dev/zero >"$OUT/zeros.bin"
if sudo sg_raw -R -s 4096 -i "$OUT/zeros.bin" "/dev/$DISK" 2a 00 00 00 00 64 00 00 08 00 \
    >"$OUT/write.log" 2>&1; then
    fail "a write to the disk succeeded"
fi
grep -qi "write protect\|data protect" "$OUT/write.log" || fail "unexpected answer to a write: $(tr '\n' ' ' <"$OUT/write.log")"
sudo dd if="/dev/$DISK" of=/dev/null bs=512 count=8 skip=100 iflag=direct status=none ||
    fail "the disk stopped answering after a refused write"
echo "   refused as write protected; the disk still reads"

echo "== host-side errors"
resets=$(sudo dmesg | grep -c "reset .*USB device" || true)
sudo dmesg >"$OUT/dmesg.log"
echo "   USB resets: $resets"

# Deliberately no crash test here (killing the daemon while the drive is
# attached): see the warning at the top of this file.

cleanup
trap - EXIT
sleep 0.5
echo "== SCSI commands seen ($(wc -l <"$TRACE") in total)"
awk '$2 == "OP" {c[$3]++} $2 == "READ" {r++; split($5, a, "="); if (a[2] + 0 > m) m = a[2] + 0}
     END {for (k in c) printf "   %s x%d\n", k, c[k]; printf "   READ x%d, slowest %d ms\n", r, m}' \
    "$TRACE" | sort
echo "== daemon"
grep -E "usb:|gadget:|unsupported|invalid|stream source" "$OUT/daemon.log" | sed 's/^[0-9.]* . /   /' | uniq -c | head -12
[ "$resets" -eq 0 ] || fail "the host had to reset the device $resets times"
grep -q "OP 0x2A .* status=1" "$TRACE" || fail "the refused WRITE never reached the device"
echo "PASS (artifacts in $OUT)"
