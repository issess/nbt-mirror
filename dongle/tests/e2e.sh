#!/usr/bin/env bash
# End-to-end check without a car and without USB hardware.
#
# The virtual disk is attached to this machine as a network block device, its
# FAT32 volume is mounted with the kernel's own driver, and ffmpeg plays the
# "file" while another ffmpeg feeds a live test pattern through the phone
# protocol. That exercises everything except the USB transport:
#
#   ffmpeg (encoder) -> nbtfeed -> TCP -> live file engine -> virtual FAT32
#       -> NBD -> kernel vfat -> ffmpeg (decoder)
#
# Needs root (sudo) for nbd-client and mount, plus: nbd-client, ffmpeg with
# libx264, dosfstools. Run `make tools` first, or let this script do it.
#
#   tests/e2e.sh [output-directory]
set -euo pipefail

cd "$(dirname "$0")/.."
OUT=${1:-$(mktemp -d)}
NBD_DEV=${NBD_DEV:-/dev/nbd0}
NBD_PORT=${NBD_PORT:-10819}
PHONE_PORT=${PHONE_PORT:-47810}
MNT="$OUT/mnt"
mkdir -p "$OUT" "$MNT"

make -s tools

pids=()
cleanup() {
    set +e
    mountpoint -q "$MNT" && sudo umount "$MNT"
    sudo nbd-client -d "$NBD_DEV" >/dev/null 2>&1
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null; done
    wait 2>/dev/null
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

# Decodes $2 frames of file $1 and saves the last one as $3. Prints the number
# of frames decoded; decoder complaints go to $3.log.
decode() {
    timeout 60 ffmpeg -hide_banner -nostdin -y -v warning -stats_period 60 \
        -i "$1" -frames:v "$2" -update 1 "$3" 2>"$3.log" || true
    timeout 20 ffprobe -v error -count_frames -select_streams v:0 \
        -show_entries stream=nb_read_frames -of csv=p=0 "$3" 2>/dev/null || echo 0
}

echo "== starting the disk (NBD port $NBD_PORT, phone port $PHONE_PORT)"
build/nbd_server --nbd-port "$NBD_PORT" --port "$PHONE_PORT" --trace "$OUT/reads.log" \
    2>"$OUT/server.log" &
pids+=($!)
sleep 0.5

sudo modprobe nbd
sudo nbd-client -N mirror 127.0.0.1 "$NBD_PORT" "$NBD_DEV" -readonly >/dev/null
# Keep the kernel from reading far ahead of the reader, like a player that reads as it goes.
echo 128 | sudo tee "/sys/block/$(basename "$NBD_DEV")/queue/read_ahead_kb" >/dev/null

echo "== checking the partition table and the file system"
sudo partprobe "$NBD_DEV" 2>/dev/null || true
PART="${NBD_DEV}p1"
[ -b "$PART" ] || fail "the kernel found no partition on the disk"
sudo fsck.fat -n "$PART" >"$OUT/fsck.log" 2>&1 || fail "fsck.fat reports errors (see $OUT/fsck.log)"
tail -1 "$OUT/fsck.log"

sudo mount -t vfat -o ro,uid="$(id -u)" "$PART" "$MNT"
ls -l "$MNT"
[ -f "$MNT/MIRROR.h264" ] || fail "MIRROR.h264 is not listed"
[ -f "$MNT/MIRROR.MP4" ] || fail "MIRROR.MP4 is not listed"

echo "== playing the standby clip from MIRROR.h264"
n=$(decode "$MNT/MIRROR.h264" 60 "$OUT/standby.png")
[ -s "$OUT/standby.png" ] || fail "no picture decoded from the standby clip"
echo "   decoded; decoder messages: $(grep -vc swscaler "$OUT/standby.png.log" || true)"

echo "== streaming a live test pattern"
ffmpeg -hide_banner -nostdin -v error -re \
    -f lavfi -i "testsrc2=size=848x480:rate=30" \
    -vf "drawtext=fontfile=/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf:text='LIVE %{n}':fontcolor=white:fontsize=64:box=1:boxcolor=black@0.6:x=40:y=380" \
    -c:v libx264 -profile:v baseline -preset veryfast -tune zerolatency -b:v 2500k \
    -g 30 -bf 0 -x264-params "aud=1:repeat-headers=1" -flush_packets 1 -f h264 - 2>"$OUT/encoder.log" |
    build/nbtfeed -p "$PHONE_PORT" 127.0.0.1 2>"$OUT/feed.log" &
pids+=($!)
sleep 3

echo "== playing the live stream from MIRROR.MP4 (recognised by content, not by name)"
t0=$(date +%s.%N)
n=$(decode "$MNT/MIRROR.MP4" 150 "$OUT/live.png")
t1=$(date +%s.%N)
[ -s "$OUT/live.png" ] || fail "no picture decoded from the live stream"
echo "   150 frames in $(echo "$t1 - $t0" | bc) s (5.0 s of video at 30 fps)"
errs=$(grep -vc swscaler "$OUT/live.png.log" || true)
echo "   decoder messages: $errs"
[ "$errs" -eq 0 ] || fail "the decoder complained about the live stream (see $OUT/live.png.log)"

echo "== reading at a far offset (a seek) must give a decodable stream at once"
dd if="$MNT/MIRROR.MP4" bs=64k skip=20000 count=16 status=none of="$OUT/seek.h264"
timeout 30 ffmpeg -hide_banner -nostdin -y -v warning -f h264 -i "$OUT/seek.h264" \
    -frames:v 1 -update 1 "$OUT/seek.png" 2>"$OUT/seek.png.log" || true
[ -s "$OUT/seek.png" ] || fail "nothing decodable at the seek position"
echo "   decoded; decoder messages: $(grep -vc swscaler "$OUT/seek.png.log" || true)"

# The engine keeps the last 4 MiB of each read position; the range above plus
# the kernel's read-ahead stays inside that, so a second read must match.
echo "== re-reading must return the same bytes"
sudo sh -c 'echo 3 >/proc/sys/vm/drop_caches'
dd if="$MNT/MIRROR.MP4" bs=64k skip=20000 count=16 status=none of="$OUT/seek2.h264"
cmp "$OUT/seek.h264" "$OUT/seek2.h264" || fail "a range changed between two reads"
echo "   identical"

cleanup
trap - EXIT
sleep 0.3
echo "== engine counters"
grep -E "reads=|stream source" "$OUT/server.log" | sed 's/^/   /'
echo "== read pattern of the kernel (first 12 reads)"
head -12 "$OUT/reads.log" | sed 's/^/   /'
echo "PASS (artifacts in $OUT)"
