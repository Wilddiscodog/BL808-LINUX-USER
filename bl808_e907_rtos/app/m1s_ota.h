#ifndef __M1S_OTA_H__
#define __M1S_OTA_H__

#include <stdint.h>
#include <stdbool.h>
#include "m1s_para.h"

#define M1S_OTA_FLASH_MIN_ADDR   (0x001C0000U)
#define M1S_OTA_FLASH_MAX_END    (0x00FE0000U) /* Do not touch factory (0xFE0000) or para (0xFF0000) */
#define M1S_OTA_RESCUE_PORT      (8080)

typedef struct __attribute__((packed)) {
    uint8_t  subcmd;        /* M1S_EXT_OTA_START */
    uint8_t  flags;         /* bit0: auto reboot (default 1) */
    uint16_t reserved;
    uint32_t psram_addr;    /* 0x53200000 */
    uint32_t flash_addr;    /* 0x00120000 */
    uint32_t img_len;       /* bytes */
    uint32_t img_crc32;     /* IEEE CRC32 */
} m1s_ext_ota_start_req_t;

typedef struct __attribute__((packed)) {
    uint8_t  subcmd;
    uint8_t  status;        /* 0 = OK */
    uint8_t  ota_state;
    uint8_t  progress;      /* 0..100 */
    uint32_t last_err;
} m1s_ext_ota_rsp_t;

typedef enum {
    M1S_OTA_ERR_NONE         = 0,
    M1S_OTA_ERR_BUSY         = 1,
    M1S_OTA_ERR_PARAM        = 2,
    M1S_OTA_ERR_MAGIC        = 3,
    M1S_OTA_ERR_CRC_PSRAM    = 4,
    M1S_OTA_ERR_ERASE        = 5,
    M1S_OTA_ERR_WRITE        = 6,
    M1S_OTA_ERR_CRC_VERIFY   = 7,
    M1S_OTA_ERR_TASK         = 8,
    M1S_OTA_ERR_NOT_CONNECTED = 9, /* direct mode: E907 STA not associated */
    M1S_OTA_ERR_UPLOAD        = 10, /* direct mode: upload aborted / timed out */
} m1s_ota_err_t;

bool m1s_ota_is_rescue_needed(void);
void m1s_ota_enter_rescue_mode(void);
void m1s_ota_start_rescue_server(void);
void m1s_ota_cli_init(void);

int  m1s_ota_handle_start(const m1s_ext_ota_start_req_t *req, m1s_ext_ota_rsp_t *rsp);
void m1s_ota_handle_status(m1s_ext_ota_rsp_t *rsp);

/* Direct OTA: E907 receives whole_img_d0.bin itself over Wi-Fi (no Linux forwarding) */
int  m1s_ota_direct_enter(m1s_ext_direct_rsp_t *rsp);
void m1s_ota_direct_status(m1s_ext_direct_rsp_t *rsp);
int  m1s_ota_direct_cancel(m1s_ext_direct_rsp_t *rsp);

#endif /* __M1S_OTA_H__ */
