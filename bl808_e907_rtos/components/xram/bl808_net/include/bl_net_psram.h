/**
 * Shared PSRAM payload pool for XRAM net (control in XRAM, payload here).
 *
 * Layout (see low_load / OpenSBI FW_TEXT_START):
 *   0x53100000..0x5311FFFF  128KB  OpenSBI
 *   0x53120000..0x531FFFFF  896KB  net payload pool (this file)
 *
 * Each counter sits on its own 64B cache line so E907 D-cache clean of prod
 * cannot clobber Linux's write of cons (and vice versa).
 */
#ifndef BL_NET_PSRAM_H
#define BL_NET_PSRAM_H

#include <stdint.h>

#define BL_NET_PSRAM_BASE       0x53120000u
#define BL_NET_PSRAM_SIZE       0x000E0000u /* 896 KiB: 0x53120000..0x531FFFFF */
#define BL_NET_PSRAM_MAGIC      0x4E505333u /* "NPS3" — base moved after OpenSBI */
#define BL_NET_PSRAM_SLOT_SIZE  2048u
#define BL_NET_PSRAM_CACHELINE  64u
#define BL_NET_PSRAM_META_SIZE  (BL_NET_PSRAM_CACHELINE * 8u) /* 512B */

#define BL_NET_PSRAM_DIR_BYTES  ((BL_NET_PSRAM_SIZE - BL_NET_PSRAM_META_SIZE) / 2u)
#define BL_NET_PSRAM_SLOTS      (BL_NET_PSRAM_DIR_BYTES / BL_NET_PSRAM_SLOT_SIZE)

#define BL_NET_PSRAM_E2L_OFF    (BL_NET_PSRAM_META_SIZE)
#define BL_NET_PSRAM_L2E_OFF    (BL_NET_PSRAM_META_SIZE + BL_NET_PSRAM_DIR_BYTES)

#define BL_NET_PSRAM_DESC_LEN   4u

struct bl_net_psram_ctr {
    uint32_t v;
    uint8_t pad[BL_NET_PSRAM_CACHELINE - sizeof(uint32_t)];
};

struct bl_net_psram_meta {
    struct bl_net_psram_ctr magic;
    struct bl_net_psram_ctr e2l_prod;
    struct bl_net_psram_ctr e2l_cons;
    struct bl_net_psram_ctr l2e_prod;
    struct bl_net_psram_ctr l2e_cons;
    uint8_t reserved[BL_NET_PSRAM_CACHELINE * 3];
};

static inline uint32_t bl_net_psram_slot_offset(uint32_t dir_base, uint32_t idx)
{
    return dir_base + (idx % BL_NET_PSRAM_SLOTS) * BL_NET_PSRAM_SLOT_SIZE;
}

/* Free-running counters: in-flight = prod - cons (mod 2^32).
 * If cons gets ahead of prod (desync), returns a value >= SLOTS sentinel via helper. */
static inline uint32_t bl_net_psram_in_flight(uint32_t prod, uint32_t cons)
{
    return prod - cons;
}

/* 1 = has free slot, 0 = full, -1 = desync (cons ahead of prod) */
static inline int bl_net_psram_has_slot(uint32_t prod, uint32_t cons, uint32_t slots)
{
    if ((int32_t)(prod - cons) < 0)
        return -1;
    return (prod - cons) < slots ? 1 : 0;
}

#endif /* BL_NET_PSRAM_H */
