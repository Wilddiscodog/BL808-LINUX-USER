#include "wifi_mgr.h"
#include "m1s_xram_ctl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static wifi_status_t g_status;
static bool g_busy = false;
static char g_saved_ssid[65] = "";
static char g_saved_pwd[65] = "";

static void trim_crlf(char *s)
{
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
}

/* Persist Wi-Fi credentials to E907 Flash para partition (0xFF0000), independent of SD card */
static void save_wifi_config(const char *ssid, const char *password)
{
    if (!ssid || ssid[0] == '\0') return;

    (void)m1s_xram_wifi_save(ssid, password ? password : "", 1);

    pthread_mutex_lock(&g_lock);
    strncpy(g_saved_ssid, ssid, sizeof(g_saved_ssid) - 1);
    g_saved_ssid[sizeof(g_saved_ssid) - 1] = '\0';
    strncpy(g_saved_pwd, password ? password : "", sizeof(g_saved_pwd) - 1);
    g_saved_pwd[sizeof(g_saved_pwd) - 1] = '\0';
    g_status.version++;
    pthread_mutex_unlock(&g_lock);
}

static bool load_wifi_config(char *ssid, size_t ssid_len, char *pwd, size_t pwd_len, bool *auto_conn_out)
{
    bool valid = false;
    bool auto_conn = false;

    if (ssid && ssid_len > 0) ssid[0] = '\0';
    if (pwd && pwd_len > 0) pwd[0] = '\0';

    if (m1s_xram_wifi_get(&valid, &auto_conn, ssid, ssid_len, pwd, pwd_len) != 0) {
        return false;
    }
    if (auto_conn_out) *auto_conn_out = auto_conn;

    pthread_mutex_lock(&g_lock);
    if (valid && ssid && ssid[0] != '\0') {
        strncpy(g_saved_ssid, ssid, sizeof(g_saved_ssid) - 1);
        g_saved_ssid[sizeof(g_saved_ssid) - 1] = '\0';
        strncpy(g_saved_pwd, pwd ? pwd : "", sizeof(g_saved_pwd) - 1);
        g_saved_pwd[sizeof(g_saved_pwd) - 1] = '\0';
    } else {
        g_saved_ssid[0] = '\0';
        g_saved_pwd[0] = '\0';
    }
    g_status.version++;
    pthread_mutex_unlock(&g_lock);

    return (valid && ssid && ssid[0] != '\0');
}

static void read_bleth0_ip(char *buf, size_t len)
{
    buf[0] = '\0';
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "bleth0", IFNAMSIZ - 1);
    if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *addr = (struct sockaddr_in *)&ifr.ifr_addr;
        inet_ntop(AF_INET, &addr->sin_addr, buf, (socklen_t)len);
    }
    close(fd);
}

static bool check_link_up(void)
{
    FILE *fp = popen("blctl get_link_status 2>/dev/null", "r");
    if (!fp) return false;

    char line[128];
    bool up = false;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "UP", 2) == 0) {
            up = true;
            break;
        }
    }
    pclose(fp);
    return up;
}

static void shell_escape_arg(const char *in, char *out, size_t out_len)
{
    size_t j = 0;
    if (out_len < 3) return;
    out[j++] = '\'';
    for (size_t i = 0; in[i] != '\0' && j + 5 < out_len; i++) {
        if (in[i] == '\'') {
            out[j++] = '\'';
            out[j++] = '\\';
            out[j++] = '\'';
            out[j++] = '\'';
        } else {
            out[j++] = in[i];
        }
    }
    out[j++] = '\'';
    out[j] = '\0';
}

static int cmp_ap_rssi(const void *a, const void *b)
{
    const wifi_ap_t *pa = (const wifi_ap_t *)a;
    const wifi_ap_t *pb = (const wifi_ap_t *)b;
    return pb->rssi - pa->rssi;
}

static void *scan_thread_fn(void *arg)
{
    (void)arg;

    int rc = system("blctl wifi_scan >/dev/null 2>&1");
    (void)rc;
    sleep(2);

    wifi_ap_t found[WIFI_MAX_APS];
    int count = 0;

    FILE *fp = popen("blctl wifi_scan_results 2>/dev/null", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp) && count < WIFI_MAX_APS) {
            char *p_ch = strstr(line, "channel ");
            char *p_rssi = strstr(line, "rssi ");
            char *p_auth = strstr(line, "auth ");
            char *p_ssid = strstr(line, ", SSID ");
            char *ssid = NULL;
            if (p_ssid) {
                ssid = p_ssid + 7;
            } else {
                char *p = line;
                while ((p = strstr(p, "SSID ")) != NULL) {
                    if (p == line || *(p - 1) != 'B') {
                        ssid = p + 5;
                    }
                    p += 5;
                }
            }
            if (!ssid) continue;

            trim_crlf(ssid);
            while (*ssid == ' ') ssid++;
            if (ssid[0] == '\0') continue;

            int rssi = p_rssi ? atoi(p_rssi + 5) : -100;
            int ch = p_ch ? atoi(p_ch + 8) : 0;
            char auth[24] = "UNKNOWN";
            if (p_auth) {
                sscanf(p_auth + 5, "%23[^,]", auth);
            }

            int dup = -1;
            for (int i = 0; i < count; i++) {
                if (strcmp(found[i].ssid, ssid) == 0) {
                    dup = i;
                    break;
                }
            }
            if (dup >= 0) {
                if (rssi > found[dup].rssi) {
                    found[dup].rssi = rssi;
                    found[dup].channel = ch;
                }
                continue;
            }

            memset(&found[count], 0, sizeof(wifi_ap_t));
            strncpy(found[count].ssid, ssid, sizeof(found[count].ssid) - 1);
            found[count].rssi = rssi;
            found[count].channel = ch;
            strncpy(found[count].auth, auth, sizeof(found[count].auth) - 1);
            found[count].is_open = (strstr(auth, "OPEN") != NULL || strstr(auth, "open") != NULL);
            count++;
        }
        pclose(fp);
    }

    if (count > 1) {
        qsort(found, (size_t)count, sizeof(wifi_ap_t), cmp_ap_rssi);
    }

    pthread_mutex_lock(&g_lock);
    memcpy(g_status.aps, found, (size_t)count * sizeof(wifi_ap_t));
    g_status.ap_count = count;
    if (g_status.connected_ssid[0] != '\0') {
        g_status.state = WIFI_STATE_CONNECTED;
    } else {
        g_status.state = WIFI_STATE_IDLE;
    }
    snprintf(g_status.status_msg, sizeof(g_status.status_msg),
             count > 0 ? "Found %d networks" : "No networks found", count);
    g_status.version++;
    g_busy = false;
    pthread_mutex_unlock(&g_lock);

    return NULL;
}

typedef struct {
    char ssid[65];
    char password[65];
} connect_arg_t;

static void *connect_thread_fn(void *arg)
{
    connect_arg_t *ca = (connect_arg_t *)arg;
    char esc_ssid[200];
    char esc_pwd[200];
    char cmd[512];

    (void)system("ifconfig bleth0 up >/dev/null 2>&1");

    shell_escape_arg(ca->ssid, esc_ssid, sizeof(esc_ssid));
    if (ca->password[0] != '\0') {
        shell_escape_arg(ca->password, esc_pwd, sizeof(esc_pwd));
        snprintf(cmd, sizeof(cmd), "blctl connect_ap %s %s >/dev/null 2>&1", esc_ssid, esc_pwd);
    } else {
        snprintf(cmd, sizeof(cmd), "blctl connect_ap %s >/dev/null 2>&1", esc_ssid);
    }

    int rc = system(cmd);
    bool linked = false;
    char ip[32] = "";

    if (rc == 0) {
        for (int i = 0; i < 15; i++) {
            sleep(1);
            if (check_link_up()) {
                linked = true;
                break;
            }
        }
    }

    if (linked) {
        /* Persist credentials to E907 Flash para partition */
        save_wifi_config(ca->ssid, ca->password);

        (void)system("ifconfig bleth0 up >/dev/null 2>&1");
        (void)system("udhcpc -i bleth0 -s /usr/share/udhcpc/default.script -n -q -t 8 -T 2 >/dev/null 2>&1");
        read_bleth0_ip(ip, sizeof(ip));
    }

    pthread_mutex_lock(&g_lock);
    if (linked) {
        g_status.state = WIFI_STATE_CONNECTED;
        strncpy(g_status.connected_ssid, ca->ssid, sizeof(g_status.connected_ssid) - 1);
        g_status.connected_ssid[sizeof(g_status.connected_ssid) - 1] = '\0';
        strncpy(g_status.ip_addr, ip, sizeof(g_status.ip_addr) - 1);
        g_status.ip_addr[sizeof(g_status.ip_addr) - 1] = '\0';
        if (ip[0] != '\0') {
            snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                     "Connected to %s (%s)", ca->ssid, ip);
        } else {
            snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                     "Associated to %s (no DHCP IP)", ca->ssid);
        }
    } else {
        g_status.state = WIFI_STATE_ERROR;
        g_status.connected_ssid[0] = '\0';
        g_status.ip_addr[0] = '\0';
        snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                 "Failed to connect to %s", ca->ssid);
    }
    g_status.version++;
    g_busy = false;
    pthread_mutex_unlock(&g_lock);

    free(ca);
    return NULL;
}

static void *disconnect_thread_fn(void *arg)
{
    (void)arg;
    (void)system("blctl disconnect_ap >/dev/null 2>&1");
    (void)system("ifconfig bleth0 0.0.0.0 >/dev/null 2>&1");

    pthread_mutex_lock(&g_lock);
    g_status.state = WIFI_STATE_IDLE;
    g_status.connected_ssid[0] = '\0';
    g_status.ip_addr[0] = '\0';
    snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Disconnected");
    g_status.version++;
    g_busy = false;
    pthread_mutex_unlock(&g_lock);

    return NULL;
}

static void *forget_thread_fn(void *arg)
{
    (void)arg;
    int del_rc = m1s_xram_wifi_delete();
    (void)system("blctl disconnect_ap >/dev/null 2>&1");
    (void)system("ifconfig bleth0 0.0.0.0 >/dev/null 2>&1");

    pthread_mutex_lock(&g_lock);
    g_saved_ssid[0] = '\0';
    g_saved_pwd[0] = '\0';
    g_status.state = WIFI_STATE_IDLE;
    g_status.connected_ssid[0] = '\0';
    g_status.ip_addr[0] = '\0';
    snprintf(g_status.status_msg, sizeof(g_status.status_msg),
             del_rc == 0 ? "Saved Wi-Fi cleared from Flash" : "Failed to clear Flash para");
    g_status.version++;
    g_busy = false;
    pthread_mutex_unlock(&g_lock);

    return NULL;
}

/* Background boot sync: query E907 para, wait for E907 auto-connect, then run DHCP */
static void *boot_sync_thread_fn(void *arg)
{
    (void)arg;
    char saved_ssid[65] = "";
    char saved_pwd[65] = "";
    bool auto_conn = false;

    /* Wait briefly for xram_net / bleth0 to settle if launched early at boot */
    bool has_saved = false;
    for (int tries = 0; tries < 5; tries++) {
        if (load_wifi_config(saved_ssid, sizeof(saved_ssid), saved_pwd, sizeof(saved_pwd), &auto_conn)) {
            has_saved = true;
            break;
        }
        /* Check whether query succeeded with empty config vs E907 not ready yet */
        m1s_ext_info_rsp_t info;
        if (m1s_xram_get_info(&info) == 0) {
            break;
        }
        sleep(1);
    }

    char ip[32] = "";
    read_bleth0_ip(ip, sizeof(ip));
    if (ip[0] != '\0') {
        pthread_mutex_lock(&g_lock);
        g_status.state = WIFI_STATE_CONNECTED;
        if (has_saved) {
            strncpy(g_status.connected_ssid, saved_ssid, sizeof(g_status.connected_ssid) - 1);
            snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                     "Connected to %s (%s)", saved_ssid, ip);
        } else {
            snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Connected (%s)", ip);
        }
        strncpy(g_status.ip_addr, ip, sizeof(g_status.ip_addr) - 1);
        g_status.version++;
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }

    if (!has_saved || !auto_conn) {
        return NULL;
    }

    pthread_mutex_lock(&g_lock);
    if (g_busy) {
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }
    g_busy = true;
    g_status.state = WIFI_STATE_CONNECTING;
    snprintf(g_status.status_msg, sizeof(g_status.status_msg),
             "Auto-connecting %s...", saved_ssid);
    g_status.version++;
    pthread_mutex_unlock(&g_lock);

    (void)system("ifconfig bleth0 up >/dev/null 2>&1");

    /* Wait up to 10s for E907 firmware auto-connect (and rcS udhcpc) to complete */
    bool linked = false;
    for (int i = 0; i < 20; i++) {
        read_bleth0_ip(ip, sizeof(ip));
        if (ip[0] != '\0' || check_link_up()) {
            linked = true;
            break;
        }
        usleep(500000);
    }

    /* Fallback: if E907 didn't associate yet, trigger connect_ap from Linux */
    if (!linked) {
        char esc_ssid[200], esc_pwd[200], cmd[512];
        shell_escape_arg(saved_ssid, esc_ssid, sizeof(esc_ssid));
        if (saved_pwd[0] != '\0') {
            shell_escape_arg(saved_pwd, esc_pwd, sizeof(esc_pwd));
            snprintf(cmd, sizeof(cmd), "blctl connect_ap %s %s >/dev/null 2>&1", esc_ssid, esc_pwd);
        } else {
            snprintf(cmd, sizeof(cmd), "blctl connect_ap %s >/dev/null 2>&1", esc_ssid);
        }
        if (system(cmd) == 0) {
            for (int i = 0; i < 12; i++) {
                sleep(1);
                if (check_link_up()) {
                    linked = true;
                    break;
                }
            }
        }
    }

    if (linked) {
        read_bleth0_ip(ip, sizeof(ip));
        if (ip[0] == '\0') {
            (void)system("udhcpc -i bleth0 -s /usr/share/udhcpc/default.script -n -q -t 8 -T 2 >/dev/null 2>&1");
            read_bleth0_ip(ip, sizeof(ip));
        }
    }

    pthread_mutex_lock(&g_lock);
    if (linked) {
        g_status.state = WIFI_STATE_CONNECTED;
        strncpy(g_status.connected_ssid, saved_ssid, sizeof(g_status.connected_ssid) - 1);
        strncpy(g_status.ip_addr, ip, sizeof(g_status.ip_addr) - 1);
        if (ip[0] != '\0') {
            snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                     "Connected to %s (%s)", saved_ssid, ip);
        } else {
            snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                     "Associated to %s (no DHCP IP)", saved_ssid);
        }
    } else {
        g_status.state = WIFI_STATE_IDLE;
        snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                 "Saved: %s (auto-connect failed)", saved_ssid);
    }
    g_status.version++;
    g_busy = false;
    pthread_mutex_unlock(&g_lock);

    return NULL;
}

void wifi_mgr_init(void)
{
    pthread_mutex_lock(&g_lock);
    memset(&g_status, 0, sizeof(g_status));
    g_status.state = WIFI_STATE_IDLE;
    snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Tap Scan to search Wi-Fi");
    read_bleth0_ip(g_status.ip_addr, sizeof(g_status.ip_addr));
    if (g_status.ip_addr[0] != '\0') {
        g_status.state = WIFI_STATE_CONNECTED;
        snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Connected (%s)", g_status.ip_addr);
    }
    g_status.version = 1;
    pthread_mutex_unlock(&g_lock);

    pthread_t th;
    if (pthread_create(&th, NULL, boot_sync_thread_fn, NULL) == 0) {
        pthread_detach(th);
    }
}

void wifi_mgr_start_scan(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_busy) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_busy = true;
    g_status.state = WIFI_STATE_SCANNING;
    snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Scanning Wi-Fi...");
    g_status.version++;
    pthread_mutex_unlock(&g_lock);

    pthread_t th;
    if (pthread_create(&th, NULL, scan_thread_fn, NULL) == 0) {
        pthread_detach(th);
    } else {
        pthread_mutex_lock(&g_lock);
        g_busy = false;
        g_status.state = WIFI_STATE_ERROR;
        g_status.version++;
        pthread_mutex_unlock(&g_lock);
    }
}

void wifi_mgr_connect(const char *ssid, const char *password)
{
    pthread_mutex_lock(&g_lock);
    if (g_busy) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_busy = true;
    g_status.state = WIFI_STATE_CONNECTING;
    snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Connecting to %s...", ssid);
    g_status.version++;
    pthread_mutex_unlock(&g_lock);

    connect_arg_t *ca = (connect_arg_t *)calloc(1, sizeof(connect_arg_t));
    if (!ca) return;
    strncpy(ca->ssid, ssid, sizeof(ca->ssid) - 1);
    if (password) {
        strncpy(ca->password, password, sizeof(ca->password) - 1);
    }

    pthread_t th;
    if (pthread_create(&th, NULL, connect_thread_fn, ca) == 0) {
        pthread_detach(th);
    } else {
        free(ca);
        pthread_mutex_lock(&g_lock);
        g_busy = false;
        g_status.state = WIFI_STATE_ERROR;
        g_status.version++;
        pthread_mutex_unlock(&g_lock);
    }
}

void wifi_mgr_disconnect(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_busy) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_busy = true;
    snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Disconnecting...");
    g_status.version++;
    pthread_mutex_unlock(&g_lock);

    pthread_t th;
    if (pthread_create(&th, NULL, disconnect_thread_fn, NULL) == 0) {
        pthread_detach(th);
    } else {
        pthread_mutex_lock(&g_lock);
        g_busy = false;
        pthread_mutex_unlock(&g_lock);
    }
}

void wifi_mgr_forget(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_busy) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_busy = true;
    snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Forgetting saved Wi-Fi...");
    g_status.version++;
    pthread_mutex_unlock(&g_lock);

    pthread_t th;
    if (pthread_create(&th, NULL, forget_thread_fn, NULL) == 0) {
        pthread_detach(th);
    } else {
        pthread_mutex_lock(&g_lock);
        g_busy = false;
        pthread_mutex_unlock(&g_lock);
    }
}

void wifi_mgr_get_status(wifi_status_t *out)
{
    /* Fast local ioctl check: if rcS udhcpc obtained an IP on bleth0, reflect it immediately */
    char live_ip[32] = "";
    char live_ssid[65] = "";
    int live_rssi = 0;
    bool ip_up;
    bool changed = false;

    read_bleth0_ip(live_ip, sizeof(live_ip));
    ip_up = (live_ip[0] != '\0');

    pthread_mutex_lock(&g_lock);
    /* Recover live SSID once when IP is up but SSID unknown (avoid netlink every tick) */
    if (ip_up && g_status.connected_ssid[0] == '\0' && g_saved_ssid[0] == '\0') {
        pthread_mutex_unlock(&g_lock);
        (void)m1s_xram_get_sta_ssid(live_ssid, sizeof(live_ssid), &live_rssi);
        pthread_mutex_lock(&g_lock);
    }
    if (ip_up) {
        if (g_status.state != WIFI_STATE_CONNECTED ||
            strcmp(g_status.ip_addr, live_ip) != 0) {
            g_status.state = WIFI_STATE_CONNECTED;
            snprintf(g_status.ip_addr, sizeof(g_status.ip_addr), "%s", live_ip);
            changed = true;
        }
        if (live_ssid[0] != '\0' &&
            strcmp(g_status.connected_ssid, live_ssid) != 0) {
            snprintf(g_status.connected_ssid, sizeof(g_status.connected_ssid),
                     "%s", live_ssid);
            changed = true;
        } else if (g_status.connected_ssid[0] == '\0' && g_saved_ssid[0] != '\0') {
            snprintf(g_status.connected_ssid, sizeof(g_status.connected_ssid),
                     "%s", g_saved_ssid);
            changed = true;
        }
        if (changed) {
            if (g_status.connected_ssid[0] != '\0') {
                snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                         "Connected to %s (%s)", g_status.connected_ssid, live_ip);
            } else {
                snprintf(g_status.status_msg, sizeof(g_status.status_msg),
                         "Connected (%s)", live_ip);
            }
            g_status.version++;
        }
    } else if (g_status.state == WIFI_STATE_CONNECTED && !g_busy) {
        /* Lost DHCP/IP while idle — reflect disconnect in UI */
        g_status.state = WIFI_STATE_IDLE;
        g_status.ip_addr[0] = '\0';
        g_status.connected_ssid[0] = '\0';
        snprintf(g_status.status_msg, sizeof(g_status.status_msg), "Not connected");
        g_status.version++;
    }
    *out = g_status;
    pthread_mutex_unlock(&g_lock);
}

bool wifi_mgr_get_saved(char *ssid, size_t ssid_len, char *pwd, size_t pwd_len)
{
    pthread_mutex_lock(&g_lock);
    bool has = (g_saved_ssid[0] != '\0');
    if (has) {
        if (ssid && ssid_len > 0) {
            strncpy(ssid, g_saved_ssid, ssid_len - 1);
            ssid[ssid_len - 1] = '\0';
        }
        if (pwd && pwd_len > 0) {
            strncpy(pwd, g_saved_pwd, pwd_len - 1);
            pwd[pwd_len - 1] = '\0';
        }
    }
    pthread_mutex_unlock(&g_lock);
    return has;
}
