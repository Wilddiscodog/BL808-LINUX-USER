#
# SPDX-License-Identifier: BSD-2-Clause
#

# Compiler flags
platform-cppflags-y =
platform-cflags-y =
platform-asflags-y =
platform-ldflags-y =

# Blobs to build
# 0x53F00000~0x53FFFFFF (1MB) is reserved for the M0 WiFi firmware (bl808-m0-fh.bin)
FW_TEXT_START=0x53100000
FW_JUMP=y
FW_JUMP_ADDR=0x50000000
