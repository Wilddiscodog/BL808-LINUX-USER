SDK_ROOT  := /home/100ask/m1s/M1s_BL808_Linux_SDK-sdcard
TC_PREFIX := $(SDK_ROOT)/toolchain/linux_toolchain/bin/riscv64-unknown-linux-gnu-
CC        := $(TC_PREFIX)gcc
STRIP     := $(TC_PREFIX)strip

LVGL_DIR  := /home/100ask/m1s/upstream/M1s_BL808_SDK/components/lvgl/lvgl
BUILD_DIR := build
TARGET    := m1s_launcher
CTL_BIN   := m1s_ctl
OTA_BIN   := m1s_ota

CFLAGS := -O2 -march=rv64gcxthead -mabi=lp64d -Wall -Wextra -Wno-unused-parameter -DLV_CONF_INCLUDE_SIMPLE \
          -I. -I$(LVGL_DIR) -I$(LVGL_DIR)/src
TOOL_CFLAGS := -O2 -march=rv64gcxthead -mabi=lp64d -Wall -Wextra -Wno-unused-parameter -I.
LDFLAGS := -march=rv64gcxthead -mabi=lp64d -lpthread

APP_SRCS := main.c hal_linux.c m1s_xram_ctl.c wifi_mgr.c ui_home.c ui_settings.c ui_isp.c ui_sysinfo.c ui_storage.c ui_touchtest.c

LVGL_SRCS := $(shell find $(LVGL_DIR)/src -name "*.c")

APP_OBJS  := $(patsubst %.c,$(BUILD_DIR)/app/%.o,$(APP_SRCS))
LVGL_OBJS := $(patsubst $(LVGL_DIR)/src/%.c,$(BUILD_DIR)/lvgl/%.o,$(LVGL_SRCS))

.PHONY: all install clean

all: $(TARGET) $(CTL_BIN) $(OTA_BIN)

$(TARGET): $(APP_OBJS) $(LVGL_OBJS)
	$(CC) -o $@ $^ $(LDFLAGS)
	$(STRIP) $@
	@ls -lh $@

$(CTL_BIN): m1s_ctl.c m1s_xram_ctl.c m1s_xram_ctl.h
	$(CC) $(TOOL_CFLAGS) -o $@ m1s_ctl.c m1s_xram_ctl.c $(LDFLAGS)
	$(STRIP) $@
	@ls -lh $@

$(OTA_BIN): m1s_ota.c m1s_xram_ctl.c m1s_xram_ctl.h
	$(CC) $(TOOL_CFLAGS) -o $@ m1s_ota.c m1s_xram_ctl.c $(LDFLAGS)
	$(STRIP) $@
	@ls -lh $@

$(BUILD_DIR)/app/%.o: %.c lv_conf.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/lvgl/%.o: $(LVGL_DIR)/src/%.c lv_conf.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Wno-unused-function -Wno-sign-compare -c $< -o $@

install: all
	cp $(TARGET) $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(TARGET)
	cp $(CTL_BIN) $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(CTL_BIN)
	cp $(OTA_BIN) $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(OTA_BIN)
	chmod +x $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(TARGET) \
	         $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(CTL_BIN) \
	         $(SDK_ROOT)/pre_build_bin/rootfs/usr/bin/$(OTA_BIN)

clean:
	rm -rf $(BUILD_DIR) $(TARGET) $(CTL_BIN) $(OTA_BIN)
