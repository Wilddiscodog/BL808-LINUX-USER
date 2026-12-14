#
# Longyuan BL606P BT controller (closed-source) for M1s E907
#

COMPONENT_LIB_ONLY := 1
LIBS ?= btcontroller
COMPONENT_ADD_LDFLAGS += -L$(COMPONENT_PATH)/libs $(addprefix -l,$(LIBS))
ALL_LIB_FILES := $(patsubst %,$(COMPONENT_PATH)/libs/lib%.a,$(LIBS))
COMPONENT_ADD_LINKER_DEPS := $(ALL_LIB_FILES)

# Headers used by host (ble_lib_api / hci_onchip)
COMPONENT_ADD_INCLUDEDIRS += ../bl606p_bthost/src/ble_inc
