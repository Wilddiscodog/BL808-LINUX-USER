#include "m1s_xram_ctl.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define OTA_PSRAM_BASE   0x53200000UL
#define OTA_PSRAM_SIZE   (12UL * 1024UL * 1024UL)
#define OTA_FLASH_MEDIA  0x001C0000UL

/* Copy from RAM staging buffer into PSRAM in small bursts, with a short pause
 * between bursts so the uncached (O_SYNC) write stream never saturates the bus
 * while E907 / DPI are also accessing PSRAM. */
#define OTA_PSRAM_COPY_CHUNK   4096U
#define OTA_PSRAM_COPY_PAUSE_US 500U

static const char *g_status_file = NULL;
static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void write_status(const char *state, int pct, const char *msg)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    printf("[m1s_ota] [%s] %d%% %s\n", state, pct, msg);
    fflush(stdout);

    if (!g_status_file) return;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_status_file);
    FILE *fp = fopen(tmp, "w");
    if (fp) {
        fprintf(fp, "%s|%d|%s\n", state, pct, msg);
        fclose(fp);
        rename(tmp, g_status_file);
    }
}

static uint32_t crc32_calc(uint32_t crc, const uint8_t *data, size_t len)
{
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; i++) {
        c ^= data[i];
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(c & 1U)));
        }
    }
    return ~c;
}

/* Only used for the final copy into PSRAM (after the network transfer is done). */
static uint8_t *map_ota_psram(int *fd_out)
{
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open(/dev/mem)");
        return NULL;
    }
    void *ptr = mmap(NULL, OTA_PSRAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)OTA_PSRAM_BASE);
    if (ptr == MAP_FAILED) {
        perror("mmap(0x53200000)");
        close(fd);
        return NULL;
    }
    *fd_out = fd;
    return (uint8_t *)ptr;
}

static void unmap_ota_psram(uint8_t *ptr, int fd)
{
    if (ptr) {
        msync(ptr, OTA_PSRAM_SIZE, MS_SYNC);
        munmap(ptr, OTA_PSRAM_SIZE);
    }
    if (fd >= 0) close(fd);
}

/* Receive buffer lives in ordinary cacheable RAM. Nothing touches 0x53200000
 * until the whole image has been received and validated. */
static uint8_t *alloc_staging(size_t len)
{
    uint8_t *p = (uint8_t *)malloc(len);
    if (!p) {
        char m[128];
        snprintf(m, sizeof(m), "malloc(%zu KB) failed: not enough free RAM", len / 1024);
        write_status("ERROR", 0, m);
    }
    return p;
}

static bool validate_whole_img_magic(const uint8_t *base, size_t len, char *err_buf, size_t err_cap)
{
    if (len <= 0x500004UL) {
        snprintf(err_buf, err_cap, "Image too small (%zu bytes)", len);
        return false;
    }
    if (base[0x10000] != 0xD0 || base[0x10001] != 0x0D ||
        base[0x10002] != 0xFE || base[0x10003] != 0xED) {
        snprintf(err_buf, err_cap, "Invalid DTB magic at +0x10000");
        return false;
    }
    if (base[0x30000] != 0x04 || base[0x30001] != 0x22 ||
        base[0x30002] != 0x4D || base[0x30003] != 0x18) {
        snprintf(err_buf, err_cap, "Invalid Kernel LZ4 magic at +0x30000");
        return false;
    }
    if (base[0x500000] != 0x04 || base[0x500001] != 0x22 ||
        base[0x500002] != 0x4D || base[0x500003] != 0x18) {
        snprintf(err_buf, err_cap, "Invalid Rootfs LZ4 magic at +0x500000");
        return false;
    }
    return true;
}

/* Copy the staged image into PSRAM 0x53200000 in paced bursts, then read it
 * back and compare CRC32 against the staging copy. */
static int copy_to_psram_verified(const uint8_t *img, size_t len, uint32_t crc_expect)
{
    int mem_fd = -1;
    uint8_t *psram = map_ota_psram(&mem_fd);
    if (!psram) {
        write_status("ERROR", 0, "Failed to mmap PSRAM /dev/mem 0x53200000");
        return -1;
    }

    write_status("LOADING", 92, "Copying image into PSRAM 0x53200000...");
    size_t off = 0;
    while (off < len) {
        size_t n = len - off;
        if (n > OTA_PSRAM_COPY_CHUNK) n = OTA_PSRAM_COPY_CHUNK;
        memcpy(psram + off, img + off, n);
        off += n;
        usleep(OTA_PSRAM_COPY_PAUSE_US);
    }
    __sync_synchronize();
    msync(psram, len, MS_SYNC);

    uint32_t crc_rb = crc32_calc(0, psram, len);
    unmap_ota_psram(psram, mem_fd);

    if (crc_rb != crc_expect) {
        char m[160];
        snprintf(m, sizeof(m), "PSRAM readback CRC mismatch: got 0x%08x want 0x%08x", crc_rb, crc_expect);
        write_status("ERROR", 0, m);
        return -1;
    }
    return 0;
}

static int verify_and_trigger_e907(const uint8_t *img, size_t len, uint32_t flash_addr)
{
    char err[128];
    write_status("VERIFY", 90, "Validating image header & CRC32...");

    if (flash_addr == OTA_FLASH_MEDIA && !validate_whole_img_magic(img, len, err, sizeof(err))) {
        write_status("ERROR", 0, err);
        return -1;
    }

    uint32_t crc = crc32_calc(0, img, len);

    if (copy_to_psram_verified(img, len, crc) != 0) {
        return -1;
    }

    char msg[160];
    snprintf(msg, sizeof(msg), "CRC32=0x%08x (%zu B). Sending OTA_START to E907...", crc, len);
    write_status("FLASHING", 95, msg);

    sync();

    m1s_ext_ota_rsp_t rsp;
    if (m1s_xram_ota_start((uint32_t)OTA_PSRAM_BASE, flash_addr, (uint32_t)len, crc, 1, &rsp) != 0) {
        snprintf(msg, sizeof(msg), "E907 rejected OTA_START (status=%u err=%u)", rsp.status, rsp.last_err);
        write_status("ERROR", 0, msg);
        return -1;
    }

    write_status("FLASHING", 100, "E907 accepted! Halting Linux, flashing Flash & rebooting...");
    return 0;
}

static int do_ota_file(const char *path, uint32_t flash_addr)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        char msg[160];
        snprintf(msg, sizeof(msg), "Cannot open file: %s", strerror(errno));
        write_status("ERROR", 0, msg);
        return 1;
    }
    if (st.st_size <= 0 || (size_t)st.st_size > OTA_PSRAM_SIZE) {
        write_status("ERROR", 0, "File size must be between 1 byte and 12 MB");
        return 1;
    }

    size_t total = (size_t)st.st_size;
    uint8_t *img = alloc_staging(total);
    if (!img) return 1;

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        free(img);
        write_status("ERROR", 0, "fopen() failed");
        return 1;
    }

    size_t copied = 0;
    int last_pct = -1;
    write_status("LOADING", 0, "Reading firmware file into RAM...");
    while (copied < total) {
        size_t n = fread(img + copied, 1, total - copied, fp);
        if (n == 0) break;
        copied += n;
        int pct = (int)((copied * 88UL) / total);
        if (pct >= last_pct + 5 || copied == total) {
            last_pct = pct;
            char msg[128];
            snprintf(msg, sizeof(msg), "Loaded %zu / %zu KB", copied / 1024, total / 1024);
            write_status("LOADING", pct, msg);
        }
    }
    fclose(fp);

    if (copied != total) {
        free(img);
        write_status("ERROR", 0, "Short read from firmware file");
        return 1;
    }

    int rc = verify_and_trigger_e907(img, total, flash_addr);
    free(img);
    return (rc == 0) ? 0 : 1;
}

static int parse_http_url(const char *url, char *host, size_t host_cap,
                          char *port, size_t port_cap, char *path, size_t path_cap)
{
    if (strncmp(url, "http://", 7) != 0) return -1;
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : (p + strlen(p));
    const char *colon = memchr(p, ':', (size_t)(host_end - p));

    if (colon) {
        size_t hlen = (size_t)(colon - p);
        size_t plen = (size_t)(host_end - colon - 1);
        if (hlen == 0 || hlen >= host_cap || plen == 0 || plen >= port_cap) return -1;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        memcpy(port, colon + 1, plen);
        port[plen] = '\0';
    } else {
        size_t hlen = (size_t)(host_end - p);
        if (hlen == 0 || hlen >= host_cap) return -1;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        strncpy(port, "80", port_cap - 1);
        port[port_cap - 1] = '\0';
    }

    if (slash) {
        strncpy(path, slash, path_cap - 1);
        path[path_cap - 1] = '\0';
    } else {
        strncpy(path, "/", path_cap - 1);
        path[path_cap - 1] = '\0';
    }
    return 0;
}

static const char *find_hdr_ci(const char *hdrs, const char *key)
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

static int do_ota_http(const char *url, uint32_t flash_addr)
{
    char host[128], port[16], path[256];
    if (parse_http_url(url, host, sizeof(host), port, sizeof(port), path, sizeof(path)) != 0) {
        write_status("ERROR", 0, "Invalid URL (expected http://host[:port]/path)");
        return 1;
    }

    write_status("DOWNLOAD", 1, "Connecting to HTTP server...");

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        write_status("ERROR", 0, "DNS/host lookup failed");
        return 1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        write_status("ERROR", 0, "socket() failed");
        return 1;
    }

    struct timeval tv = { .tv_sec = 20, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        freeaddrinfo(res);
        write_status("ERROR", 0, "HTTP connect() failed");
        return 1;
    }
    freeaddrinfo(res);

    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.0\r\n"
                        "Host: %s:%s\r\n"
                        "User-Agent: m1s_ota/1.0\r\n"
                        "Connection: close\r\n\r\n",
                        path, host, port);
    if (send(fd, req, (size_t)rlen, 0) != rlen) {
        close(fd);
        write_status("ERROR", 0, "Failed to send HTTP request");
        return 1;
    }

    /* Read HTTP response headers */
    char hdr[4096];
    size_t hused = 0;
    char *body = NULL;
    while (hused < sizeof(hdr) - 1) {
        ssize_t n = recv(fd, hdr + hused, sizeof(hdr) - 1 - hused, 0);
        if (n <= 0) break;
        hused += (size_t)n;
        hdr[hused] = '\0';
        body = strstr(hdr, "\r\n\r\n");
        if (body) {
            body += 4;
            break;
        }
    }
    if (!body || strncmp(hdr, "HTTP/", 5) != 0) {
        close(fd);
        write_status("ERROR", 0, "Malformed HTTP response");
        return 1;
    }
    int status_code = 0;
    const char *sp = strchr(hdr, ' ');
    if (sp) status_code = atoi(sp + 1);
    if (status_code != 200) {
        close(fd);
        char msg[128];
        snprintf(msg, sizeof(msg), "HTTP server returned status %d", status_code);
        write_status("ERROR", 0, msg);
        return 1;
    }

    size_t expected_len = 0;
    const char *cl = find_hdr_ci(hdr, "Content-Length:");
    if (cl) expected_len = (size_t)strtoull(cl, NULL, 10);
    if (expected_len > OTA_PSRAM_SIZE) {
        close(fd);
        write_status("ERROR", 0, "Remote image exceeds 12 MB limit");
        return 1;
    }

    size_t cap = (expected_len > 0) ? expected_len : OTA_PSRAM_SIZE;
    uint8_t *img = alloc_staging(cap);
    if (!img) {
        close(fd);
        return 1;
    }

    size_t recvd = (size_t)((hdr + hused) - body);
    if (recvd > cap) {
        free(img);
        close(fd);
        write_status("ERROR", 0, "Image exceeds expected size");
        return 1;
    }
    if (recvd > 0) memcpy(img, body, recvd);

    uint8_t buf[32768];
    int last_pct = -1;
    while (!g_stop) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n == 0) break;
        if (n < 0) {
            free(img);
            close(fd);
            write_status("ERROR", 0, "HTTP download interrupted");
            return 1;
        }
        if (recvd + (size_t)n > cap) {
            free(img);
            close(fd);
            write_status("ERROR", 0, "Download exceeded size limit");
            return 1;
        }
        memcpy(img + recvd, buf, (size_t)n);
        recvd += (size_t)n;

        int pct = expected_len > 0 ? (int)((recvd * 88UL) / expected_len) : (int)((recvd * 88UL) / OTA_PSRAM_SIZE);
        if (pct >= last_pct + 3 || (expected_len > 0 && recvd >= expected_len)) {
            last_pct = pct;
            char msg[128];
            if (expected_len > 0) {
                snprintf(msg, sizeof(msg), "Downloading %zu / %zu KB", recvd / 1024, expected_len / 1024);
            } else {
                snprintf(msg, sizeof(msg), "Downloading %zu KB...", recvd / 1024);
            }
            write_status("DOWNLOAD", pct, msg);
        }
        if (expected_len > 0 && recvd >= expected_len) break;
    }
    close(fd);

    if ((expected_len > 0 && recvd != expected_len) || recvd == 0) {
        free(img);
        write_status("ERROR", 0, "Incomplete HTTP download");
        return 1;
    }

    int rc = verify_and_trigger_e907(img, recvd, flash_addr);
    free(img);
    return (rc == 0) ? 0 : 1;
}

static const char *OTA_HTML_PAGE =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<title>M1s BL808 OTA Upgrade</title>"
    "<style>body{font-family:sans-serif;background:#0f172a;color:#f8fafc;max-width:560px;margin:40px auto;padding:20px}"
    ".card{background:#1e293b;border-radius:12px;padding:24px;border:1px solid #334155}"
    "button{background:#2563eb;color:#fff;border:none;padding:12px 24px;border-radius:8px;font-size:16px;cursor:pointer;margin-top:14px}"
    "progress{width:100%;height:22px;margin-top:16px}</style></head><body><div class='card'>"
    "<h2>Sipeed M1s (BL808) Wireless OTA</h2>"
    "<p>Select <b>whole_img_d0.bin</b> (max 12 MB) to flash into SPI Flash <code>0x120000</code>:</p>"
    "<input type='file' id='f' accept='.bin'><br>"
    "<button onclick='go()'>Upload &amp; Flash</button>"
    "<progress id='p' value='0' max='100'></progress><pre id='log'>Ready.</pre></div>"
    "<script>function go(){var f=document.getElementById('f').files[0];if(!f){alert('Choose whole_img_d0.bin');return;}"
    "var x=new XMLHttpRequest();x.open('POST','/ota',true);"
    "x.upload.onprogress=function(e){if(e.lengthComputable){var pct=Math.round(e.loaded*100/e.total);"
    "document.getElementById('p').value=pct;document.getElementById('log').textContent='Uploading: '+pct+'%';}};"
    "x.onload=function(){document.getElementById('log').textContent=x.responseText;};"
    "x.onerror=function(){document.getElementById('log').textContent='Upload error';};"
    "x.send(f);}</script></body></html>";

static void send_http_reply(int cfd, int code, const char *status, const char *ctype, const char *body)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     code, status, ctype, strlen(body));
    if (n > 0) (void)send(cfd, hdr, (size_t)n, 0);
    (void)send(cfd, body, strlen(body), 0);
}

static int do_ota_serve(int port, uint32_t flash_addr)
{
    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) {
        write_status("ERROR", 0, "socket() failed");
        return 1;
    }
    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    /* Small receive window: TCP flow control throttles the uploader so the
     * E907 XRAM ring (4 KB) is not flooded. Accepted sockets inherit this. */
    int rcvbuf = 16 * 1024;
    setsockopt(sfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(sfd, 4) != 0) {
        close(sfd);
        write_status("ERROR", 0, "bind/listen failed (port busy?)");
        return 1;
    }

    char msg[160];
    snprintf(msg, sizeof(msg), "LAN OTA Server listening on port %d (POST /ota or open in browser)", port);
    write_status("SERVING", 0, msg);

    while (!g_stop) {
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sfd, &rfds);
        int sr = select(sfd + 1, &rfds, NULL, NULL, &tv);
        if (sr <= 0) continue;

        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) continue;

        struct timeval rtv = { .tv_sec = 30, .tv_usec = 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));

        char hdr[4096];
        size_t hused = 0;
        char *body = NULL;
        while (hused < sizeof(hdr) - 1) {
            ssize_t n = recv(cfd, hdr + hused, sizeof(hdr) - 1 - hused, 0);
            if (n <= 0) break;
            hused += (size_t)n;
            hdr[hused] = '\0';
            body = strstr(hdr, "\r\n\r\n");
            if (body) {
                body += 4;
                break;
            }
        }
        if (!body) {
            close(cfd);
            continue;
        }

        if (strncmp(hdr, "GET / ", 6) == 0 || strncmp(hdr, "GET /index", 10) == 0) {
            send_http_reply(cfd, 200, "OK", "text/html; charset=utf-8", OTA_HTML_PAGE);
            close(cfd);
            continue;
        }

        if (strncmp(hdr, "POST /ota", 9) != 0) {
            send_http_reply(cfd, 404, "Not Found", "text/plain", "Use GET / or POST /ota\n");
            close(cfd);
            continue;
        }

        const char *cl = find_hdr_ci(hdr, "Content-Length:");
        if (!cl) {
            send_http_reply(cfd, 411, "Length Required", "text/plain", "Missing Content-Length\n");
            close(cfd);
            continue;
        }
        size_t content_len = (size_t)strtoull(cl, NULL, 10);
        if (content_len == 0 || content_len > OTA_PSRAM_SIZE) {
            send_http_reply(cfd, 413, "Payload Too Large", "text/plain", "Image must be 1..12MB\n");
            close(cfd);
            continue;
        }

        /* Receive the whole image into RAM first; PSRAM is only touched after
         * the upload has completed and been validated. */
        uint8_t *img = alloc_staging(content_len);
        if (!img) {
            send_http_reply(cfd, 500, "Internal Server Error", "text/plain", "malloc failed (not enough RAM)\n");
            close(cfd);
            continue;
        }

        size_t recvd = (size_t)((hdr + hused) - body);
        if (recvd > content_len) recvd = content_len;
        if (recvd > 0) memcpy(img, body, recvd);

        write_status("RECEIVING", 1, "Receiving OTA image over LAN...");
        uint8_t buf[32768];
        int last_pct = -1;
        while (recvd < content_len && !g_stop) {
            size_t want = content_len - recvd;
            if (want > sizeof(buf)) want = sizeof(buf);
            ssize_t n = recv(cfd, buf, want, 0);
            if (n <= 0) break;
            memcpy(img + recvd, buf, (size_t)n);
            recvd += (size_t)n;
            int pct = (int)((recvd * 88UL) / content_len);
            if (pct >= last_pct + 3 || recvd == content_len) {
                last_pct = pct;
                snprintf(msg, sizeof(msg), "Receiving %zu / %zu KB", recvd / 1024, content_len / 1024);
                write_status("RECEIVING", pct, msg);
            }
        }

        if (recvd != content_len) {
            free(img);
            send_http_reply(cfd, 408, "Request Timeout", "text/plain", "Upload incomplete\n");
            close(cfd);
            write_status("SERVING", 0, "Upload incomplete. Server still listening...");
            continue;
        }

        char err[128];
        if (flash_addr == OTA_FLASH_MEDIA && !validate_whole_img_magic(img, content_len, err, sizeof(err))) {
            free(img);
            send_http_reply(cfd, 400, "Bad Request", "text/plain", err);
            close(cfd);
            write_status("ERROR", 0, err);
            continue;
        }

        send_http_reply(cfd, 200, "OK", "text/plain",
                        "Upload complete & header verified!\nHanding off to E907 to flash 0x120000 and reboot SoC...\n");
        close(cfd);

        int rc = verify_and_trigger_e907(img, content_len, flash_addr);
        free(img);
        if (rc == 0) {
            close(sfd);
            return 0;
        }
    }

    close(sfd);
    write_status("IDLE", 0, "OTA Server stopped");
    return 0;
}

/* Direct mode: E907 receives the image over its own Wi-Fi (Linux network path is
 * detached while this runs). Linux only polls E907 over XRAM for progress, so the
 * upload keeps working even while bleth0 is offline. */
static int do_ota_direct(void)
{
    m1s_ext_direct_rsp_t st;
    char line[256] = "";

    write_status("NETWAIT", 0, "Entering E907 upgrade mode...");

    int rc = m1s_xram_direct_enter(&st);

    if (rc < 0) {
        write_status("ERROR", 0, "Cannot reach E907 over XRAM (no response)");
        return 1;
    }
    if (rc > 0) {
        char m[160];
        if (rc == 9) {
            snprintf(m, sizeof(m), "E907 Wi-Fi not connected. Connect Wi-Fi first (status=%d)", rc);
        } else {
            snprintf(m, sizeof(m), "E907 refused direct mode (status=%d err=%u)", rc, (unsigned)st.last_err);
        }
        write_status("ERROR", 0, m);
        return 1;
    }

    int fails = 0;
    bool flashing_seen = false;
    while (!g_stop) {
        usleep(500000);

        rc = m1s_xram_direct_status(&st);
        if (rc != 0) {
            /* After FLASHING the E907 reboots the SoC, so XRAM goes silent by design */
            if (flashing_seen) {
                write_status("FLASHING", 100, "E907 finished Flash write; SoC rebooting...");
                return 0;
            }
            if (++fails == 6) {
                write_status("NETWAIT", 0, "Waiting for E907 status over XRAM...");
            }
            continue;
        }
        fails = 0;

        char ip[24];
        if (st.ip[0] | st.ip[1] | st.ip[2] | st.ip[3]) {
            snprintf(ip, sizeof(ip), "%u.%u.%u.%u", st.ip[0], st.ip[1], st.ip[2], st.ip[3]);
        } else {
            snprintf(ip, sizeof(ip), "?");
        }

        const char *state = "DIRECT";
        int pct = st.progress;
        char msg[200];

        switch (st.phase) {
        case M1S_DIRECT_PHASE_IDLE:
            write_status("IDLE", 0, "Direct mode is not active on E907");
            return 1;
        case M1S_DIRECT_PHASE_NET_WAIT:
            state = "NETWAIT";
            pct = 0;
            snprintf(msg, sizeof(msg), "E907 Wi-Fi associated, waiting for DHCP lease...");
            break;
        case M1S_DIRECT_PHASE_LISTENING:
            state = "DIRECT";
            pct = 0;
            snprintf(msg, sizeof(msg),
                     "Open http://%s:8080/ in browser to upload whole_img_d0.bin",
                     ip);
            break;
        case M1S_DIRECT_PHASE_RECEIVING:
            state = "RECEIVING";
            snprintf(msg, sizeof(msg), "E907 receiving %u / %u KB (Linux network bypassed)",
                     (unsigned)(st.received / 1024U), (unsigned)(st.total / 1024U));
            break;
        case M1S_DIRECT_PHASE_VERIFYING:
            state = "VERIFY";
            pct = 88;
            snprintf(msg, sizeof(msg), "E907 verifying DTB/Kernel/Rootfs magic and CRC32");
            break;
        case M1S_DIRECT_PHASE_FLASHING:
            state = "FLASHING";
            flashing_seen = true;
            snprintf(msg, sizeof(msg), "E907 writing Flash 0x1C0000 (Linux halted by design)");
            break;
        case M1S_DIRECT_PHASE_ERROR:
            state = "ERROR";
            pct = 0;
            snprintf(msg, sizeof(msg), "E907 upload failed (err=%u). Push again to retry, or press Stop",
                     (unsigned)st.last_err);
            break;
        default:
            snprintf(msg, sizeof(msg), "E907 unknown phase %u", (unsigned)st.phase);
            break;
        }

        /* Only emit a status line when something changed */
        char cur[256];
        snprintf(cur, sizeof(cur), "%s|%d|%s", state, pct, msg);
        if (strcmp(cur, line) != 0) {
            strncpy(line, cur, sizeof(line) - 1);
            line[sizeof(line) - 1] = '\0';
            write_status(state, pct, msg);
        }
    }

    /* Stop requested (UI Stop / SIGTERM): restore Linux Wi-Fi forwarding */
    write_status("STOPPING", 0, "Stopping direct mode, restoring Linux networking...");
    for (int i = 0; i < 3; i++) {
        m1s_ext_direct_rsp_t c;
        rc = m1s_xram_direct_cancel(&c);
        if (rc == 0) break;
        usleep(300000);
    }
    if (rc == 0) {
        write_status("IDLE", 0, "Direct mode stopped. Linux networking restored");
        return 0;
    }
    write_status("ERROR", 0, "E907 refused to leave direct mode (flash in progress?)");
    return 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "M1s BL808 PSRAM + E907 OTA Tool\n"
            "Usage:\n"
            "  %s file <whole_img_d0.bin> [--status-file <path>]\n"
            "  %s http <http://host:port/whole_img_d0.bin> [--status-file <path>]\n"
            "  %s serve [port=8080] [--status-file <path>]\n"
            "  %s direct [--status-file <path>]   (E907 receives over its own Wi-Fi)\n",
            prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    /* Extract optional --status-file */
    const char *args[8];
    int nargs = 0;
    for (int i = 1; i < argc && nargs < 8; i++) {
        if (strcmp(argv[i], "--status-file") == 0 && i + 1 < argc) {
            g_status_file = argv[++i];
        } else {
            args[nargs++] = argv[i];
        }
    }
    if (nargs < 1) {
        usage(argv[0]);
        return 1;
    }

    if (strcmp(args[0], "file") == 0 && nargs >= 2) {
        return do_ota_file(args[1], (uint32_t)OTA_FLASH_MEDIA);
    }
    if (strcmp(args[0], "http") == 0 && nargs >= 2) {
        return do_ota_http(args[1], (uint32_t)OTA_FLASH_MEDIA);
    }
    if (strcmp(args[0], "direct") == 0) {
        return do_ota_direct();
    }
    if (strcmp(args[0], "serve") == 0) {
        int port = (nargs >= 2) ? atoi(args[1]) : 8080;
        if (port <= 0 || port > 65535) port = 8080;
        return do_ota_serve(port, (uint32_t)OTA_FLASH_MEDIA);
    }

    usage(argv[0]);
    return 1;
}
