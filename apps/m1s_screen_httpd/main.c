/*
 * m1s_screen_httpd - LAN screen viewer / snapshot / MJPEG stream
 *
 * Reads the LVGL framebuffer (/dev/fb0, RGB565), converts it to YUYV, encodes
 * it with the BL808 hardware MJPEG encoder (/dev/bflb_mjpeg) and serves:
 *
 *   GET /              web page (live view + snapshot button)
 *   GET /snapshot.jpg  one JPEG frame (add ?dl=1 to force download)
 *   GET /stream        multipart/x-mixed-replace MJPEG stream (live view,
 *                      can be recorded with ffmpeg/VLC)
 *
 * Single-client server: one streaming client at a time is served; others wait
 * in the listen backlog.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <linux/fb.h>

#include "bflb_mjpeg.h"

#define FB_DEV          "/dev/fb0"
#define MJPEG_DEV       "/dev/bflb_mjpeg"
#define HTTP_PORT       8081
#define REQ_MAX         2048

static int fb_fd = -1;
static uint16_t *fb_mem = NULL;
static size_t fb_mem_size = 0;
static uint32_t fb_w, fb_h, fb_stride_px;

static int mj_fd = -1;
static uint8_t *mj_buf = NULL;     /* mmap of encoder DMA buffer */
static uint8_t *yuv_tmp = NULL;    /* normal RAM YUYV staging buffer */

/* RGB565 -> YUV (BT.601 limited range) lookup tables */
static int32_t tYR[256], tYG[256], tYB[256];
static int32_t tUR[256], tUG[256], tUB[256];
static int32_t tVR[256], tVG[256], tVB[256];

static volatile sig_atomic_t g_quit;

static void on_signal(int sig)
{
	(void)sig;
	g_quit = 1;
}

static void tables_init(void)
{
	for (int i = 0; i < 256; i++) {
		tYR[i] = 66 * i;   tYG[i] = 129 * i;  tYB[i] = 25 * i;
		tUR[i] = -38 * i;  tUG[i] = -74 * i;  tUB[i] = 112 * i;
		tVR[i] = 112 * i;  tVG[i] = -94 * i;  tVB[i] = -18 * i;
	}
}

static int fb_open(void)
{
	struct fb_var_screeninfo vi;
	struct fb_fix_screeninfo fi;

	fb_fd = open(FB_DEV, O_RDONLY);
	if (fb_fd < 0) {
		perror("open " FB_DEV);
		return -1;
	}
	if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vi) || ioctl(fb_fd, FBIOGET_FSCREENINFO, &fi)) {
		perror("fb ioctl");
		return -1;
	}
	if (vi.bits_per_pixel != 16) {
		fprintf(stderr, "unsupported fb bpp %u (need RGB565)\n", vi.bits_per_pixel);
		return -1;
	}
	fb_w = vi.xres;
	fb_h = vi.yres;
	fb_stride_px = fi.line_length / 2;
	fb_mem_size = fi.smem_len;
	fb_mem = mmap(NULL, fb_mem_size, PROT_READ, MAP_SHARED, fb_fd, 0);
	if (fb_mem == MAP_FAILED) {
		perror("mmap " FB_DEV);
		fb_mem = NULL;
		return -1;
	}
	return 0;
}

static int mjpeg_open(void)
{
	mj_fd = open(MJPEG_DEV, O_RDWR);
	if (mj_fd < 0) {
		perror("open " MJPEG_DEV);
		return -1;
	}
	mj_buf = mmap(NULL, BFLB_MJPEG_BUF_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mj_fd, 0);
	if (mj_buf == MAP_FAILED) {
		perror("mmap " MJPEG_DEV);
		mj_buf = NULL;
		return -1;
	}
	return 0;
}

/* Convert framebuffer (RGB565) to packed YUYV (Y0 U Y1 V), width w, height h */
static void fb_to_yuyv(uint8_t *dst, uint32_t w, uint32_t h)
{
	for (uint32_t y = 0; y < h; y++) {
		const uint16_t *src = fb_mem + (size_t)y * fb_stride_px;
		uint8_t *d = dst + (size_t)y * w * 2;

		for (uint32_t x = 0; x < w; x += 2) {
			uint16_t p0 = src[x], p1 = src[x + 1];
			int r0 = ((p0 >> 11) & 0x1F), g0 = ((p0 >> 5) & 0x3F), b0 = (p0 & 0x1F);
			int r1 = ((p1 >> 11) & 0x1F), g1 = ((p1 >> 5) & 0x3F), b1 = (p1 & 0x1F);

			/* expand to 8 bit */
			r0 = (r0 << 3) | (r0 >> 2); g0 = (g0 << 2) | (g0 >> 4); b0 = (b0 << 3) | (b0 >> 2);
			r1 = (r1 << 3) | (r1 >> 2); g1 = (g1 << 2) | (g1 >> 4); b1 = (b1 << 3) | (b1 >> 2);

			int32_t y0 = ((tYR[r0] + tYG[g0] + tYB[b0] + 128) >> 8) + 16;
			int32_t y1 = ((tYR[r1] + tYG[g1] + tYB[b1] + 128) >> 8) + 16;
			int32_t u  = ((tUR[r0] + tUG[g0] + tUB[b0] + tUR[r1] + tUG[g1] + tUB[b1] + 256) >> 9) + 128;
			int32_t v  = ((tVR[r0] + tVG[g0] + tVB[b0] + tVR[r1] + tVG[g1] + tVB[b1] + 256) >> 9) + 128;

			d[0] = (uint8_t)(y0 < 0 ? 0 : y0 > 255 ? 255 : y0);
			d[1] = (uint8_t)(u < 0 ? 0 : u > 255 ? 255 : u);
			d[2] = (uint8_t)(y1 < 0 ? 0 : y1 > 255 ? 255 : y1);
			d[3] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
			d += 4;
		}
	}
}

/* Grab the current screen and hardware-encode it. Returns 0 and sets jpg/len. */
static int capture_jpeg(const uint8_t **jpg, uint32_t *len)
{
	struct bflb_mjpeg_encode req;

	fb_to_yuyv(yuv_tmp, fb_w, fb_h);
	memcpy(mj_buf, yuv_tmp, (size_t)fb_w * fb_h * 2);

	memset(&req, 0, sizeof(req));
	req.width = fb_w;
	req.height = fb_h;
	if (ioctl(mj_fd, BFLB_MJPEG_IOC_ENCODE, &req) < 0) {
		perror("BFLB_MJPEG_IOC_ENCODE");
		return -1;
	}
	*jpg = mj_buf + req.jpeg_offset;
	*len = req.jpeg_len;
	return 0;
}

/* ---- networking helpers ---- */

static int send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len) {
		ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static void send_simple(int fd, int code, const char *text, const char *body)
{
	char hdr[256];
	int n = snprintf(hdr, sizeof(hdr),
			 "HTTP/1.0 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
			 code, text, strlen(body));
	send_all(fd, hdr, n);
	send_all(fd, body, strlen(body));
}

static const char index_html[] =
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
	"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
	"<title>M1s Screen</title>"
	"<style>body{margin:0;background:#111;color:#eee;font-family:sans-serif;text-align:center}"
	"img{max-width:100%;height:auto;border:1px solid #333;margin-top:12px}"
	"a{display:inline-block;margin:10px;padding:10px 18px;background:#2563eb;color:#fff;"
	"text-decoration:none;border-radius:8px}p{color:#aaa;font-size:14px}</style></head><body>"
	"<h2>M1s Screen Live View</h2>"
	"<img src=\"/stream\" alt=\"live\"><br>"
	"<a href=\"/snapshot.jpg?dl=1\">Download snapshot</a>"
	"<a href=\"/stream\">Open stream</a>"
	"<p>Record: <code>ffmpeg -i http://DEVICE_IP:8081/stream -c:v copy out.mkv</code></p>"
	"</body></html>";

static void handle_snapshot(int fd, int download)
{
	const uint8_t *jpg;
	uint32_t len;
	char hdr[320];
	int n;

	if (capture_jpeg(&jpg, &len)) {
		send_simple(fd, 500, "Internal Server Error", "encode failed\n");
		return;
	}
	n = snprintf(hdr, sizeof(hdr),
		     "HTTP/1.0 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n"
		     "Cache-Control: no-cache\r\n%s"
		     "Connection: close\r\n\r\n",
		     len,
		     download ? "Content-Disposition: attachment; filename=\"m1s_screen.jpg\"\r\n" : "");
	if (send_all(fd, hdr, n) == 0)
		send_all(fd, jpg, len);
}

static void handle_stream(int fd)
{
	static const char hdr[] =
		"HTTP/1.0 200 OK\r\n"
		"Cache-Control: no-cache\r\n"
		"Pragma: no-cache\r\n"
		"Content-Type: multipart/x-mixed-replace; boundary=m1sframe\r\n"
		"Connection: close\r\n\r\n";
	char part[160];
	const uint8_t *jpg;
	uint32_t len;

	if (send_all(fd, hdr, sizeof(hdr) - 1))
		return;

	while (!g_quit) {
		int n;

		if (capture_jpeg(&jpg, &len))
			break;
		n = snprintf(part, sizeof(part),
			     "--m1sframe\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n", len);
		if (send_all(fd, part, n) || send_all(fd, jpg, len) || send_all(fd, "\r\n", 2))
			break;	/* client went away */
	}
}

static void handle_client(int fd)
{
	char req[REQ_MAX];
	size_t used = 0;
	struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };

	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	while (used < sizeof(req) - 1) {
		ssize_t n = recv(fd, req + used, sizeof(req) - 1 - used, 0);
		if (n <= 0)
			break;
		used += (size_t)n;
		req[used] = '\0';
		if (strstr(req, "\r\n\r\n"))
			break;
	}
	if (used == 0)
		return;

	if (strncmp(req, "GET ", 4) != 0) {
		send_simple(fd, 405, "Method Not Allowed", "GET only\n");
		return;
	}

	const char *path = req + 4;
	const char *end = strchr(path, ' ');
	char target[256] = {0};
	size_t tl = end ? (size_t)(end - path) : 0;

	if (tl >= sizeof(target))
		tl = sizeof(target) - 1;
	memcpy(target, path, tl);

	if (!strcmp(target, "/") || !strncmp(target, "/index.html", 11)) {
		char hdr[160];
		int n = snprintf(hdr, sizeof(hdr),
				 "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
				 "Content-Length: %zu\r\nConnection: close\r\n\r\n", sizeof(index_html) - 1);
		send_all(fd, hdr, n);
		send_all(fd, index_html, sizeof(index_html) - 1);
	} else if (!strncmp(target, "/snapshot.jpg", 13)) {
		handle_snapshot(fd, strstr(target, "dl=1") != NULL);
	} else if (!strncmp(target, "/stream", 7)) {
		handle_stream(fd);
	} else {
		send_simple(fd, 404, "Not Found", "not found\n");
	}
}

static int server_listen(uint16_t port)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	struct sockaddr_in addr;

	if (s < 0) {
		perror("socket");
		return -1;
	}
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons(port);
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind");
		close(s);
		return -1;
	}
	if (listen(s, 4) < 0) {
		perror("listen");
		close(s);
		return -1;
	}
	return s;
}

int main(void)
{
	struct sigaction sa;
	int ls;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	tables_init();

	if (fb_open() || mjpeg_open())
		return 1;

	if ((fb_w & 15) || (fb_h & 7) || fb_w > BFLB_MJPEG_MAX_W || fb_h > BFLB_MJPEG_MAX_H) {
		fprintf(stderr, "screen %ux%u not supported by encoder\n", fb_w, fb_h);
		return 1;
	}

	yuv_tmp = malloc((size_t)fb_w * fb_h * 2);
	if (!yuv_tmp) {
		fprintf(stderr, "out of memory\n");
		return 1;
	}

	ls = server_listen(HTTP_PORT);
	if (ls < 0)
		return 1;

	printf("m1s_screen_httpd: %ux%u, listening on port %d\n", fb_w, fb_h, HTTP_PORT);
	fflush(stdout);

	while (!g_quit) {
		int c = accept(ls, NULL, NULL);

		if (c < 0) {
			if (errno == EINTR)
				continue;
			perror("accept");
			usleep(100000);
			continue;
		}
		int one = 1;
		setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		handle_client(c);
		shutdown(c, SHUT_RDWR);
		close(c);
	}

	close(ls);
	free(yuv_tmp);
	munmap(mj_buf, BFLB_MJPEG_BUF_SIZE);
	close(mj_fd);
	munmap(fb_mem, fb_mem_size);
	close(fb_fd);
	return 0;
}
