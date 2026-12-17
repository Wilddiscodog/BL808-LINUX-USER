#include "m1s_xram_ctl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <linux/netlink.h>

#define BLCTL_PROTO                 NETLINK_USERSOCK
#define CTL_PORT_MSG_MAGIC          "BFLBMESG"
#define CTL_PORT_MSG_LEN_MAX        4096

#define CTL_PORT_MSG_CONNECT_REQ             0
#define CTL_PORT_MSG_CONNECT_RSP             1
#define CTL_PORT_MSG_DISCONNECT_REQ          2
#define CTL_PORT_MSG_DISCONNECT_RSP          3
#define CTL_PORT_MSG_DISCONNECT_ALL_REQ      4
#define CTL_PORT_MSG_DISCONNECT_ALL_RSP      5
#define CTL_PORT_MSG_TRANSPARENT_HOST2DEVICE 6
#define CTL_PORT_MSG_TRANSPARENT_DEVICE2HOST 7

#define BF1B_CMD_STA_GET_LINK_STATUS 13
#define BF1B_CMD_USER_EXT            27
#define RNM_MSG_FLAG_ACK             (1U << 0)
#define BF1B_WIFI_LINK_STATUS_UP     2

typedef struct __attribute__((packed)) {
    uint8_t  magic[8];
    uint16_t type;
    uint16_t length;
    uint32_t msg_id;
    uint8_t  payload[];
} ctl_port_msg_hdr_t;

typedef struct __attribute__((packed)) {
    ctl_port_msg_hdr_t hdr;
    uint8_t  success;
    uint16_t session_id;
} ctl_port_msg_conn_rsp_t;

/* Must match linux/E907 rnm_msg.h rnm_base_msg_t field order exactly. */
typedef struct __attribute__((packed)) {
    uint16_t cmd;
    uint16_t flags;
    uint16_t status;
    uint16_t msg_id;
    uint16_t session_id;
    uint16_t msg_id_replying;
} rnm_base_msg_t;

static pthread_mutex_t g_nl_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint16_t g_msg_seq = 100;

static int nl_send_buf(int fd, uint32_t src_pid, const void *data, size_t len)
{
    uint8_t buf[NLMSG_SPACE(CTL_PORT_MSG_LEN_MAX)];
    if (len > CTL_PORT_MSG_LEN_MAX) return -1;

    struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
    memset(nlh, 0, NLMSG_HDRLEN);
    nlh->nlmsg_len = NLMSG_LENGTH(len);
    nlh->nlmsg_pid = src_pid;
    nlh->nlmsg_flags = 0;
    memcpy(NLMSG_DATA(nlh), data, len);

    struct sockaddr_nl dst;
    memset(&dst, 0, sizeof(dst));
    dst.nl_family = AF_NETLINK;
    dst.nl_pid = 0; /* kernel */

    struct iovec iov = { .iov_base = nlh, .iov_len = nlh->nlmsg_len };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_name = &dst;
    msg.msg_namelen = sizeof(dst);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    ssize_t n = sendmsg(fd, &msg, 0);
    return (n < 0) ? -1 : 0;
}

static int nl_recv_buf(int fd, void *out, size_t out_cap, int timeout_ms)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return -1;

    uint8_t buf[NLMSG_SPACE(CTL_PORT_MSG_LEN_MAX)];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n < (ssize_t)NLMSG_HDRLEN) return -1;

    struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
    size_t dlen = NLMSG_PAYLOAD(nlh, 0);
    if (dlen > out_cap) dlen = out_cap;
    memcpy(out, NLMSG_DATA(nlh), dlen);
    return (int)dlen;
}

/*
 * Transparent RNM transaction over xram_net NETLINK_USERSOCK.
 * Copies response payload after rnm_base_msg_t into rsp (not including the hdr).
 */
static int m1s_xram_rnm_xfer(uint16_t cmd, const void *req, size_t req_len,
                             void *rsp, size_t *rsp_len, int timeout_ms)
{
    if (req_len > 512) return -1;
    if (req_len > 0 && !req) return -1;
    if (timeout_ms <= 0) timeout_ms = 3000;

    pthread_mutex_lock(&g_nl_mutex);

    int ret = -1;
    int fd = socket(AF_NETLINK, SOCK_RAW, BLCTL_PROTO);
    if (fd < 0) {
        pthread_mutex_unlock(&g_nl_mutex);
        return -1;
    }

    struct sockaddr_nl src;
    memset(&src, 0, sizeof(src));
    src.nl_family = AF_NETLINK;
    src.nl_pid = 0;
    if (bind(fd, (struct sockaddr *)&src, sizeof(src)) < 0) {
        close(fd);
        pthread_mutex_unlock(&g_nl_mutex);
        return -1;
    }
    socklen_t slen = sizeof(src);
    if (getsockname(fd, (struct sockaddr *)&src, &slen) < 0) {
        close(fd);
        pthread_mutex_unlock(&g_nl_mutex);
        return -1;
    }
    uint32_t my_pid = src.nl_pid;

    uint8_t rx_buf[1024];
    int rx_len;
    uint16_t session_id = 0;
    int connected = 0;

    /*
     * Kernel only has 2 ctl sessions. kill -9 / crashed clients leave them
     * occupied forever. Clear stale slots, then connect (retry once).
     */
    for (int attempt = 0; attempt < 2 && !connected; attempt++) {
        if (attempt == 1) {
            ctl_port_msg_hdr_t all;
            memset(&all, 0, sizeof(all));
            memcpy(all.magic, CTL_PORT_MSG_MAGIC, 8);
            all.type = CTL_PORT_MSG_DISCONNECT_ALL_REQ;
            all.length = sizeof(all);
            if (nl_send_buf(fd, my_pid, &all, sizeof(all)) == 0)
                (void)nl_recv_buf(fd, rx_buf, sizeof(rx_buf), 500);
        }

        ctl_port_msg_hdr_t conn_req;
        memset(&conn_req, 0, sizeof(conn_req));
        memcpy(conn_req.magic, CTL_PORT_MSG_MAGIC, 8);
        conn_req.type = CTL_PORT_MSG_CONNECT_REQ;
        conn_req.length = sizeof(conn_req);

        if (nl_send_buf(fd, my_pid, &conn_req, sizeof(conn_req)) != 0)
            goto out_close;

        rx_len = nl_recv_buf(fd, rx_buf, sizeof(rx_buf), timeout_ms);
        if (rx_len < (int)sizeof(ctl_port_msg_conn_rsp_t))
            goto out_close;
        ctl_port_msg_conn_rsp_t *crsp = (ctl_port_msg_conn_rsp_t *)rx_buf;
        if (memcmp(crsp->hdr.magic, CTL_PORT_MSG_MAGIC, 8) != 0 ||
            crsp->hdr.type != CTL_PORT_MSG_CONNECT_RSP)
            goto out_close;
        if (!crsp->success)
            continue;
        session_id = crsp->session_id;
        connected = 1;
    }
    if (!connected)
        goto out_close;

    uint8_t tx_buf[sizeof(ctl_port_msg_hdr_t) + sizeof(rnm_base_msg_t) + 512];
    size_t rnm_total = sizeof(rnm_base_msg_t) + req_len;
    size_t ctl_total = sizeof(ctl_port_msg_hdr_t) + rnm_total;

    ctl_port_msg_hdr_t *chdr = (ctl_port_msg_hdr_t *)tx_buf;
    memset(chdr, 0, sizeof(*chdr));
    memcpy(chdr->magic, CTL_PORT_MSG_MAGIC, 8);
    chdr->type = CTL_PORT_MSG_TRANSPARENT_HOST2DEVICE;
    chdr->length = (uint16_t)ctl_total;

    rnm_base_msg_t *rnm = (rnm_base_msg_t *)(tx_buf + sizeof(ctl_port_msg_hdr_t));
    memset(rnm, 0, sizeof(*rnm));
    uint16_t my_msg_id = ++g_msg_seq;
    rnm->cmd = cmd;
    rnm->flags = 0;
    rnm->session_id = session_id;
    rnm->msg_id = my_msg_id;
    if (req_len)
        memcpy(tx_buf + sizeof(ctl_port_msg_hdr_t) + sizeof(rnm_base_msg_t), req, req_len);

    if (nl_send_buf(fd, my_pid, tx_buf, ctl_total) != 0)
        goto out_disc;

    for (int tries = 0; tries < 8; tries++) {
        rx_len = nl_recv_buf(fd, rx_buf, sizeof(rx_buf), timeout_ms);
        if (rx_len < (int)sizeof(ctl_port_msg_hdr_t))
            break;
        ctl_port_msg_hdr_t *rh = (ctl_port_msg_hdr_t *)rx_buf;
        if (memcmp(rh->magic, CTL_PORT_MSG_MAGIC, 8) != 0) continue;
        if (rh->type != CTL_PORT_MSG_TRANSPARENT_DEVICE2HOST) continue;
        if (rx_len < (int)(sizeof(ctl_port_msg_hdr_t) + sizeof(rnm_base_msg_t))) continue;

        rnm_base_msg_t *rr = (rnm_base_msg_t *)(rx_buf + sizeof(ctl_port_msg_hdr_t));
        if (rr->cmd != cmd) continue;
        if (!(rr->flags & RNM_MSG_FLAG_ACK)) continue;
        if (rr->msg_id_replying != my_msg_id) continue;

        if (rr->status != 0) {
            ret = -(int)rr->status;
            break;
        }

        size_t pld_len = (size_t)rx_len - sizeof(ctl_port_msg_hdr_t) - sizeof(rnm_base_msg_t);
        if (rsp && rsp_len) {
            size_t copy_len = (pld_len < *rsp_len) ? pld_len : *rsp_len;
            memcpy(rsp, rx_buf + sizeof(ctl_port_msg_hdr_t) + sizeof(rnm_base_msg_t), copy_len);
            *rsp_len = copy_len;
        }
        ret = 0;
        break;
    }

out_disc:
    {
        ctl_port_msg_hdr_t disc_req;
        memset(&disc_req, 0, sizeof(disc_req));
        memcpy(disc_req.magic, CTL_PORT_MSG_MAGIC, 8);
        disc_req.type = CTL_PORT_MSG_DISCONNECT_REQ;
        disc_req.length = sizeof(disc_req);
        if (nl_send_buf(fd, my_pid, &disc_req, sizeof(disc_req)) == 0)
            (void)nl_recv_buf(fd, rx_buf, sizeof(rx_buf), 300);
    }

out_close:
    close(fd);
    pthread_mutex_unlock(&g_nl_mutex);
    return ret;
}

int m1s_xram_user_ext(const void *req, size_t req_len,
                      void *rsp, size_t *rsp_len, int timeout_ms)
{
    if (!req || req_len == 0)
        return -1;
    return m1s_xram_rnm_xfer(BF1B_CMD_USER_EXT, req, req_len, rsp, rsp_len, timeout_ms);
}

int m1s_xram_get_sta_ssid(char *ssid, size_t ssid_len, int *rssi_out)
{
    struct __attribute__((packed)) {
        uint8_t link_status;
        uint8_t bssid[6];
        uint8_t ssid[33];
        uint8_t channel;
        int8_t rssi;
        uint8_t auth_mode;
        uint8_t cipher;
    } rec;
    size_t rlen = sizeof(rec);

    if (ssid && ssid_len > 0)
        ssid[0] = '\0';
    if (rssi_out)
        *rssi_out = 0;

    if (m1s_xram_rnm_xfer(BF1B_CMD_STA_GET_LINK_STATUS, NULL, 0, &rec, &rlen, 2000) != 0)
        return -1;
    if (rlen < sizeof(rec) || rec.link_status != BF1B_WIFI_LINK_STATUS_UP)
        return -1;

    if (ssid && ssid_len > 0) {
        rec.ssid[sizeof(rec.ssid) - 1] = '\0';
        snprintf(ssid, ssid_len, "%s", (char *)rec.ssid);
    }
    if (rssi_out)
        *rssi_out = rec.rssi;
    return (ssid && ssid[0]) ? 0 : -1;
}

int m1s_xram_wifi_save(const char *ssid, const char *pwd, uint8_t auto_connect)
{
    if (!ssid || ssid[0] == '\0') return -1;
    m1s_ext_wifi_save_req_t req;
    memset(&req, 0, sizeof(req));
    req.subcmd = M1S_EXT_WIFI_SAVE;
    req.auto_connect = auto_connect ? 1 : 0;
    strncpy(req.ssid, ssid, sizeof(req.ssid) - 1);
    if (pwd) strncpy(req.pwd, pwd, sizeof(req.pwd) - 1);

    m1s_ext_simple_rsp_t rsp;
    size_t rlen = sizeof(rsp);
    if (m1s_xram_user_ext(&req, sizeof(req), &rsp, &rlen, 4000) != 0) return -1;
    if (rlen < sizeof(rsp) || rsp.subcmd != M1S_EXT_WIFI_SAVE || rsp.status != 0) return -1;
    return 0;
}

int m1s_xram_wifi_get(bool *valid, bool *auto_connect,
                      char *ssid, size_t ssid_len,
                      char *pwd, size_t pwd_len)
{
    uint8_t req = M1S_EXT_WIFI_GET;
    m1s_ext_wifi_get_rsp_t rsp;
    size_t rlen = sizeof(rsp);
    memset(&rsp, 0, sizeof(rsp));

    if (m1s_xram_user_ext(&req, sizeof(req), &rsp, &rlen, 3000) != 0) return -1;
    if (rlen < sizeof(rsp) || rsp.subcmd != M1S_EXT_WIFI_GET || rsp.status != 0) return -1;

    if (valid) *valid = (rsp.wifi_valid != 0);
    if (auto_connect) *auto_connect = (rsp.auto_connect != 0);
    if (ssid && ssid_len > 0) {
        rsp.ssid[sizeof(rsp.ssid) - 1] = '\0';
        strncpy(ssid, rsp.wifi_valid ? rsp.ssid : "", ssid_len - 1);
        ssid[ssid_len - 1] = '\0';
    }
    if (pwd && pwd_len > 0) {
        rsp.pwd[sizeof(rsp.pwd) - 1] = '\0';
        strncpy(pwd, rsp.wifi_valid ? rsp.pwd : "", pwd_len - 1);
        pwd[pwd_len - 1] = '\0';
    }
    return 0;
}

int m1s_xram_wifi_delete(void)
{
    uint8_t req = M1S_EXT_WIFI_DELETE;
    m1s_ext_simple_rsp_t rsp;
    size_t rlen = sizeof(rsp);
    if (m1s_xram_user_ext(&req, sizeof(req), &rsp, &rlen, 4000) != 0) return -1;
    if (rlen < sizeof(rsp) || rsp.subcmd != M1S_EXT_WIFI_DELETE || rsp.status != 0) return -1;
    return 0;
}

int m1s_xram_get_info(m1s_ext_info_rsp_t *out)
{
    if (!out) return -1;
    uint8_t req = M1S_EXT_GET_INFO;
    size_t rlen = sizeof(*out);
    memset(out, 0, sizeof(*out));
    if (m1s_xram_user_ext(&req, sizeof(req), out, &rlen, 3000) != 0) return -1;
    /* Accept older E907 info struct (20 bytes without fw_version) as well as new 52-byte struct */
    if (rlen < 20 || out->subcmd != M1S_EXT_GET_INFO || out->status != 0) return -1;
    out->fw_version[sizeof(out->fw_version) - 1] = '\0';
    return 0;
}

int m1s_xram_ota_start(uint32_t psram_addr, uint32_t flash_addr,
                       uint32_t img_len, uint32_t img_crc32, uint8_t flags,
                       m1s_ext_ota_rsp_t *rsp_out)
{
    m1s_ext_ota_start_req_t req;
    memset(&req, 0, sizeof(req));
    req.subcmd = M1S_EXT_OTA_START;
    req.flags = flags;
    req.psram_addr = psram_addr;
    req.flash_addr = flash_addr;
    req.img_len = img_len;
    req.img_crc32 = img_crc32;

    m1s_ext_ota_rsp_t rsp;
    size_t rlen = sizeof(rsp);
    memset(&rsp, 0, sizeof(rsp));
    if (m1s_xram_user_ext(&req, sizeof(req), &rsp, &rlen, 5000) != 0) return -1;
    if (rsp_out) *rsp_out = rsp;
    if (rlen < sizeof(rsp) || rsp.subcmd != M1S_EXT_OTA_START || rsp.status != 0) return -1;
    return 0;
}

int m1s_xram_ota_status(m1s_ext_ota_rsp_t *rsp_out)
{
    if (!rsp_out) return -1;
    uint8_t req = M1S_EXT_OTA_STATUS;
    size_t rlen = sizeof(*rsp_out);
    memset(rsp_out, 0, sizeof(*rsp_out));
    if (m1s_xram_user_ext(&req, sizeof(req), rsp_out, &rlen, 3000) != 0) return -1;
    if (rlen < sizeof(*rsp_out) || rsp_out->subcmd != M1S_EXT_OTA_STATUS) return -1;
    return 0;
}

static int direct_transact(uint8_t subcmd, m1s_ext_direct_rsp_t *out, int timeout_ms)
{
    if (!out) return -1;
    uint8_t req = subcmd;
    size_t rlen = sizeof(*out);
    memset(out, 0, sizeof(*out));
    if (m1s_xram_user_ext(&req, sizeof(req), out, &rlen, timeout_ms) != 0) return -1;
    if (rlen < sizeof(*out) || out->subcmd != subcmd) return -1;
    return (out->status == 0) ? 0 : (int)out->status;
}

int m1s_xram_direct_enter(m1s_ext_direct_rsp_t *out)
{
    /* E907 answers quickly (DHCP completes asynchronously), keep a generous timeout anyway */
    return direct_transact(M1S_EXT_OTA_DIRECT_ENTER, out, 5000);
}

int m1s_xram_direct_status(m1s_ext_direct_rsp_t *out)
{
    return direct_transact(M1S_EXT_OTA_DIRECT_STATUS, out, 3000);
}

int m1s_xram_direct_cancel(m1s_ext_direct_rsp_t *out)
{
    return direct_transact(M1S_EXT_OTA_DIRECT_CANCEL, out, 3000);
}

void m1s_get_c906_version(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    FILE *fp = fopen("/etc/m1s_version", "r");
    if (fp) {
        if (fgets(buf, (int)len, fp)) {
            size_t n = strlen(buf);
            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
                buf[--n] = '\0';
            }
            if (n > 0) {
                fclose(fp);
                return;
            }
        }
        fclose(fp);
    }
    snprintf(buf, len, "%s", M1S_C906_FW_VERSION);
}

static pthread_mutex_t g_e907_ver_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_e907_ver_cache[32] = "";
static bool g_e907_ver_started = false;

static void *e907_ver_worker(void *arg)
{
    (void)arg;
    /* xram_net needs a moment; keep trying — UI polls until cache is non-empty */
    for (int i = 0; i < 15; i++) {
        if (i > 0)
            sleep(1);
        m1s_ext_info_rsp_t info;
        if (m1s_xram_get_info(&info) == 0 && info.fw_version[0] != '\0') {
            pthread_mutex_lock(&g_e907_ver_mutex);
            snprintf(g_e907_ver_cache, sizeof(g_e907_ver_cache), "%s", info.fw_version);
            pthread_mutex_unlock(&g_e907_ver_mutex);
            return NULL;
        }
    }
    pthread_mutex_lock(&g_e907_ver_mutex);
    g_e907_ver_started = false; /* allow another UI-triggered retry later */
    pthread_mutex_unlock(&g_e907_ver_mutex);
    return NULL;
}

void m1s_get_e907_version_cached(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    pthread_mutex_lock(&g_e907_ver_mutex);
    if (!g_e907_ver_started) {
        g_e907_ver_started = true;
        pthread_t th;
        if (pthread_create(&th, NULL, e907_ver_worker, NULL) == 0) {
            pthread_detach(th);
        }
    }
    snprintf(buf, len, "%s", g_e907_ver_cache);
    pthread_mutex_unlock(&g_e907_ver_mutex);
}
