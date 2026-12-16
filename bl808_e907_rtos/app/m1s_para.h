#ifndef __M1S_PARA_H__
#define __M1S_PARA_H__

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* Flash para partition (see out/partition_cfg_16M_ota.toml: 0xFF0000, 64KB)
 * Uses dual 4KB ping-pong slots (Slot A @ 0xFF0000, Slot B @ 0xFF1000) for power-loss safety. */
#define M1S_PARA_SLOT_A_ADDR   (0x00FF0000U)
#define M1S_PARA_SLOT_B_ADDR   (0x00FF1000U)
#define M1S_PARA_SECTOR_SIZE   (4096U)

#define M1S_PARA_MAGIC         (0x4D315350U) /* "M1SP" */
#define M1S_PARA_VERSION       (2U)          /* v2: multi Wi-Fi profiles */
#define M1S_PARA_VERSION_V1    (1U)

#define M1S_WIFI_MAX_PROFILES  (8U)

#define M1S_E907_FW_VERSION    "1.0.0"

#define M1S_OTA_PSRAM_BASE     (0x53200000U)
#define M1S_OTA_PSRAM_SIZE     (12U * 1024U * 1024U)
#define M1S_OTA_FLASH_MEDIA    (0x00230000U)

typedef enum {
    M1S_OTA_STATE_IDLE        = 0,
    M1S_OTA_STATE_PENDING     = 1,
    M1S_OTA_STATE_WRITING     = 2,
    M1S_OTA_STATE_FAIL_RESCUE = 3,
} m1s_ota_state_t;

typedef struct __attribute__((packed)) {
    uint8_t  valid;
    uint8_t  auto_connect;
    uint8_t  reserved[2];
    char     ssid[33];
    char     pwd[65];
} m1s_wifi_profile_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    uint8_t  ota_state;
    uint8_t  wifi_count; /* number of valid profiles (diagnostic) */
    uint8_t  reserved[2];
    m1s_wifi_profile_t wifi[M1S_WIFI_MAX_PROFILES];
    uint32_t ota_img_len;
    uint32_t ota_img_crc32;
    uint32_t ota_target_addr;
    uint32_t crc32;
} m1s_para_t;

/* BF1B_CMD_USER_EXT sub-commands (shared between E907 and Linux user-space tools) */
typedef enum {
    M1S_EXT_WIFI_SAVE   = 0x01,
    M1S_EXT_WIFI_GET    = 0x02,
    M1S_EXT_WIFI_DELETE = 0x03,
    /* Reserved for Phase 3 OTA */
    M1S_EXT_OTA_START   = 0x10,
    M1S_EXT_OTA_STATUS  = 0x11,
    M1S_EXT_OTA_DIRECT_ENTER  = 0x12, /* E907 takes over Wi-Fi, receives image on :8080 */
    M1S_EXT_OTA_DIRECT_STATUS = 0x13,
    M1S_EXT_OTA_DIRECT_CANCEL = 0x14, /* restore Linux Wi-Fi forwarding */
    M1S_EXT_GET_INFO    = 0x20,
} m1s_ext_subcmd_t;

/* Direct-mode phases reported to Linux (m1s_ext_direct_rsp_t.phase) */
typedef enum {
    M1S_DIRECT_PHASE_IDLE      = 0,
    M1S_DIRECT_PHASE_NET_WAIT  = 1, /* E907 associated, waiting for DHCP lease */
    M1S_DIRECT_PHASE_LISTENING = 2, /* HTTP :8080 /ota ready */
    M1S_DIRECT_PHASE_RECEIVING = 3,
    M1S_DIRECT_PHASE_VERIFYING = 4,
    M1S_DIRECT_PHASE_FLASHING  = 5, /* C906 halted, Flash being written */
    M1S_DIRECT_PHASE_ERROR     = 6,
} m1s_direct_phase_t;

typedef struct __attribute__((packed)) {
    uint8_t  subcmd;
    uint8_t  status;      /* 0 = OK, else M1S_OTA_ERR_* */
    uint8_t  phase;       /* m1s_direct_phase_t */
    uint8_t  progress;    /* 0..100 */
    uint8_t  ip[4];      /* E907 STA IPv4 a.b.c.d (all 0 = no lease yet) */
    uint32_t received;    /* bytes received for current upload */
    uint32_t total;       /* Content-Length of current upload */
    uint32_t last_err;    /* M1S_OTA_ERR_* of last failure */
} m1s_ext_direct_rsp_t;

typedef struct __attribute__((packed)) {
    uint8_t subcmd;
    uint8_t auto_connect;
    char    ssid[33];
    char    pwd[65];
} m1s_ext_wifi_save_req_t;

typedef struct __attribute__((packed)) {
    uint8_t subcmd;
    uint8_t status;       /* 0 = OK, non-zero = error */
    uint8_t wifi_valid;
    uint8_t auto_connect;
    char    ssid[33];
    char    pwd[65];
} m1s_ext_wifi_get_rsp_t;

typedef struct __attribute__((packed)) {
    uint8_t subcmd;
    uint8_t status;       /* 0 = OK */
} m1s_ext_simple_rsp_t;

typedef struct __attribute__((packed)) {
    uint8_t  subcmd;
    uint8_t  status;
    uint8_t  ota_state;
    uint8_t  wifi_valid;
    uint32_t ota_psram_base;
    uint32_t ota_psram_size;
    uint32_t ota_flash_base;
    uint32_t para_seq;
    char     fw_version[32];
} m1s_ext_info_rsp_t;

int  m1s_para_init(void);
const m1s_para_t *m1s_para_get(void);

/* Upsert by SSID (newest preferred). Returns 0 on success. */
int  m1s_para_save_wifi(const char *ssid, const char *pwd, uint8_t auto_connect);
/* Clear all Wi-Fi profiles. */
int  m1s_para_delete_wifi(void);
int  m1s_para_set_ota_state(uint8_t state, uint32_t img_len, uint32_t img_crc32, uint32_t target_addr);

/* Helpers for auto-connect / XRAM */
int  m1s_para_wifi_count(void);
int  m1s_para_has_auto_wifi(void);
/* Find profile by SSID; returns index >=0 or -1. Copies pwd if non-NULL. */
int  m1s_para_wifi_find(const char *ssid, char *pwd_out, size_t pwd_cap, uint8_t *auto_out);
/* Index of first auto-connect profile, or -1. */
int  m1s_para_wifi_first_auto(void);
const m1s_wifi_profile_t *m1s_para_wifi_at(int idx);

uint32_t m1s_crc32_calc(uint32_t crc, const uint8_t *data, uint32_t len);

#endif /* __M1S_PARA_H__ */
