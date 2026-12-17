#ifndef M1S_XRAM_CTL_H
#define M1S_XRAM_CTL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define M1S_C906_FW_VERSION "1.0.0"

/* Must match E907 m1s_para.h sub-commands and structs */
typedef enum {
    M1S_EXT_WIFI_SAVE   = 0x01,
    M1S_EXT_WIFI_GET    = 0x02,
    M1S_EXT_WIFI_DELETE = 0x03,
    M1S_EXT_OTA_START   = 0x10,
    M1S_EXT_OTA_STATUS  = 0x11,
    M1S_EXT_OTA_DIRECT_ENTER  = 0x12,
    M1S_EXT_OTA_DIRECT_STATUS = 0x13,
    M1S_EXT_OTA_DIRECT_CANCEL = 0x14,
    M1S_EXT_GET_INFO    = 0x20,
} m1s_ext_subcmd_t;

/* Direct-mode phases (must match E907 m1s_para.h) */
enum {
    M1S_DIRECT_PHASE_IDLE      = 0,
    M1S_DIRECT_PHASE_NET_WAIT  = 1,
    M1S_DIRECT_PHASE_LISTENING = 2,
    M1S_DIRECT_PHASE_RECEIVING = 3,
    M1S_DIRECT_PHASE_VERIFYING = 4,
    M1S_DIRECT_PHASE_FLASHING  = 5,
    M1S_DIRECT_PHASE_ERROR     = 6,
};

/* Direct-mode status (must match E907 m1s_para.h m1s_ext_direct_rsp_t) */
typedef struct __attribute__((packed)) {
    uint8_t  subcmd;
    uint8_t  status;      /* 0 = OK, else E907 M1S_OTA_ERR_* */
    uint8_t  phase;
    uint8_t  progress;    /* 0..100 */
    uint8_t  ip[4];       /* E907 Wi-Fi IPv4, all 0 = no lease yet */
    uint32_t received;
    uint32_t total;
    uint32_t last_err;
} m1s_ext_direct_rsp_t;

typedef struct __attribute__((packed)) {
    uint8_t subcmd;
    uint8_t auto_connect;
    char    ssid[33];
    char    pwd[65];
} m1s_ext_wifi_save_req_t;

typedef struct __attribute__((packed)) {
    uint8_t subcmd;
    uint8_t status;
    uint8_t wifi_valid;
    uint8_t auto_connect;
    char    ssid[33];
    char    pwd[65];
} m1s_ext_wifi_get_rsp_t;

typedef struct __attribute__((packed)) {
    uint8_t subcmd;
    uint8_t status;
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

/* Phase 3 OTA request/response payloads */
typedef struct __attribute__((packed)) {
    uint8_t  subcmd;        /* M1S_EXT_OTA_START */
    uint8_t  flags;         /* bit0: auto reboot after verify */
    uint16_t reserved;
    uint32_t psram_addr;    /* e.g. 0x53200000 */
    uint32_t flash_addr;    /* e.g. 0x00120000 */
    uint32_t img_len;       /* bytes */
    uint32_t img_crc32;     /* IEEE CRC32 */
} m1s_ext_ota_start_req_t;

typedef struct __attribute__((packed)) {
    uint8_t  subcmd;
    uint8_t  status;        /* 0 = accepted/ok, non-zero = error code */
    uint8_t  ota_state;
    uint8_t  progress;      /* 0..100 */
    uint32_t last_err;
} m1s_ext_ota_rsp_t;

/* Low-level BF1B_CMD_USER_EXT transaction over xram_net NETLINK_USERSOCK */
int m1s_xram_user_ext(const void *req, size_t req_len,
                      void *rsp, size_t *rsp_len, int timeout_ms);

/* Query live STA association (SSID/RSSI) via BF1B_CMD_STA_GET_LINK_STATUS. */
int m1s_xram_get_sta_ssid(char *ssid, size_t ssid_len, int *rssi_out);

/* Convenience helpers */
int m1s_xram_wifi_save(const char *ssid, const char *pwd, uint8_t auto_connect);
int m1s_xram_wifi_get(bool *valid, bool *auto_connect,
                      char *ssid, size_t ssid_len,
                      char *pwd, size_t pwd_len);
int m1s_xram_wifi_delete(void);
int m1s_xram_get_info(m1s_ext_info_rsp_t *out);
int m1s_xram_ota_start(uint32_t psram_addr, uint32_t flash_addr,
                       uint32_t img_len, uint32_t img_crc32, uint8_t flags,
                       m1s_ext_ota_rsp_t *rsp_out);
int m1s_xram_ota_status(m1s_ext_ota_rsp_t *rsp_out);

/* Direct OTA: E907 takes over Wi-Fi and receives the image on :8080 (Linux network is bypassed).
 * Return: 0 = OK, -1 = XRAM transport failure, >0 = E907 status code (see M1S_OTA_ERR_*). */
int m1s_xram_direct_enter(m1s_ext_direct_rsp_t *out);
int m1s_xram_direct_status(m1s_ext_direct_rsp_t *out);
int m1s_xram_direct_cancel(m1s_ext_direct_rsp_t *out);

/* Read C906 (Linux) firmware version (/etc/m1s_version or compile-time fallback) */
void m1s_get_c906_version(char *buf, size_t len);

/* Non-blocking cached E907 version query for UI thread (queries once in background thread) */
void m1s_get_e907_version_cached(char *buf, size_t len);

#endif /* M1S_XRAM_CTL_H */
