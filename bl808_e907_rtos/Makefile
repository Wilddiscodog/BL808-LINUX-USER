PROJECT_NAME  := app
PROJECT_PATH  := $(abspath .)
PROJECT_BOARD := evb
export PROJECT_PATH PROJECT_BOARD

# Self-contained SDK root inside M1s_BL808_Linux_SDK-sdcard/bl808_e907_rtos
BL_SDK_PATH := $(PROJECT_PATH)
export BL_SDK_PATH

# Reuse the Xuantie-900 elf newlib toolchain already bundled in M1s_BL808_Linux_SDK-sdcard
CONFIG_TOOLPREFIX ?= $(abspath $(PROJECT_PATH)/../toolchain/elf_newlib_toolchain/bin)/riscv64-unknown-elf-
export CONFIG_TOOLPREFIX

CONFIG_CHIP_NAME   ?= BL808
CPU_ID             ?= M0
CONFIG_BTBLE_STACK ?= 1
CONFIG_BT          ?= 1
CONFIG_BT_BREDR    ?= 1
CONFIG_BT_A2DP     ?= 0
CONFIG_BT_AVRCP    ?= 0
CONFIG_BT_STACK_CLI ?= 0
CONFIG_BLE_TP_SERVER ?= 0
CONFIG_MAX_SCO     ?= 2
export CONFIG_CHIP_NAME CPU_ID CONFIG_BTBLE_STACK CONFIG_BT CONFIG_BT_BREDR CONFIG_BT_A2DP CONFIG_BT_AVRCP CONFIG_BT_STACK_CLI CONFIG_BLE_TP_SERVER CONFIG_MAX_SCO

-include ./proj_config.mk

# Core RTOS, HAL, VFS, CLI, Flash MTD
INCLUDE_COMPONENTS += freertos_e907 freertos_e907_helper bl_os_adapter
INCLUDE_COMPONENTS += startup_bl808 bl808_e907_std hosal
INCLUDE_COMPONENTS += vfs yloop cli utils newlibc blmtd blfdt blog coredump

# Dual-core C906 bringup & XRAM network transport
INCLUDE_COMPONENTS += m1s_boot_d0
INCLUDE_COMPONENTS += bl808_xram bl808_ring bl808_net remote_net_manager

# Wi-Fi stack, lwIP (needed for E907 OTA rescue server), crypto/WPA
INCLUDE_COMPONENTS += lwip lwip_dhcpd dns_server netutils mbedtls_lts
INCLUDE_COMPONENTS += wifi wifi_manager blcrypto_suite wpa_supplicant wifi_hosal wifi_bt_coex
INCLUDE_COMPONENTS += bl606p_phyrf

# Bluetooth (Longyuan BL606P stack on E907 — keep existing Wi-Fi libs)
ifeq ($(CONFIG_BTBLE_STACK),1)
INCLUDE_COMPONENTS += bl606p_btcontroller bl606p_bthost m1s_bt
ifeq ($(CONFIG_BT_BREDR),1)
INCLUDE_COMPONENTS += bl606p_btprofile
endif
endif

# Application (main.c, m1s_para.c, m1s_ota.c)
INCLUDE_COMPONENTS += $(PROJECT_NAME)

include $(BL_SDK_PATH)/make_scripts_riscv/project_common.mk
