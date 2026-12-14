SDK_ROOT  := /home/100ask/m1s/M1s_BL808_Linux_SDK-sdcard
TC_PREFIX := $(SDK_ROOT)/toolchain/linux_toolchain/bin/riscv64-unknown-linux-gnu-
CC        := $(TC_PREFIX)gcc
STRIP     := $(TC_PREFIX)strip

TARGET    := m1s_ov2685_probe
CFLAGS    := -O2 -march=rv64gcxthead -mabi=lp64d -Wall -Wextra
LDFLAGS   := -march=rv64gcxthead -mabi=lp64d

.PHONY: all install clean

all: $(TARGET)

$(TARGET): main.c
	$(CC) $(CFLAGS) -o $@ main.c $(LDFLAGS)
	$(STRIP) $@

install: all
	cp $(TARGET) $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(TARGET)
	chmod +x $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(TARGET)

clean:
	rm -f $(TARGET)
