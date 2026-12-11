#include "m1s_para.h"
#include "m1s_ota.h"

#include <stdio.h>
#include <string.h>
#include <FreeRTOS.h>
#include <semphr.h>
#include <bl_flash.h>

static m1s_para_t g_para;
static int g_active_slot = -1; /* 0 = Slot A, 1 = Slot B, -1 = none */
static SemaphoreHandle_t g_para_mutex = NULL;

uint32_t m1s_crc32_calc(uint32_t crc, const uint8_t *data, uint32_t len)
{
    uint32_t c = ~crc;
    for (uint32_t i = 0; i < len; i++) {
        c ^= data[i];
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(c & 1U)));
        }
    }
    return ~c;
}

static bool para_is_valid(const m1s_para_t *p)
{
    if (p->magic != M1S_PARA_MAGIC || p->version != M1S_PARA_VERSION) {
        return false;
    }
    uint32_t expect = m1s_crc32_calc(0, (const uint8_t *)p, sizeof(m1s_para_t) - sizeof(uint32_t));
    return (expect == p->crc32);
}

static int para_commit_locked(void)
{
    int next_slot = (g_active_slot == 0) ? 1 : 0;
    uint32_t addr = (next_slot == 0) ? M1S_PARA_SLOT_A_ADDR : M1S_PARA_SLOT_B_ADDR;

    g_para.magic = M1S_PARA_MAGIC;
    g_para.version = M1S_PARA_VERSION;
    g_para.seq++;
    g_para.wifi_ssid[sizeof(g_para.wifi_ssid) - 1] = '\0';
    g_para.wifi_pwd[sizeof(g_para.wifi_pwd) - 1] = '\0';
    g_para.crc32 = m1s_crc32_calc(0, (const uint8_t *)&g_para, sizeof(m1s_para_t) - sizeof(uint32_t));

    if (bl_flash_erase(addr, M1S_PARA_SECTOR_SIZE) != 0) {
        printf("[PARA] erase 0x%08lx failed\r\n", (unsigned long)addr);
        return -1;
    }
    if (bl_flash_write(addr, (uint8_t *)&g_para, sizeof(m1s_para_t)) != 0) {
        printf("[PARA] write 0x%08lx failed\r\n", (unsigned long)addr);
        return -1;
    }

    m1s_para_t verify;
    memset(&verify, 0, sizeof(verify));
    if (bl_flash_read(addr, (uint8_t *)&verify, sizeof(verify)) != 0 ||
        memcmp(&verify, &g_para, sizeof(m1s_para_t)) != 0) {
        printf("[PARA] verify 0x%08lx failed\r\n", (unsigned long)addr);
        return -1;
    }

    g_active_slot = next_slot;
    printf("[PARA] committed slot %c (0x%08lx) seq=%lu wifi_valid=%u ssid='%s'\r\n",
           next_slot == 0 ? 'A' : 'B', (unsigned long)addr,
           (unsigned long)g_para.seq, g_para.wifi_valid,
           g_para.wifi_valid ? g_para.wifi_ssid : "");
    return 0;
}

int m1s_para_init(void)
{
    m1s_para_t slot_a, slot_b;
    bool valid_a = false, valid_b = false;

    if (!g_para_mutex) {
        g_para_mutex = xSemaphoreCreateMutex();
    }

    memset(&slot_a, 0, sizeof(slot_a));
    memset(&slot_b, 0, sizeof(slot_b));
    memset(&g_para, 0, sizeof(g_para));

    if (bl_flash_read(M1S_PARA_SLOT_A_ADDR, (uint8_t *)&slot_a, sizeof(slot_a)) == 0) {
        valid_a = para_is_valid(&slot_a);
    }
    if (bl_flash_read(M1S_PARA_SLOT_B_ADDR, (uint8_t *)&slot_b, sizeof(slot_b)) == 0) {
        valid_b = para_is_valid(&slot_b);
    }

    if (valid_a && valid_b) {
        if ((int32_t)(slot_b.seq - slot_a.seq) > 0) {
            g_para = slot_b;
            g_active_slot = 1;
        } else {
            g_para = slot_a;
            g_active_slot = 0;
        }
    } else if (valid_a) {
        g_para = slot_a;
        g_active_slot = 0;
    } else if (valid_b) {
        g_para = slot_b;
        g_active_slot = 1;
    } else {
        g_para.magic = M1S_PARA_MAGIC;
        g_para.version = M1S_PARA_VERSION;
        g_para.seq = 0;
        g_para.wifi_valid = 0;
        g_para.auto_connect = 1;
        g_para.ota_state = M1S_OTA_STATE_IDLE;
        g_active_slot = -1;
    }

    g_para.wifi_ssid[sizeof(g_para.wifi_ssid) - 1] = '\0';
    g_para.wifi_pwd[sizeof(g_para.wifi_pwd) - 1] = '\0';

    printf("[PARA] init: slot=%c seq=%lu wifi_valid=%u auto=%u ssid='%s' ota_state=%u\r\n",
           g_active_slot < 0 ? '-' : (g_active_slot == 0 ? 'A' : 'B'),
           (unsigned long)g_para.seq, g_para.wifi_valid, g_para.auto_connect,
           g_para.wifi_valid ? g_para.wifi_ssid : "", g_para.ota_state);
    return 0;
}

const m1s_para_t *m1s_para_get(void)
{
    return &g_para;
}

int m1s_para_save_wifi(const char *ssid, const char *pwd, uint8_t auto_connect)
{
    int ret;
    if (!ssid || ssid[0] == '\0') {
        return -1;
    }
    if (g_para_mutex) xSemaphoreTake(g_para_mutex, portMAX_DELAY);

    g_para.wifi_valid = 1;
    g_para.auto_connect = auto_connect ? 1 : 0;
    memset(g_para.wifi_ssid, 0, sizeof(g_para.wifi_ssid));
    memset(g_para.wifi_pwd, 0, sizeof(g_para.wifi_pwd));
    strncpy(g_para.wifi_ssid, ssid, sizeof(g_para.wifi_ssid) - 1);
    if (pwd) {
        strncpy(g_para.wifi_pwd, pwd, sizeof(g_para.wifi_pwd) - 1);
    }
    ret = para_commit_locked();

    if (g_para_mutex) xSemaphoreGive(g_para_mutex);
    return ret;
}

int m1s_para_delete_wifi(void)
{
    int ret;
    if (g_para_mutex) xSemaphoreTake(g_para_mutex, portMAX_DELAY);

    g_para.wifi_valid = 0;
    g_para.auto_connect = 0;
    memset(g_para.wifi_ssid, 0, sizeof(g_para.wifi_ssid));
    memset(g_para.wifi_pwd, 0, sizeof(g_para.wifi_pwd));
    ret = para_commit_locked();

    if (g_para_mutex) xSemaphoreGive(g_para_mutex);
    return ret;
}

int m1s_para_set_ota_state(uint8_t state, uint32_t img_len, uint32_t img_crc32, uint32_t target_addr)
{
    int ret;
    if (g_para_mutex) xSemaphoreTake(g_para_mutex, portMAX_DELAY);

    g_para.ota_state = state;
    g_para.ota_img_len = img_len;
    g_para.ota_img_crc32 = img_crc32;
    g_para.ota_target_addr = target_addr;
    ret = para_commit_locked();

    if (g_para_mutex) xSemaphoreGive(g_para_mutex);
    return ret;
}

/* Hook called by rnm_server_cmd_handler.c for BF1B_CMD_USER_EXT */
int rnm_user_ext_cb(const uint8_t *req, uint16_t req_len, uint8_t *rsp, uint16_t *rsp_len)
{
    if (!req || req_len < 1 || !rsp || !rsp_len) {
        return -1;
    }

    uint8_t subcmd = req[0];
    switch (subcmd) {
    case M1S_EXT_WIFI_SAVE: {
        m1s_ext_simple_rsp_t *out = (m1s_ext_simple_rsp_t *)rsp;
        out->subcmd = subcmd;
        if (req_len < sizeof(m1s_ext_wifi_save_req_t)) {
            out->status = 1;
        } else {
            const m1s_ext_wifi_save_req_t *in = (const m1s_ext_wifi_save_req_t *)req;
            char ssid[33];
            char pwd[65];
            memcpy(ssid, in->ssid, 32);
            ssid[32] = '\0';
            memcpy(pwd, in->pwd, 64);
            pwd[64] = '\0';
            out->status = (m1s_para_save_wifi(ssid, pwd, in->auto_connect) == 0) ? 0 : 2;
        }
        *rsp_len = sizeof(*out);
        return 0;
    }
    case M1S_EXT_WIFI_GET: {
        m1s_ext_wifi_get_rsp_t *out = (m1s_ext_wifi_get_rsp_t *)rsp;
        memset(out, 0, sizeof(*out));
        out->subcmd = subcmd;
        out->status = 0;
        if (g_para_mutex) xSemaphoreTake(g_para_mutex, portMAX_DELAY);
        out->wifi_valid = g_para.wifi_valid;
        out->auto_connect = g_para.auto_connect;
        if (g_para.wifi_valid) {
            strncpy(out->ssid, g_para.wifi_ssid, sizeof(out->ssid) - 1);
            strncpy(out->pwd, g_para.wifi_pwd, sizeof(out->pwd) - 1);
        }
        if (g_para_mutex) xSemaphoreGive(g_para_mutex);
        *rsp_len = sizeof(*out);
        return 0;
    }
    case M1S_EXT_WIFI_DELETE: {
        m1s_ext_simple_rsp_t *out = (m1s_ext_simple_rsp_t *)rsp;
        out->subcmd = subcmd;
        out->status = (m1s_para_delete_wifi() == 0) ? 0 : 1;
        *rsp_len = sizeof(*out);
        return 0;
    }
    case M1S_EXT_OTA_START: {
        m1s_ext_ota_rsp_t *out = (m1s_ext_ota_rsp_t *)rsp;
        if (req_len < sizeof(m1s_ext_ota_start_req_t)) {
            memset(out, 0, sizeof(*out));
            out->subcmd = subcmd;
            out->status = M1S_OTA_ERR_PARAM;
            out->last_err = M1S_OTA_ERR_PARAM;
        } else {
            m1s_ota_handle_start((const m1s_ext_ota_start_req_t *)req, out);
        }
        *rsp_len = sizeof(*out);
        return 0;
    }
    case M1S_EXT_OTA_STATUS: {
        m1s_ext_ota_rsp_t *out = (m1s_ext_ota_rsp_t *)rsp;
        m1s_ota_handle_status(out);
        *rsp_len = sizeof(*out);
        return 0;
    }
    case M1S_EXT_OTA_DIRECT_ENTER: {
        m1s_ota_direct_enter((m1s_ext_direct_rsp_t *)rsp);
        *rsp_len = sizeof(m1s_ext_direct_rsp_t);
        return 0;
    }
    case M1S_EXT_OTA_DIRECT_STATUS: {
        m1s_ota_direct_status((m1s_ext_direct_rsp_t *)rsp);
        *rsp_len = sizeof(m1s_ext_direct_rsp_t);
        return 0;
    }
    case M1S_EXT_OTA_DIRECT_CANCEL: {
        m1s_ota_direct_cancel((m1s_ext_direct_rsp_t *)rsp);
        *rsp_len = sizeof(m1s_ext_direct_rsp_t);
        return 0;
    }
    case M1S_EXT_GET_INFO: {
        m1s_ext_info_rsp_t *out = (m1s_ext_info_rsp_t *)rsp;
        memset(out, 0, sizeof(*out));
        out->subcmd = subcmd;
        out->status = 0;
        out->ota_state = g_para.ota_state;
        out->wifi_valid = g_para.wifi_valid;
        out->ota_psram_base = M1S_OTA_PSRAM_BASE;
        out->ota_psram_size = M1S_OTA_PSRAM_SIZE;
        out->ota_flash_base = M1S_OTA_FLASH_MEDIA;
        out->para_seq = g_para.seq;
        strncpy(out->fw_version, M1S_E907_FW_VERSION, sizeof(out->fw_version) - 1);
        *rsp_len = sizeof(*out);
        return 0;
    }
    default: {
        m1s_ext_simple_rsp_t *out = (m1s_ext_simple_rsp_t *)rsp;
        out->subcmd = subcmd;
        out->status = 0xFE; /* unsupported subcmd */
        *rsp_len = sizeof(*out);
        return 0;
    }
    }
}
