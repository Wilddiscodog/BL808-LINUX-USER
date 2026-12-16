SDK_ROOT  := /home/100ask/m1s/M1s_BL808_Linux_SDK-sdcard
TC_PREFIX := $(SDK_ROOT)/toolchain/linux_toolchain/bin/riscv64-unknown-linux-gnu-
CC        := $(TC_PREFIX)gcc
STRIP     := $(TC_PREFIX)strip

TARGET    := m1s_cam_stream
CFLAGS    := -O2 -march=rv64gcxthead -mabi=lp64d -Wall -Wextra -Wno-unused-parameter -I.
LDFLAGS   := -march=rv64gcxthead -mabi=lp64d -lpthread

.PHONY: all install clean

all: $(TARGET)

$(TARGET): main.c isp_loop.c isp_loop.h ov2685_regs.h bflb_cam.h bflb_h264.h
	$(CC) $(CFLAGS) -o $@ main.c isp_loop.c $(LDFLAGS)
	$(STRIP) $@
	@ls -lh $@

install: all
	cp $(TARGET) $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(TARGET)
	chmod +x $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(TARGET)

clean:
	rm -f $(TARGET)
