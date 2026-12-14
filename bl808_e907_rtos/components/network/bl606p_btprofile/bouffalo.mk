#
# Longyuan BL606P BT Classic profiles (closed-source) for M1s E907
# Provides SDP / A2DP / AVRCP / RFCOMM / HFP pools used when CONFIG_BT_BREDR=1
#

include $(COMPONENT_PATH)/../ble_common.mk

COMPONENT_LIB_ONLY := 1
LIBS ?= btprofile
COMPONENT_ADD_LDFLAGS += -L$(COMPONENT_PATH)/libs $(addprefix -l,$(LIBS))
ALL_LIB_FILES := $(patsubst %,$(COMPONENT_PATH)/libs/lib%.a,$(LIBS))
COMPONENT_ADD_LINKER_DEPS := $(ALL_LIB_FILES)

# Profile public headers: #include <a2dp.h> / <avrcp.h> / ...
COMPONENT_ADD_INCLUDEDIRS += include/bluetooth
