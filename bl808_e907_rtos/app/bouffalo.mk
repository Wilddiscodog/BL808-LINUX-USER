#
# Application component — pull shared BT flags so main.c sees CONFIG_BT_BREDR
#
include $(BL_SDK_PATH)/components/network/ble_common.mk

COMPONENT_ADD_INCLUDEDIRS :=
COMPONENT_SRCS :=
COMPONENT_SRCDIRS := .
