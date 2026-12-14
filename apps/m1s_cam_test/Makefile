CROSS_COMPILE ?= ../../toolchain/linux_toolchain/bin/riscv64-unknown-linux-gnu-
CC := $(CROSS_COMPILE)gcc
CFLAGS := -O2 -Wall -march=rv64gcxthead -mabi=lp64d

all: m1s_cam_test

m1s_cam_test: main.c ov2685_regs.h bflb_cam.h
	$(CC) $(CFLAGS) -o $@ main.c

install: m1s_cam_test
	cp m1s_cam_test ../../pre_build_bin/rootfs/usr/bin/

clean:
	rm -f m1s_cam_test
