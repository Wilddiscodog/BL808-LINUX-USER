/*
 * Shared PSRAM payload pool for XRAM net.
 * Keep in sync with bl808_e907_rtos/.../bl_net_psram.h
 *
 *   0x53100000..0x5311FFFF  128KB  OpenSBI
 *   0x53120000..0x531FFFFF  896KB  net payload pool
 */
#ifndef BL_NET_PSRAM_H
#define BL_NET_PSRAM_H

#include <linux/types.h>

#define BL_NET_PSRAM_BASE       0x53120000u
#define BL_NET_PSRAM_SIZE       0x000E0000u /* 896 KiB */
#define BL_NET_PSRAM_MAGIC      0x4E505333u /* "NPS3" */
#define BL_NET_PSRAM_SLOT_SIZE  2048u
#define BL_NET_PSRAM_CACHELINE  64u
#define BL_NET_PSRAM_META_SIZE  (BL_NET_PSRAM_CACHELINE * 8u)

#define BL_NET_PSRAM_DIR_BYTES  ((BL_NET_PSRAM_SIZE - BL_NET_PSRAM_META_SIZE) / 2u)
#define BL_NET_PSRAM_SLOTS      (BL_NET_PSRAM_DIR_BYTES / BL_NET_PSRAM_SLOT_SIZE)

#define BL_NET_PSRAM_E2L_OFF    (BL_NET_PSRAM_META_SIZE)
#define BL_NET_PSRAM_L2E_OFF    (BL_NET_PSRAM_META_SIZE + BL_NET_PSRAM_DIR_BYTES)

#define BL_NET_PSRAM_DESC_LEN   4u

struct bl_net_psram_ctr {
    u32 v;
    u8 pad[BL_NET_PSRAM_CACHELINE - sizeof(u32)];
};

struct bl_net_psram_meta {
    struct bl_net_psram_ctr magic;
    struct bl_net_psram_ctr e2l_prod;
    struct bl_net_psram_ctr e2l_cons;
    struct bl_net_psram_ctr l2e_prod;
    struct bl_net_psram_ctr l2e_cons;
    u8 reserved[BL_NET_PSRAM_CACHELINE * 3];
};

static inline u32 bl_net_psram_slot_offset(u32 dir_base, u32 idx)
{
    return dir_base + (idx % BL_NET_PSRAM_SLOTS) * BL_NET_PSRAM_SLOT_SIZE;
}

static inline u32 bl_net_psram_in_flight(u32 prod, u32 cons)
{
    return prod - cons;
}

static inline int bl_net_psram_has_slot(u32 prod, u32 cons, u32 slots)
{
    if ((s32)(prod - cons) < 0)
        return -1;
    return (prod - cons) < slots ? 1 : 0;
}

#endif /* BL_NET_PSRAM_H */
