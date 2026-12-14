#include "m1s_ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <FreeRTOS.h>
#include <task.h>
#include <cli.h>
#include <bl_flash.h>
#include <bl808_glb.h>
#include <core_rv32.h>
#include <hal_sys.h>
#include <hal_boot2.h>
#include <utils_sha256.h>
#include <boot_cpu0.h>
#include <wifi_mgmr_ext.h>
#include <xram_net.h>
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <lwip/netif.h>
#include <lwip/netifapi.h>

/* wifi_netif.c: start lwIP DHCP client on the STA netif (tracks dhcp_started) */
int wifi_netif_dhcp_start(struct netif *netif);

typedef struct {
    uint32_t psram_addr;
    uint32_t flash_addr;
    uint32_t img_len;
    uint32_t img_crc32;
    uint8_t  auto_reboot;
} ota_job_t;

static volatile uint8_t  g_ota_busy     = 0;
static volatile uint8_t  g_ota_progress = 0;
static volatile uint32_t g_ota_last_err = M1S_OTA_ERR_NONE;
static volatile bool     g_rescue_mode  = false;
static volatile bool     g_rescue_srv_started = false;
static ota_job_t         g_job;

/* Direct mode state. g_direct_active = XRAM Wi-Fi forwarding is detached and
 * E907 lwIP owns the STA netif; the HTTP rescue server on :8080 receives the image. */
static volatile bool     g_direct_active = false;
static volatile uint8_t  g_direct_phase  = M1S_DIRECT_PHASE_IDLE;
static volatile uint32_t g_direct_recvd  = 0;
static volatile uint32_t g_direct_total  = 0;

static int ota_validate_image_magic(uint32_t psram_addr, uint32_t flash_addr, uint32_t img_len)
{
    /* Only enforce whole_img_d0.bin layout checks when flashing the media partition @ 0x230000 */
    if (flash_addr != M1S_OTA_FLASH_MEDIA) {
        return 0;
    }
    if (img_len <= 0x500004U) {
        printf("[OTA] image too small for whole_img_d0.bin (%lu bytes)\r\n", (unsigned long)img_len);
        return -1;
    }
    const uint8_t *base = (const uint8_t *)(uintptr_t)psram_addr;
    /* +0x10000: FDT magic 0xD0 0x0D 0xFE 0xED */
    if (base[0x10000] != 0xD0 || base[0x10001] != 0x0D ||
        base[0x10002] != 0xFE || base[0x10003] != 0xED) {
        printf("[OTA] invalid DTB magic at +0x10000: %02x %02x %02x %02x\r\n",
               base[0x10000], base[0x10001], base[0x10002], base[0x10003]);
        return -1;
    }
    /* +0x30000: Kernel LZ4 magic 0x04 0x22 0x4D 0x18 */
    if (base[0x30000] != 0x04 || base[0x30001] != 0x22 ||
        base[0x30002] != 0x4D || base[0x30003] != 0x18) {
        printf("[OTA] invalid Kernel LZ4 magic at +0x30000: %02x %02x %02x %02x\r\n",
               base[0x30000], base[0x30001], base[0x30002], base[0x30003]);
        return -1;
    }
    /* +0x500000: Rootfs LZ4 magic 0x04 0x22 0x4D 0x18 */
    if (base[0x500000] != 0x04 || base[0x500001] != 0x22 ||
        base[0x500002] != 0x4D || base[0x500003] != 0x18) {
        printf("[OTA] invalid Rootfs LZ4 magic at +0x500000: %02x %02x %02x %02x\r\n",
               base[0x500000], base[0x500001], base[0x500002], base[0x500003]);
        return -1;
    }
    return 0;
}

static int ota_flash_core(const ota_job_t *job)
{
    static uint8_t verify_buf[4096];
    const uint32_t block_size = 64U * 1024U;

    printf("[OTA] Mark para ota_state=WRITING (len=%lu crc=0x%08lx target=0x%08lx)\r\n",
           (unsigned long)job->img_len, (unsigned long)job->img_crc32, (unsigned long)job->flash_addr);
    m1s_para_set_ota_state(M1S_OTA_STATE_WRITING, job->img_len, job->img_crc32, job->flash_addr);

    /* Halt C906 D0 completely so nothing touches XIP Flash while E907 erases/programs */
    printf("[OTA] Halting C906 D0...\r\n");
    hal_halt_cpu0();
    vTaskDelay(50);

    uint32_t written = 0;
    uint32_t last_pct = 999;
    while (written < job->img_len) {
        uint32_t remain = job->img_len - written;
        uint32_t chunk = (remain > block_size) ? block_size : remain;
        uint32_t erase_len = (chunk + 4095U) & ~4095U;
        uint32_t dst_addr = job->flash_addr + written;
        uint8_t *src_ptr = (uint8_t *)(uintptr_t)(job->psram_addr + written);

        if (bl_flash_erase(dst_addr, erase_len) != 0) {
            printf("[OTA] ERROR: flash erase failed @ 0x%08lx\r\n", (unsigned long)dst_addr);
            g_ota_last_err = M1S_OTA_ERR_ERASE;
            m1s_para_set_ota_state(M1S_OTA_STATE_FAIL_RESCUE, job->img_len, job->img_crc32, job->flash_addr);
            return -1;
        }
        if (bl_flash_write(dst_addr, src_ptr, chunk) != 0) {
            printf("[OTA] ERROR: flash write failed @ 0x%08lx\r\n", (unsigned long)dst_addr);
            g_ota_last_err = M1S_OTA_ERR_WRITE;
            m1s_para_set_ota_state(M1S_OTA_STATE_FAIL_RESCUE, job->img_len, job->img_crc32, job->flash_addr);
            return -1;
        }

        written += chunk;
        uint32_t pct = (uint32_t)(((uint64_t)written * 85ULL) / job->img_len);
        g_ota_progress = (uint8_t)pct;
        if (pct / 5 != last_pct / 5 || written == job->img_len) {
            last_pct = pct;
            printf("[OTA] Flashing: %lu%% (%lu / %lu bytes)\r\n",
                   (unsigned long)pct, (unsigned long)written, (unsigned long)job->img_len);
        }
        vTaskDelay(1);
    }

    /* Full read-back CRC32 verification */
    printf("[OTA] Verifying Flash read-back CRC32...\r\n");
    uint32_t calc_crc = 0;
    uint32_t checked = 0;
    while (checked < job->img_len) {
        uint32_t remain = job->img_len - checked;
        uint32_t chunk = (remain > sizeof(verify_buf)) ? sizeof(verify_buf) : remain;
        if (bl_flash_read(job->flash_addr + checked, verify_buf, chunk) != 0) {
            printf("[OTA] ERROR: flash read failed @ 0x%08lx\r\n", (unsigned long)(job->flash_addr + checked));
            g_ota_last_err = M1S_OTA_ERR_CRC_VERIFY;
            m1s_para_set_ota_state(M1S_OTA_STATE_FAIL_RESCUE, job->img_len, job->img_crc32, job->flash_addr);
            return -1;
        }
        calc_crc = m1s_crc32_calc(calc_crc, verify_buf, chunk);
        checked += chunk;
        g_ota_progress = (uint8_t)(85U + (uint32_t)(((uint64_t)checked * 15ULL) / job->img_len));
    }

    if (calc_crc != job->img_crc32) {
        printf("[OTA] ERROR: Flash verify CRC mismatch! expect=0x%08lx actual=0x%08lx\r\n",
               (unsigned long)job->img_crc32, (unsigned long)calc_crc);
        g_ota_last_err = M1S_OTA_ERR_CRC_VERIFY;
        m1s_para_set_ota_state(M1S_OTA_STATE_FAIL_RESCUE, job->img_len, job->img_crc32, job->flash_addr);
        return -1;
    }

    g_ota_progress = 100;
    g_ota_last_err = M1S_OTA_ERR_NONE;
    m1s_para_set_ota_state(M1S_OTA_STATE_IDLE, 0, 0, 0);
    printf("[OTA] Flash verify PASSED (CRC32=0x%08lx)! OTA Complete!\r\n", (unsigned long)calc_crc);
    return 0;
}

static void ota_flash_task(void *arg)
{
    (void)arg;
    /* Allow XRAM ACK response to flush back to Linux before halting D0 */
    vTaskDelay(350);

    int rc = ota_flash_core(&g_job);
    g_ota_busy = 0;

    if (rc == 0 && g_job.auto_reboot) {
        printf("[OTA] Triggering full SoC POR reset in 300ms...\r\n");
        vTaskDelay(300);
        GLB_SW_POR_Reset();
        while (1) {
            vTaskDelay(1000);
        }
    } else if (rc != 0) {
        printf("[OTA] Entering rescue mode after flash failure...\r\n");
        m1s_ota_enter_rescue_mode();
        m1s_ota_start_rescue_server();
    }

    vTaskDelete(NULL);
}

int m1s_ota_handle_start(const m1s_ext_ota_start_req_t *req, m1s_ext_ota_rsp_t *rsp)
{
    memset(rsp, 0, sizeof(*rsp));
    rsp->subcmd = M1S_EXT_OTA_START;
    rsp->ota_state = m1s_para_get()->ota_state;
    rsp->progress = g_ota_progress;

    if (g_ota_busy) {
        rsp->status = M1S_OTA_ERR_BUSY;
        rsp->last_err = M1S_OTA_ERR_BUSY;
        return 0;
    }

    if (!req ||
        req->psram_addr != M1S_OTA_PSRAM_BASE ||
        req->img_len == 0 ||
        req->img_len > M1S_OTA_PSRAM_SIZE ||
        (req->flash_addr & 4095U) != 0 ||
        req->flash_addr < M1S_OTA_FLASH_MIN_ADDR ||
        req->flash_addr + req->img_len > M1S_OTA_FLASH_MAX_END) {
        printf("[OTA] invalid start params: psram=0x%08lx flash=0x%08lx len=%lu\r\n",
               (unsigned long)(req ? req->psram_addr : 0),
               (unsigned long)(req ? req->flash_addr : 0),
               (unsigned long)(req ? req->img_len : 0));
        g_ota_last_err = M1S_OTA_ERR_PARAM;
        rsp->status = M1S_OTA_ERR_PARAM;
        rsp->last_err = M1S_OTA_ERR_PARAM;
        return 0;
    }

    /* Invalidate E907 D-Cache over the PSRAM staging region written by C906 Linux */
    csi_dcache_invalid_range((uint32_t *)(uintptr_t)req->psram_addr, (int32_t)req->img_len);

    if (ota_validate_image_magic(req->psram_addr, req->flash_addr, req->img_len) != 0) {
        g_ota_last_err = M1S_OTA_ERR_MAGIC;
        rsp->status = M1S_OTA_ERR_MAGIC;
        rsp->last_err = M1S_OTA_ERR_MAGIC;
        return 0;
    }

    uint32_t actual_crc = m1s_crc32_calc(0, (const uint8_t *)(uintptr_t)req->psram_addr, req->img_len);
    if (actual_crc != req->img_crc32) {
        printf("[OTA] PSRAM CRC32 mismatch! expect=0x%08lx actual=0x%08lx\r\n",
               (unsigned long)req->img_crc32, (unsigned long)actual_crc);
        g_ota_last_err = M1S_OTA_ERR_CRC_PSRAM;
        rsp->status = M1S_OTA_ERR_CRC_PSRAM;
        rsp->last_err = M1S_OTA_ERR_CRC_PSRAM;
        return 0;
    }

    printf("[OTA] PSRAM CRC32 verified OK (0x%08lx, %lu bytes). Scheduling flash task...\r\n",
           (unsigned long)actual_crc, (unsigned long)req->img_len);

    g_job.psram_addr  = req->psram_addr;
    g_job.flash_addr  = req->flash_addr;
    g_job.img_len     = req->img_len;
    g_job.img_crc32   = req->img_crc32;
    g_job.auto_reboot = (req->flags & 0x01) ? 1 : 0;

    g_ota_busy = 1;
    g_ota_progress = 1;
    g_ota_last_err = M1S_OTA_ERR_NONE;

    if (xTaskCreate(ota_flash_task, "m1s_ota", 2048, NULL, 20, NULL) != pdPASS) {
        g_ota_busy = 0;
        g_ota_last_err = M1S_OTA_ERR_TASK;
        rsp->status = M1S_OTA_ERR_TASK;
        rsp->last_err = M1S_OTA_ERR_TASK;
        return 0;
    }

    rsp->status = 0;
    rsp->ota_state = M1S_OTA_STATE_WRITING;
    rsp->progress = 1;
    rsp->last_err = 0;
    return 0;
}

void m1s_ota_handle_status(m1s_ext_ota_rsp_t *rsp)
{
    memset(rsp, 0, sizeof(*rsp));
    rsp->subcmd = M1S_EXT_OTA_STATUS;
    rsp->status = 0;
    rsp->ota_state = m1s_para_get()->ota_state;
    rsp->progress = g_ota_progress;
    rsp->last_err = g_ota_last_err;
}

bool m1s_ota_is_rescue_needed(void)
{
    uint8_t st = m1s_para_get()->ota_state;
    return (st == M1S_OTA_STATE_WRITING || st == M1S_OTA_STATE_FAIL_RESCUE);
}

void m1s_ota_enter_rescue_mode(void)
{
    g_rescue_mode = true;
}

/* ---------------- Direct OTA mode (E907 receives over its own Wi-Fi) ---------------- */

static void direct_fail(uint32_t err)
{
    g_ota_last_err = err;
    g_direct_phase = M1S_DIRECT_PHASE_ERROR;
    printf("[OTA-DIRECT] upload failed, err=%lu\r\n", (unsigned long)err);
}

static bool direct_ip_valid(const struct netif *n)
{
    return n && !ip4_addr_isany_val(*netif_ip4_addr(n));
}

/* Phase is derived from the netif while waiting for an upload; upload phases are set by the HTTP handler */
static uint8_t direct_phase_now(bool has_ip)
{
    if (!g_direct_active) {
        return M1S_DIRECT_PHASE_IDLE;
    }
    uint8_t p = g_direct_phase;
    if (p == M1S_DIRECT_PHASE_IDLE || p == M1S_DIRECT_PHASE_NET_WAIT || p == M1S_DIRECT_PHASE_LISTENING) {
        p = has_ip ? M1S_DIRECT_PHASE_LISTENING : M1S_DIRECT_PHASE_NET_WAIT;
        g_direct_phase = p;
    }
    return p;
}

static void direct_fill(m1s_ext_direct_rsp_t *rsp, uint8_t subcmd)
{
    struct netif *n = wifi_mgmr_sta_netif_get();
    bool has_ip = direct_ip_valid(n);

    memset(rsp, 0, sizeof(*rsp));
    rsp->subcmd = subcmd;
    if (has_ip) {
        memcpy(rsp->ip, &netif_ip4_addr(n)->addr, 4); /* network order = a.b.c.d */
    }

    uint8_t phase = direct_phase_now(has_ip);
    rsp->phase = phase;
    switch (phase) {
    case M1S_DIRECT_PHASE_RECEIVING:
        rsp->progress = (g_direct_total > 0) ? (uint8_t)((g_direct_recvd * 88U) / g_direct_total) : 0;
        break;
    case M1S_DIRECT_PHASE_VERIFYING:
        rsp->progress = 88;
        break;
    case M1S_DIRECT_PHASE_FLASHING:
        rsp->progress = g_ota_progress;
        break;
    default:
        rsp->progress = 0;
        break;
    }
    rsp->received = g_direct_recvd;
    rsp->total = g_direct_total;
    rsp->last_err = g_ota_last_err;
}

int m1s_ota_direct_enter(m1s_ext_direct_rsp_t *rsp)
{
    struct netif *n = wifi_mgmr_sta_netif_get();

    if (g_ota_busy || g_direct_phase == M1S_DIRECT_PHASE_FLASHING) {
        direct_fill(rsp, M1S_EXT_OTA_DIRECT_ENTER);
        rsp->status = M1S_OTA_ERR_BUSY;
        rsp->last_err = M1S_OTA_ERR_BUSY;
        return 0;
    }

    /* link_up on the STA netif == Wi-Fi associated (set/cleared by bl_rx.c) */
    if (!n || !netif_is_link_up(n)) {
        direct_fill(rsp, M1S_EXT_OTA_DIRECT_ENTER);
        rsp->status = M1S_OTA_ERR_NOT_CONNECTED;
        rsp->last_err = M1S_OTA_ERR_NOT_CONNECTED;
        return 0;
    }

    if (!g_direct_active) {
        /* Frames now go to E907 lwIP instead of the XRAM -> bleth0 path */
        xram_net_wifi_hooks_set(false);
        g_direct_active = true;
        g_direct_phase = M1S_DIRECT_PHASE_NET_WAIT;
        g_ota_last_err = M1S_OTA_ERR_NONE;
        printf("[OTA-DIRECT] Linux forwarding detached; E907 lwIP owns STA netif\r\n");
    }

    if (!netif_is_up(n)) {
        netifapi_netif_set_up(n);
    }
    if (!direct_ip_valid(n)) {
        wifi_netif_dhcp_start(n);
    }
    m1s_ota_start_rescue_server();

    direct_fill(rsp, M1S_EXT_OTA_DIRECT_ENTER);
    printf("[OTA-DIRECT] ready, phase=%u. Push to http://<E907 IP>:%d/ota\r\n",
           (unsigned)rsp->phase, M1S_OTA_RESCUE_PORT);
    return 0;
}

void m1s_ota_direct_status(m1s_ext_direct_rsp_t *rsp)
{
    direct_fill(rsp, M1S_EXT_OTA_DIRECT_STATUS);
}

int m1s_ota_direct_cancel(m1s_ext_direct_rsp_t *rsp)
{
    if (g_direct_phase == M1S_DIRECT_PHASE_FLASHING) {
        /* Flash write in progress: C906 is halted and cannot be safely resumed */
        direct_fill(rsp, M1S_EXT_OTA_DIRECT_CANCEL);
        rsp->status = M1S_OTA_ERR_BUSY;
        rsp->last_err = M1S_OTA_ERR_BUSY;
        return 0;
    }

    if (g_direct_active) {
        g_direct_active = false;
        /* Restore XRAM forwarding so Linux bleth0 gets Wi-Fi again */
        xram_net_wifi_hooks_set(true);
        printf("[OTA-DIRECT] Linux forwarding restored\r\n");
    }
    g_direct_phase = M1S_DIRECT_PHASE_IDLE;
    direct_fill(rsp, M1S_EXT_OTA_DIRECT_CANCEL);
    return 0;
}

/* Case-insensitive header lookup helper */
static const char *find_header_value(const char *hdrs, const char *key)
{
    size_t klen = strlen(key);
    const char *p = hdrs;
    while (*p) {
        if (strncasecmp(p, key, klen) == 0) {
            p += klen;
            while (*p == ' ' || *p == '\t') p++;
            return p;
        }
        const char *nl = strstr(p, "\r\n");
        if (!nl) break;
        p = nl + 2;
    }
    return NULL;
}

static void send_http_text(int cfd, int code, const char *status_text, const char *body)
{
    char resp[512];
    int n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: text/plain\r\n"
                     "Content-Length: %u\r\n"
                     "Connection: close\r\n\r\n%s",
                     code, status_text, (unsigned)strlen(body), body);
    if (n > 0) {
        send(cfd, resp, n, 0);
    }
}

/* BL808 Boot2 header offsets (verified from bl808_bsp_driver/hal_drv/inc/hal_boot2.h):
 *   0x00:  magic "BFNP" (0x504E4642)
 *   0x8C:  basic_cfg.img_len_cnt (uint32_t)
 *   0x90:  basic_cfg.hash[8]     (32-byte SHA-256 of image body)
 *   0x15C: crc32                 (CRC32 of bytes 0x00..0x15B, total header = 0x160) */
#define BFLB_BOOT_HDR_MAGIC       (0x504E4642U) /* "BFNP" */
#define BFLB_BOOT_HDR_SIZE        (4096U)
#define BFLB_BOOT_HDR_IMG_LEN_OFF (0x8CU)
#define BFLB_BOOT_HDR_HASH_OFF    (0x90U)
#define BFLB_BOOT_HDR_CRC_OFF     (0x15CU)

static int ota_flash_e907_ab(const uint8_t *psram_img, uint32_t img_len, char *err_msg, size_t err_cap)
{
    static uint8_t hdr_buf[BFLB_BOOT_HDR_SIZE];
    static uint8_t verify_buf[4096];
    HALPartition_Entry_Config ptEntry;

    hal_boot2_init();
    if (hal_boot2_get_active_entries(BOOT2_PARTITION_TYPE_FW, &ptEntry) != 0) {
        snprintf(err_msg, err_cap, "hal_boot2_get_active_entries(FW) failed\n");
        return -1;
    }

    uint8_t active_idx = ptEntry.activeIndex ? 1 : 0;
    uint8_t target_idx = active_idx ? 0 : 1;
    uint32_t active_addr = ptEntry.Address[active_idx];
    uint32_t target_addr = ptEntry.Address[target_idx];
    uint32_t target_size = ptEntry.maxLen[target_idx];

    if (target_addr == 0 || target_size < BFLB_BOOT_HDR_SIZE * 2) {
        snprintf(err_msg, err_cap,
                 "FW backup slot not configured (address1=0x%lx size1=0x%lx). "
                 "Flash A/B partition_cfg_16M_ota.toml first.\n",
                 (unsigned long)target_addr, (unsigned long)target_size);
        return -1;
    }

    bool has_hdr = (img_len > BFLB_BOOT_HDR_SIZE &&
                    psram_img[0] == 'B' && psram_img[1] == 'F' &&
                    psram_img[2] == 'N' && psram_img[3] == 'P');
    uint32_t total_len = has_hdr ? img_len : (img_len + BFLB_BOOT_HDR_SIZE);

    if (total_len > target_size) {
        snprintf(err_msg, err_cap,
                 "E907 image too large for slot %u (%lu > %lu bytes)\n",
                 (unsigned)target_idx, (unsigned long)total_len, (unsigned long)target_size);
        return -1;
    }

    printf("[OTA-E907] A/B upgrade: active=slot%u(0x%08lx) -> target=slot%u(0x%08lx, max=%lu B), has_hdr=%d\r\n",
           (unsigned)active_idx, (unsigned long)active_addr,
           (unsigned)target_idx, (unsigned long)target_addr,
           (unsigned long)target_size, has_hdr ? 1 : 0);

    if (!has_hdr) {
        /* Clone the active slot's 4KB Boot2 header and patch img_len, SHA-256, and header CRC32 */
        if (bl_flash_read(active_addr, hdr_buf, BFLB_BOOT_HDR_SIZE) != 0) {
            snprintf(err_msg, err_cap, "Failed to read active Boot2 header @ 0x%lx\n", (unsigned long)active_addr);
            return -1;
        }
        uint32_t magic = 0;
        memcpy(&magic, hdr_buf, 4);
        if (magic != BFLB_BOOT_HDR_MAGIC) {
            snprintf(err_msg, err_cap, "Active slot header magic invalid (0x%08lx)\n", (unsigned long)magic);
            return -1;
        }

        uint8_t sha[32];
        iot_sha256_context ctx;
        utils_sha256_init(&ctx);
        utils_sha256_starts(&ctx);
        utils_sha256_update(&ctx, psram_img, img_len);
        utils_sha256_finish(&ctx, sha);

        memcpy(hdr_buf + BFLB_BOOT_HDR_IMG_LEN_OFF, &img_len, 4);
        memcpy(hdr_buf + BFLB_BOOT_HDR_HASH_OFF, sha, 32);
        uint32_t hcrc = m1s_crc32_calc(0, hdr_buf, BFLB_BOOT_HDR_CRC_OFF);
        memcpy(hdr_buf + BFLB_BOOT_HDR_CRC_OFF, &hcrc, 4);
        printf("[OTA-E907] Patched Boot2 hdr: img_len=%lu crc32=0x%08lx\r\n",
               (unsigned long)img_len, (unsigned long)hcrc);
    }

    /* Halt C906 before touching SPI Flash */
    printf("[OTA-E907] Halting C906 D0...\r\n");
    hal_halt_cpu0();
    vTaskDelay(50);

    uint32_t erase_len = (total_len + 4095U) & ~4095U;
    printf("[OTA-E907] Erasing slot %u @ 0x%08lx (%lu bytes)...\r\n",
           (unsigned)target_idx, (unsigned long)target_addr, (unsigned long)erase_len);
    if (bl_flash_erase(target_addr, erase_len) != 0) {
        g_ota_last_err = M1S_OTA_ERR_ERASE;
        snprintf(err_msg, err_cap, "Flash erase failed @ 0x%lx\n", (unsigned long)target_addr);
        return -1;
    }

    uint32_t write_off = 0;
    uint32_t expect_crc = 0;
    if (!has_hdr) {
        if (bl_flash_write(target_addr, hdr_buf, BFLB_BOOT_HDR_SIZE) != 0) {
            g_ota_last_err = M1S_OTA_ERR_WRITE;
            snprintf(err_msg, err_cap, "Flash write header failed @ 0x%lx\n", (unsigned long)target_addr);
            return -1;
        }
        expect_crc = m1s_crc32_calc(expect_crc, hdr_buf, BFLB_BOOT_HDR_SIZE);
        write_off = BFLB_BOOT_HDR_SIZE;
    }

    uint32_t body_written = 0;
    while (body_written < img_len) {
        uint32_t remain = img_len - body_written;
        uint32_t chunk = (remain > 65536U) ? 65536U : remain;
        if (bl_flash_write(target_addr + write_off + body_written,
                           (uint8_t *)(psram_img + body_written), chunk) != 0) {
            g_ota_last_err = M1S_OTA_ERR_WRITE;
            snprintf(err_msg, err_cap, "Flash write body failed @ 0x%lx\n",
                     (unsigned long)(target_addr + write_off + body_written));
            return -1;
        }
        expect_crc = m1s_crc32_calc(expect_crc, psram_img + body_written, chunk);
        body_written += chunk;
        g_ota_progress = (uint8_t)(((uint64_t)body_written * 85ULL) / img_len);
        vTaskDelay(1);
    }

    /* Full read-back CRC32 verification */
    uint32_t actual_crc = 0;
    uint32_t checked = 0;
    while (checked < total_len) {
        uint32_t remain = total_len - checked;
        uint32_t chunk = (remain > sizeof(verify_buf)) ? sizeof(verify_buf) : remain;
        if (bl_flash_read(target_addr + checked, verify_buf, chunk) != 0) {
            g_ota_last_err = M1S_OTA_ERR_CRC_VERIFY;
            snprintf(err_msg, err_cap, "Flash read-back failed\n");
            return -1;
        }
        actual_crc = m1s_crc32_calc(actual_crc, verify_buf, chunk);
        checked += chunk;
        g_ota_progress = (uint8_t)(85U + (uint32_t)(((uint64_t)checked * 15ULL) / total_len));
    }

    if (actual_crc != expect_crc) {
        g_ota_last_err = M1S_OTA_ERR_CRC_VERIFY;
        snprintf(err_msg, err_cap, "Flash verify CRC mismatch (expect=0x%08lx actual=0x%08lx)\n",
                 (unsigned long)expect_crc, (unsigned long)actual_crc);
        return -1;
    }

    /* Atomically switch Boot2 active FW slot */
    ptEntry.len = total_len;
    if (hal_boot2_update_ptable(&ptEntry) != 0) {
        g_ota_last_err = M1S_OTA_ERR_WRITE;
        snprintf(err_msg, err_cap, "hal_boot2_update_ptable failed\n");
        return -1;
    }

    g_ota_progress = 100;
    g_ota_last_err = M1S_OTA_ERR_NONE;
    printf("[OTA-E907] Slot %u verified (CRC=0x%08lx) & activated! Rebooting...\r\n",
           (unsigned)target_idx, (unsigned long)actual_crc);
    return 0;
}

/* Upgrade web page served by E907 at http://<E907 IP>:8080/ (direct / rescue mode).
 * Supports both C906 Linux (POST /ota) and E907 A/B RTOS (POST /ota_e907). */
static const char OTA_WEB_PAGE[] =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>M1s E907 OTA Upgrade</title>"
    "<style>body{font-family:sans-serif;background:#0f172a;color:#f8fafc;max-width:560px;margin:40px auto;padding:20px}"
    ".card{background:#1e293b;border-radius:12px;padding:24px;border:1px solid #334155}"
    "select,input{margin-top:8px;font-size:15px}"
    "select{background:#0f172a;color:#f8fafc;border:1px solid #475569;padding:8px 10px;border-radius:6px;width:100%}"
    "button{background:#2563eb;color:#fff;border:none;padding:12px 24px;border-radius:8px;font-size:16px;cursor:pointer;margin-top:14px}"
    "button:disabled{background:#475569}"
    "progress{width:100%;height:22px;margin-top:16px}"
    "pre{white-space:pre-wrap;color:#cbd5e1}</style></head><body><div class='card'>"
    "<h2>M1s BL808 无线升级</h2>"
    "<p>E907 当前版本: <b>v" M1S_E907_FW_VERSION "</b>（支持升级与降级，无版本限制）</p>"
    "<label>升级目标：</label><select id='t'>"
    "<option value='/ota'>C906 Linux 固件 (whole_img_d0.bin -> Flash 0x230000)</option>"
    "<option value='/ota_e907'>E907 RTOS 固件 (e907_rtos_m0.bin -> A/B 双槽)</option>"
    "</select><br>"
    "<input type='file' id='f' accept='.bin'><br>"
    "<button id='b' onclick='go()'>开始升级</button>"
    "<progress id='p' value='0' max='100'></progress>"
    "<pre id='log'>等待选择文件</pre></div>"
    "<script>"
    "function go(){"
    "var f=document.getElementById('f').files[0];"
    "var ep=document.getElementById('t').value;"
    "var log=document.getElementById('log');var p=document.getElementById('p');"
    "if(!f){alert('请先选择固件文件 (.bin)');return;}"
    "if(ep=='/ota'&&f.size>12*1024*1024){alert('C906 固件超过 12 MB');return;}"
    "if(ep=='/ota_e907'&&f.size>1024*1024){alert('E907 固件超过 1 MB');return;}"
    "if(f.size==0){alert('文件为空');return;}"
    "var b=document.getElementById('b');b.disabled=true;"
    "var x=new XMLHttpRequest();x.open('POST',ep,true);"
    "x.upload.onprogress=function(e){if(e.lengthComputable){var pct=Math.round(e.loaded*100/e.total);"
    "p.value=pct;log.textContent=pct<100?'上传中 '+pct+'% ...':'上传完成，设备正在校验并写入 Flash，请勿断电...';}};"
    "x.onload=function(){log.textContent='HTTP '+x.status+'\\n'+x.responseText;"
    "if(x.status!=200)b.disabled=false;};"
    "x.onerror=function(){log.textContent='连接中断：若设备已开始写入 Flash，将自动重启；否则请重试';b.disabled=false;};"
    "x.send(f);}"
    "</script></body></html>";

static void send_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        int n = send(fd, buf, len, 0);
        if (n <= 0) return;
        buf += n;
        len -= (size_t)n;
    }
}

static void send_http_html(int cfd, const char *body)
{
    char hdr[192];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: text/html; charset=utf-8\r\n"
                     "Content-Length: %u\r\n"
                     "Connection: close\r\n\r\n",
                     (unsigned)strlen(body));
    if (n > 0) send_all(cfd, hdr, (size_t)n);
    send_all(cfd, body, strlen(body));
}

static void handle_rescue_client(int cfd)
{
    static char hdr_buf[2048];
    int hdr_used = 0;
    char *body_start = NULL;

    /* Short timeout while reading headers: the server is single-threaded, so an idle
     * pre-connected browser socket must not block the page for long. */
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    while (hdr_used < (int)sizeof(hdr_buf) - 1) {
        int n = recv(cfd, hdr_buf + hdr_used, sizeof(hdr_buf) - 1 - hdr_used, 0);
        if (n <= 0) return;
        hdr_used += n;
        hdr_buf[hdr_used] = '\0';
        body_start = strstr(hdr_buf, "\r\n\r\n");
        if (body_start) {
            body_start += 4;
            break;
        }
    }
    if (!body_start) {
        send_http_text(cfd, 400, "Bad Request", "Malformed HTTP header\n");
        return;
    }

    if (strncmp(hdr_buf, "GET / ", 6) == 0 || strncmp(hdr_buf, "GET /index.html ", 16) == 0) {
        send_http_html(cfd, OTA_WEB_PAGE);
        return;
    }
    if (strncmp(hdr_buf, "GET ", 4) == 0) {
        send_http_text(cfd, 404, "Not Found", "Open http://<E907 IP>:8080/ for the upgrade page\n");
        return;
    }

    bool is_e907 = (strncmp(hdr_buf, "POST /ota_e907", 14) == 0);
    bool is_c906 = (!is_e907 && strncmp(hdr_buf, "POST /ota", 9) == 0);
    if (!is_e907 && !is_c906) {
        send_http_text(cfd, 404, "Not Found", "Use POST /ota (C906) or POST /ota_e907 (E907 A/B)\n");
        return;
    }

    const char *cl_str = find_header_value(hdr_buf, "Content-Length:");
    if (!cl_str) {
        direct_fail(M1S_OTA_ERR_PARAM);
        send_http_text(cfd, 411, "Length Required", "Missing Content-Length header\n");
        return;
    }
    uint32_t content_len = (uint32_t)strtoul(cl_str, NULL, 10);
    if (content_len == 0 || content_len > M1S_OTA_PSRAM_SIZE) {
        direct_fail(M1S_OTA_ERR_PARAM);
        send_http_text(cfd, 413, "Payload Too Large", "Image must be 1..12MB\n");
        return;
    }

    /* Body transfer over Wi-Fi can be slow: allow up to 30 s between segments */
    struct timeval body_tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &body_tv, sizeof(body_tv));

    /* New upload accepted: publish progress for Linux (direct status) */
    g_direct_total = content_len;
    g_direct_recvd = 0;
    g_ota_last_err = M1S_OTA_ERR_NONE;
    g_direct_phase = M1S_DIRECT_PHASE_RECEIVING;

    uint32_t expect_crc = 0;
    bool has_expect_crc = false;
    const char *crc_str = find_header_value(hdr_buf, "X-OTA-CRC32:");
    if (crc_str) {
        expect_crc = (uint32_t)strtoul(crc_str, NULL, 16);
        has_expect_crc = true;
    }

    uint8_t *dst = (uint8_t *)(uintptr_t)M1S_OTA_PSRAM_BASE;
    uint32_t already = (uint32_t)((hdr_buf + hdr_used) - body_start);
    if (already > content_len) already = content_len;
    if (already > 0) {
        memcpy(dst, body_start, already);
    }

    printf("[OTA-RESCUE] Receiving %lu bytes into PSRAM 0x%08x...\r\n",
           (unsigned long)content_len, (unsigned)M1S_OTA_PSRAM_BASE);

    uint32_t recvd = already;
    g_direct_recvd = recvd;
    uint32_t last_pct = 0;
    while (recvd < content_len) {
        uint32_t chunk = content_len - recvd;
        if (chunk > 4096) chunk = 4096;
        int n = recv(cfd, dst + recvd, chunk, 0);
        if (n <= 0) {
            printf("[OTA-RESCUE] recv aborted at %lu/%lu\r\n",
                   (unsigned long)recvd, (unsigned long)content_len);
            direct_fail(M1S_OTA_ERR_UPLOAD);
            send_http_text(cfd, 408, "Request Timeout", "Incomplete upload\n");
            return;
        }
        recvd += (uint32_t)n;
        g_direct_recvd = recvd;
        uint32_t pct = (uint32_t)(((uint64_t)recvd * 100ULL) / content_len);
        if (pct >= last_pct + 10 || recvd == content_len) {
            last_pct = pct;
            printf("[OTA-RESCUE] Received %lu%% (%lu / %lu)\r\n",
                   (unsigned long)pct, (unsigned long)recvd, (unsigned long)content_len);
        }
    }

    g_direct_phase = M1S_DIRECT_PHASE_VERIFYING;
    if (is_e907) {
        uint32_t actual_crc = m1s_crc32_calc(0, dst, content_len);
        if (has_expect_crc && actual_crc != expect_crc) {
            direct_fail(M1S_OTA_ERR_CRC_PSRAM);
            send_http_text(cfd, 400, "Bad Request", "CRC32 mismatch\n");
            return;
        }
        char err_msg[160] = "E907 A/B flash failed\n";
        g_ota_progress = 0;
        g_direct_phase = M1S_DIRECT_PHASE_FLASHING;
        /* Flash first — only then ACK; oversized images used to get HTTP 200 then fail silently */
        if (ota_flash_e907_ab(dst, content_len, err_msg, sizeof(err_msg)) == 0) {
            send_http_text(cfd, 200, "OK", "E907 A/B write OK, rebooting SoC...\n");
            shutdown(cfd, SHUT_WR);
            vTaskDelay(300);
            GLB_SW_POR_Reset();
            while (1) vTaskDelay(1000);
        }
        printf("[OTA-E907] ERROR: %s\r\n", err_msg);
        direct_fail(g_ota_last_err ? g_ota_last_err : M1S_OTA_ERR_WRITE);
        send_http_text(cfd, 500, "Flash Failed", err_msg);
        return;
    }

    if (ota_validate_image_magic(M1S_OTA_PSRAM_BASE, M1S_OTA_FLASH_MEDIA, content_len) != 0) {
        direct_fail(M1S_OTA_ERR_MAGIC);
        send_http_text(cfd, 400, "Bad Request", "Invalid whole_img_d0.bin magic (DTB/Kernel/Rootfs)\n");
        return;
    }

    uint32_t actual_crc = m1s_crc32_calc(0, dst, content_len);
    if (has_expect_crc && actual_crc != expect_crc) {
        direct_fail(M1S_OTA_ERR_CRC_PSRAM);
        send_http_text(cfd, 400, "Bad Request", "CRC32 mismatch\n");
        return;
    }

    send_http_text(cfd, 200, "OK", "Image verified! Flashing 0x230000 and rebooting SoC...\n");
    shutdown(cfd, SHUT_WR);

    ota_job_t rescue_job = {
        .psram_addr  = M1S_OTA_PSRAM_BASE,
        .flash_addr  = M1S_OTA_FLASH_MEDIA,
        .img_len     = content_len,
        .img_crc32   = actual_crc,
        .auto_reboot = 1,
    };

    /* ota_flash_core halts C906 (Linux) before touching Flash */
    g_ota_progress = 0;
    g_direct_phase = M1S_DIRECT_PHASE_FLASHING;
    if (ota_flash_core(&rescue_job) == 0) {
        printf("[OTA-RESCUE] Recovery flash succeeded! Rebooting SoC...\r\n");
        vTaskDelay(300);
        GLB_SW_POR_Reset();
        while (1) vTaskDelay(1000);
    }
    /* Flash failed: C906 stays halted, E907 keeps the rescue server up for a re-push */
    direct_fail(g_ota_last_err);
}

static void ota_rescue_httpd_task(void *arg)
{
    (void)arg;
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) {
        printf("[OTA-RESCUE] socket() failed\r\n");
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(M1S_OTA_RESCUE_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(sfd, 2) != 0) {
        printf("[OTA-RESCUE] bind/listen on port %d failed\r\n", M1S_OTA_RESCUE_PORT);
        closesocket(sfd);
        vTaskDelete(NULL);
        return;
    }

    printf("============================================================\r\n");
    printf("[OTA-RESCUE] HTTP Rescue Server listening on port %d\r\n", M1S_OTA_RESCUE_PORT);
    printf("[OTA-RESCUE] Push image: curl -X POST --data-binary @whole_img_d0.bin http://<IP>:%d/ota\r\n",
           M1S_OTA_RESCUE_PORT);
    printf("============================================================\r\n");

    while (1) {
        struct sockaddr_in cli;
        socklen_t clen = sizeof(cli);
        int cfd = accept(sfd, (struct sockaddr *)&cli, &clen);
        if (cfd < 0) {
            vTaskDelay(100);
            continue;
        }
        handle_rescue_client(cfd);
        closesocket(cfd);
    }
}

void m1s_ota_start_rescue_server(void)
{
    if (g_rescue_srv_started) return;
    g_rescue_srv_started = true;
    xTaskCreate(ota_rescue_httpd_task, "ota_rescue", 2048, NULL, 12, NULL);
}

/* UART0 CLI helpers for manual rescue */
static void cmd_ota_rescue(char *buf, int len, int argc, char **argv)
{
    (void)buf; (void)len;
    if (argc < 2) {
        printf("Usage: ota_rescue <ssid> [password]\r\n");
        return;
    }
    const char *ssid = argv[1];
    const char *pwd = (argc >= 3) ? argv[2] : "";
    m1s_ota_enter_rescue_mode();
    wifi_interface_t vif = wifi_mgmr_sta_enable();
    wifi_mgmr_sta_autoconnect_enable();
    printf("[OTA-RESCUE] Connecting to '%s' with E907 lwIP DHCP...\r\n", ssid);
    wifi_mgmr_sta_connect_mid(vif, (char *)ssid, pwd[0] ? (char *)pwd : NULL,
                              NULL, NULL, 0, 0, true, 0);
}

static void cmd_ota_clear(char *buf, int len, int argc, char **argv)
{
    (void)buf; (void)len; (void)argc; (void)argv;
    m1s_para_set_ota_state(M1S_OTA_STATE_IDLE, 0, 0, 0);
    printf("[OTA] Cleared ota_state to IDLE. Reboot to boot Linux normally.\r\n");
}

static const struct cli_command ota_cli_cmds[] STATIC_CLI_CMD_ATTRIBUTE = {
    {"ota_rescue", "connect Wi-Fi & start E907 HTTP OTA rescue server", cmd_ota_rescue},
    {"ota_clear",  "clear OTA rescue flag in para partition", cmd_ota_clear},
};

void m1s_ota_cli_init(void)
{
    (void)ota_cli_cmds;
}
