#
# M1s BT bring-up glue (controller init + HCI + bt_enable)
#

include $(COMPONENT_PATH)/../ble_common.mk

COMPONENT_ADD_INCLUDEDIRS := include
COMPONENT_SRCS := src/m1s_bt_stack.c src/m1s_bt_stubs.c
COMPONENT_OBJS := $(patsubst %.c,%.o,$(COMPONENT_SRCS))
COMPONENT_SRCDIRS := src
