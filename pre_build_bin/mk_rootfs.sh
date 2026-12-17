#! /bin/sh
SHELL_DIR=$(cd "$(dirname "$0")"; pwd)

# Drop test/debug binaries (and RTSP cam_stream) before packing initrd.
SLIM_SCRIPT="$SHELL_DIR/../scripts/slim_rootfs.sh"
if [ -x "$SLIM_SCRIPT" ]; then
	"$SLIM_SCRIPT" "$SHELL_DIR/rootfs"
elif [ -f "$SLIM_SCRIPT" ]; then
	sh "$SLIM_SCRIPT" "$SHELL_DIR/rootfs"
fi

if [ ! -d rootfs/dev ]; then
	mkdir rootfs/dev
	cd rootfs/dev
	sudo mknod -m 660 console c 5 1
	sudo mknod -m 660 null c 1 3
	mkdir pts
	cd -
fi

if [ ! -d rootfs/proc ]; then
	mkdir rootfs/proc
fi

if [ ! -d rootfs/sys ]; then
	mkdir rootfs/sys
fi

if [ ! -d rootfs/mnt/nfs ]; then
	mkdir -p rootfs/mnt/nfs
fi

if [ ! -d rootfs/mnt/sd ]; then
	mkdir -p rootfs/mnt/sd
fi

genext2fs -b 8192 -d rootfs ramdisk

rm -f  ramdisk.lz4
lz4 ramdisk ramdisk.lz4
