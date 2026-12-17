#!/bin/sh
# Remove test/debug binaries from the product rootfs before packing initrd.
# Keep camera driver usable; do not ship RTSP/H.264 userspace (m1s_cam_stream).

set -e

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ROOTFS="${1:-$ROOT/pre_build_bin/rootfs}"

if [ ! -d "$ROOTFS" ]; then
	echo "slim_rootfs: rootfs not found: $ROOTFS" >&2
	exit 1
fi

echo "slim_rootfs: cleaning $ROOTFS"

# Benchmark / filesystem tools / debug helpers
rm -f \
	"$ROOTFS/usr/bin/lat_mem_rd" \
	"$ROOTFS/usr/bin/bw_mem" \
	"$ROOTFS/usr/bin/coremark.exe" \
	"$ROOTFS/usr/bin/hello_v" \
	"$ROOTFS/usr/bin/fsck.exfat" \
	"$ROOTFS/usr/bin/exfat2img" \
	"$ROOTFS/usr/bin/mkfs.exfat" \
	"$ROOTFS/usr/bin/tune.exfat" \
	"$ROOTFS/usr/bin/rz" \
	"$ROOTFS/usr/bin/udp-echo" \
	"$ROOTFS/usr/bin/ldd" \
	"$ROOTFS/usr/bin/net_speed_test.sh" \
	"$ROOTFS/usr/bin/nfs_mount.sh" \
	"$ROOTFS/usr/bin/xram_net_on.sh"

# Test apps + obsolete loaders
rm -f \
	"$ROOTFS/usr/bin/m1s_cam_test" \
	"$ROOTFS/usr/bin/m1s_h264_test" \
	"$ROOTFS/usr/bin/m1s_ov2685_probe" \
	"$ROOTFS/usr/bin/m1s_screen_httpd" \
	"$ROOTFS/usr/bin/m0load"

# Product path: no RTSP / H.264 encode userspace (camera device stays for other apps)
rm -f \
	"$ROOTFS/usr/bin/m1s_cam_stream"

echo "slim_rootfs: done ($(du -sh "$ROOTFS" | awk '{print $1}'))"
