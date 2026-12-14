/*
 * m1s_screen_stream - On-demand LAN screen streaming (HTTP/MJPEG + RTSP/H.264)
 *
 * Captures the LVGL framebuffer (/dev/fb0, RGB565, 800x480) and serves:
 *   1) HTTP/MJPEG on port 8081 (hardware /dev/bflb_mjpeg):
 *        GET /              Web live view + snapshot + RTSP instructions
 *        GET /snapshot.jpg  Single JPEG (?dl=1 forces download)
 *        GET /stream        multipart/x-mixed-replace MJPEG stream
 *   2) RTSP/H.264 on port 8554 (hardware /dev/bflb_h264):
 *        rtsp://<ip>:8554/screen   RTP/AVP/TCP (interleaved) H.264 stream
 *
 * Designed to be started on demand (not auto-started at boot).
 * Usage: m1s_screen_stream [-h http_port] [-r rtsp_port] [-f fps] [-p pidfile]
 *   Set a port to 0 to disable that service.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <linux/sockios.h>
#include <time.h>
#include <unistd.h>

#include "bflb_h264.h"
#include "bflb_mjpeg.h"

#define FB_DEV          "/dev/fb0"
#define MJPEG_DEV       "/dev/bflb_mjpeg"
#define H264_DEV        "/dev/bflb_h264"

#define DEF_HTTP_PORT   8081
#define DEF_RTSP_PORT   0	/* desktop RTSP disabled; use m1s_cam_stream for camera */
#define DEF_FPS         10
#define RTP_MTU         1400
#define RTP_HDR_LEN     12
/* Optional -r debug path still encodes the 800×480 framebuffer */
#define ENC_W           800
#define ENC_H           480
#define ENC_IN_SIZE     (ENC_W * ENC_H * 3 / 2)
/*
 * If this many bytes are still queued in the TCP send path (not yet ACKed),
 * the client is behind: drop frames instead of queueing them, which is what
 * makes latency grow. 48 KB is roughly 0.4 s at 1 Mbps.
 */
#define RTSP_LAG_LIMIT  (48 * 1024)
#define RTSP_SNDBUF     (32 * 1024)   /* kernel doubles this */

static volatile sig_atomic_t g_quit;

/* Shared read-only framebuffer */
static int fb_fd = -1;
static uint16_t *fb_mem;
static size_t fb_mem_size;
static uint32_t fb_w, fb_h, fb_stride_px;

/*
 * BT.601 limited-range contributions, looked up by the raw RGB565 channel
 * field (5 or 6 bits). Each entry equals the 8-bit table value of the expanded
 * channel, so no per-pixel bit expansion is needed.
 */
static int32_t yR5[32], yB5[32], uR5[32], uB5[32], vR5[32], vB5[32];
static int32_t yG6[64], uG6[64], vG6[64];

/* Hardware MJPEG state (owned by HTTP thread) */
static int mj_fd = -1;
static uint8_t *mj_buf;
static uint8_t *yuyv_tmp;

/* Hardware H.264 state (owned by RTSP thread) */
static int h264_fd = -1;
static uint8_t *h264_buf;
static uint8_t *nv12_tmp;
/* Cached copy of the current H.264 access unit (see h264_encode_frame) */
static uint8_t *au_buf;
static size_t au_cap;
static uint8_t g_sps[128], g_pps[128];
static size_t g_sps_len, g_pps_len;

static int g_http_port = DEF_HTTP_PORT;
static int g_rtsp_port = DEF_RTSP_PORT;
static int g_fps = DEF_FPS;
static const char *g_pidfile;   /* -p: PID file for the launcher */

static void on_signal(int sig)
{
	(void)sig;
	g_quit = 1;
}

static inline int clamp8(int v)
{
	return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static void tables_init(void)
{
	for (int i = 0; i < 32; i++) {
		int v = (i << 3) | (i >> 2);	/* 5-bit -> 8-bit */

		yR5[i] = 66 * v;  uR5[i] = -38 * v; vR5[i] = 112 * v;
		yB5[i] = 25 * v;  uB5[i] = 112 * v; vB5[i] = -18 * v;
	}
	for (int i = 0; i < 64; i++) {
		int v = (i << 2) | (i >> 4);	/* 6-bit -> 8-bit */

		yG6[i] = 129 * v; uG6[i] = -74 * v; vG6[i] = -94 * v;
	}
}

static uint64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/*
 * Byte-wise copy for data taken from arbitrary offsets (NAL payloads inside
 * the bitstream buffer, request substrings). glibc memcpy may issue word loads
 * from an unaligned source, which traps on C906 (BUS_ADRALN). The volatile
 * source also keeps the compiler from turning this loop back into memcpy().
 */
static void copy_bytes(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const volatile uint8_t *s = src;

	while (n--)
		*d++ = *s++;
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
	if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vi) ||
	    ioctl(fb_fd, FBIOGET_FSCREENINFO, &fi)) {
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

/* ---- Color conversion ---- */

/* RGB565 pixel -> Y/U/V contributions (sums of table terms, not yet shifted) */
static inline void rgb565_contrib(uint16_t p, int32_t *y, int32_t *u, int32_t *v)
{
	unsigned r = p >> 11, g = (p >> 5) & 0x3F, b = p & 0x1F;

	*y = yR5[r] + yG6[g] + yB5[b];
	*u = uR5[r] + uG6[g] + uB5[b];
	*v = vR5[r] + vG6[g] + vB5[b];
}

/* Packed YUYV (Y0 U Y1 V): one chroma pair per two pixels */
static void fb_to_yuyv(uint8_t *dst, uint32_t w, uint32_t h)
{
	for (uint32_t y = 0; y < h; y++) {
		const uint16_t *src = fb_mem + (size_t)y * fb_stride_px;
		uint8_t *d = dst + (size_t)y * w * 2;

		for (uint32_t x = 0; x < w; x += 2) {
			int32_t y0, u0, v0, y1, u1, v1;

			rgb565_contrib(src[x], &y0, &u0, &v0);
			rgb565_contrib(src[x + 1], &y1, &u1, &v1);

			d[0] = (uint8_t)clamp8(((y0 + 128) >> 8) + 16);
			d[1] = (uint8_t)clamp8(((u0 + u1 + 256) >> 9) + 128);
			d[2] = (uint8_t)clamp8(((y1 + 128) >> 8) + 16);
			d[3] = (uint8_t)clamp8(((v0 + v1 + 256) >> 9) + 128);
			d += 4;
		}
	}
}

/* NV12 (Y plane + interleaved UV), chroma from the 2x2 block average */
static void fb_to_nv12(uint8_t *dst)
{
	uint8_t *yp = dst;
	uint8_t *uvp = dst + ENC_W * ENC_H;

	for (uint32_t y = 0; y < ENC_H; y += 2) {
		const uint16_t *r0 = fb_mem + (size_t)y * fb_stride_px;
		const uint16_t *r1 = r0 + fb_stride_px;
		uint8_t *yrow0 = yp + (size_t)y * ENC_W;
		uint8_t *yrow1 = yrow0 + ENC_W;
		uint8_t *uvrow = uvp + (size_t)(y >> 1) * ENC_W;

		for (uint32_t x = 0; x < ENC_W; x += 2) {
			int32_t y0, u0, v0, y1, u1, v1, y2, u2, v2, y3, u3, v3;

			rgb565_contrib(r0[x], &y0, &u0, &v0);
			rgb565_contrib(r0[x + 1], &y1, &u1, &v1);
			rgb565_contrib(r1[x], &y2, &u2, &v2);
			rgb565_contrib(r1[x + 1], &y3, &u3, &v3);

			yrow0[x]     = (uint8_t)clamp8(((y0 + 128) >> 8) + 16);
			yrow0[x + 1] = (uint8_t)clamp8(((y1 + 128) >> 8) + 16);
			yrow1[x]     = (uint8_t)clamp8(((y2 + 128) >> 8) + 16);
			yrow1[x + 1] = (uint8_t)clamp8(((y3 + 128) >> 8) + 16);

			/* mean of the four contributions (sum / 4), then >> 8 */
			uvrow[x]     = (uint8_t)clamp8(((u0 + u1 + u2 + u3 + 512) >> 10) + 128);
			uvrow[x + 1] = (uint8_t)clamp8(((v0 + v1 + v2 + v3 + 512) >> 10) + 128);
		}
	}
}

/* ---- Socket helpers ---- */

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

static int listen_tcp(uint16_t port)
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

/* =========================================================================
 * Part 1: HTTP / MJPEG Server
 * ========================================================================= */

static int mjpeg_init(void)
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
	yuyv_tmp = malloc((size_t)fb_w * fb_h * 2);
	if (!yuyv_tmp)
		return -1;
	return 0;
}

static int capture_jpeg(const uint8_t **jpg, uint32_t *len)
{
	struct bflb_mjpeg_encode req;

	fb_to_yuyv(yuyv_tmp, fb_w, fb_h);
	memcpy(mj_buf, yuyv_tmp, (size_t)fb_w * fb_h * 2);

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

static void http_send_simple(int fd, int code, const char *text, const char *body)
{
	char hdr[256];
	int n = snprintf(hdr, sizeof(hdr),
			 "HTTP/1.0 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\n"
			 "Connection: close\r\n\r\n", code, text, strlen(body));
	send_all(fd, hdr, n);
	send_all(fd, body, strlen(body));
}

static const char index_html[] =
	"<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
	"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
	"<title>M1s Screen Stream</title>"
	"<style>body{margin:0;background:#111;color:#eee;font-family:sans-serif;text-align:center}"
	"img{max-width:100%;height:auto;border:1px solid #333;margin-top:12px}"
	"a{display:inline-block;margin:10px;padding:10px 18px;background:#2563eb;color:#fff;"
	"text-decoration:none;border-radius:8px}p{color:#aaa;font-size:14px}"
	"code{background:#222;padding:2px 6px;border-radius:4px;color:#93c5fd}</style></head><body>"
	"<h2>M1s Screen Stream (MJPEG + RTSP H.264)</h2>"
	"<img src=\"/stream\" alt=\"live\"><br>"
	"<a href=\"/snapshot.jpg?dl=1\">Download Snapshot</a>"
	"<a href=\"/stream\">MJPEG Stream</a>"
	"<p>Camera RTSP: run <code>m1s_cam_stream</code> then "
	"<code>ffplay -rtsp_transport tcp rtsp://DEVICE_IP:8554/cam</code></p>"
	"</body></html>";

static void http_handle_client(int fd)
{
	char req[2048];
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
	if (!used || strncmp(req, "GET ", 4) != 0) {
		http_send_simple(fd, 405, "Method Not Allowed", "GET only\n");
		return;
	}

	const char *path = req + 4;
	const char *end = strchr(path, ' ');
	char target[256] = {0};
	size_t tl = end ? (size_t)(end - path) : 0;

	if (tl >= sizeof(target))
		tl = sizeof(target) - 1;
	copy_bytes(target, path, tl);

	if (!strcmp(target, "/") || !strncmp(target, "/index.html", 11)) {
		char hdr[200];
		int n = snprintf(hdr, sizeof(hdr),
				 "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
				 "Content-Length: %zu\r\nConnection: close\r\n\r\n",
				 sizeof(index_html) - 1);
		send_all(fd, hdr, n);
		send_all(fd, index_html, sizeof(index_html) - 1);
	} else if (!strncmp(target, "/snapshot.jpg", 13)) {
		const uint8_t *jpg;
		uint32_t len;
		char hdr[320];
		int dl = strstr(target, "dl=1") != NULL;

		if (capture_jpeg(&jpg, &len)) {
			http_send_simple(fd, 500, "Internal Server Error", "encode failed\n");
			return;
		}
		int n = snprintf(hdr, sizeof(hdr),
				 "HTTP/1.0 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n"
				 "Cache-Control: no-cache\r\n%sConnection: close\r\n\r\n",
				 len,
				 dl ? "Content-Disposition: attachment; filename=\"m1s_screen.jpg\"\r\n" : "");
		if (send_all(fd, hdr, n) == 0)
			send_all(fd, jpg, len);
	} else if (!strncmp(target, "/stream", 7)) {
		static const char hdr[] =
			"HTTP/1.0 200 OK\r\nCache-Control: no-cache\r\nPragma: no-cache\r\n"
			"Content-Type: multipart/x-mixed-replace; boundary=m1sframe\r\n"
			"Connection: close\r\n\r\n";
		char part[160];
		const uint8_t *jpg;
		uint32_t len;

		if (send_all(fd, hdr, sizeof(hdr) - 1))
			return;
		{
			const uint64_t frame_period_us =
				1000000ULL / (uint64_t)(g_fps > 0 ? g_fps : 5);

			while (!g_quit) {
				uint64_t t0 = now_us();

				if (capture_jpeg(&jpg, &len))
					break;
				int n = snprintf(part, sizeof(part),
						 "--m1sframe\r\nContent-Type: image/jpeg\r\n"
						 "Content-Length: %u\r\n\r\n", len);
				if (send_all(fd, part, n) || send_all(fd, jpg, len) ||
				    send_all(fd, "\r\n", 2))
					break;
				{
					uint64_t elapsed = now_us() - t0;

					if (elapsed < frame_period_us)
						usleep((useconds_t)(frame_period_us - elapsed));
				}
			}
		}
	} else {
		http_send_simple(fd, 404, "Not Found", "not found\n");
	}
}

static void *http_thread(void *arg)
{
	(void)arg;
	int ls = listen_tcp((uint16_t)g_http_port);

	if (ls < 0)
		return NULL;

	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
	setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	printf("[HTTP] MJPEG server listening on :%d  (/, /snapshot.jpg, /stream)\n", g_http_port);
	fflush(stdout);

	while (!g_quit) {
		int c = accept(ls, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
				continue;
			usleep(100000);
			continue;
		}
		int one = 1;
		setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		http_handle_client(c);
		shutdown(c, SHUT_RDWR);
		close(c);
	}
	close(ls);
	return NULL;
}

/* =========================================================================
 * Part 2: RTSP / H.264 Server (RTP/AVP/TCP interleaved, RFC 6184)
 * ========================================================================= */

static size_t base64_encode(const uint8_t *in, size_t len, char *out)
{
	static const char tbl[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t i = 0, j = 0;

	while (i < len) {
		uint32_t a = in[i++];
		uint32_t b = (i < len) ? in[i++] : 0;
		uint32_t c = (i < len) ? in[i++] : 0;
		uint32_t t = (a << 16) | (b << 8) | c;

		out[j++] = tbl[(t >> 18) & 0x3F];
		out[j++] = tbl[(t >> 12) & 0x3F];
		out[j++] = tbl[(t >> 6) & 0x3F];
		out[j++] = tbl[t & 0x3F];
	}
	if (len % 3 == 1) {
		out[j - 2] = '=';
		out[j - 1] = '=';
	} else if (len % 3 == 2) {
		out[j - 1] = '=';
	}
	out[j] = '\0';
	return j;
}

static int find_start_code(const uint8_t *buf, size_t len, size_t pos, size_t *sc_len)
{
	for (size_t i = pos; i + 3 < len; i++) {
		if (buf[i] == 0 && buf[i + 1] == 0) {
			if (buf[i + 2] == 1) {
				*sc_len = 3;
				return (int)i;
			}
			if (buf[i + 2] == 0 && buf[i + 3] == 1) {
				*sc_len = 4;
				return (int)i;
			}
		}
	}
	return -1;
}

static void extract_sps_pps(const uint8_t *bs, size_t len)
{
	size_t sc_len = 0;
	int pos = find_start_code(bs, len, 0, &sc_len);

	while (pos >= 0) {
		size_t nal_start = (size_t)pos + sc_len;
		size_t next_sc_len = 0;
		int next_pos = find_start_code(bs, len, nal_start, &next_sc_len);
		size_t nal_end = (next_pos >= 0) ? (size_t)next_pos : len;
		size_t nal_len = nal_end - nal_start;

		if (nal_len > 0) {
			uint8_t ntype = bs[nal_start] & 0x1F;
			if (ntype == 7 && nal_len <= sizeof(g_sps)) {
				copy_bytes(g_sps, bs + nal_start, nal_len);
				g_sps_len = nal_len;
			} else if (ntype == 8 && nal_len <= sizeof(g_pps)) {
				copy_bytes(g_pps, bs + nal_start, nal_len);
				g_pps_len = nal_len;
			}
		}
		pos = next_pos;
		sc_len = next_sc_len;
	}
}

/*
 * Encode the current framebuffer. force_idr asks the encoder for an IDR frame
 * (client join, or resync after dropped frames). The access unit is then
 * copied out of the device buffer into au_buf.
 */
static int h264_encode_frame(int force_idr, uint32_t *out_len, int *is_idr)
{
	struct bflb_h264_encode req;

	fb_to_nv12(nv12_tmp);
	memcpy(h264_buf + BFLB_H264_IN_Y_OFFSET, nv12_tmp, ENC_IN_SIZE);

	memset(&req, 0, sizeof(req));
	req.width = ENC_W;
	req.height = ENC_H;
	req.flags = force_idr ? BFLB_H264_FLAG_FORCE_IDR : 0;
	if (ioctl(h264_fd, BFLB_H264_IOC_ENCODE, &req) < 0) {
		perror("BFLB_H264_IOC_ENCODE");
		return -1;
	}
	if (req.bs_len > au_cap)
		return -1;

	/*
	 * Bulk copy out of the device bitstream. Both ends are aligned (the mmap
	 * and BFLB_H264_BS_OFFSET are page/2 MB aligned, au_buf is malloc'd), so
	 * glibc memcpy is safe. Parsing and RTP packing then run on cached RAM.
	 */
	memcpy(au_buf, h264_buf + req.bs_offset, req.bs_len);
	*out_len = req.bs_len;
	*is_idr = (req.frame_type == BFLB_H264_FRAME_I);
	return 0;
}

static int h264_init(void)
{
	uint32_t len = 0;
	int is_idr = 0;

	h264_fd = open(H264_DEV, O_RDWR);
	if (h264_fd < 0) {
		perror("open " H264_DEV);
		return -1;
	}
	h264_buf = mmap(NULL, BFLB_H264_BUF_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, h264_fd, 0);
	if (h264_buf == MAP_FAILED) {
		perror("mmap " H264_DEV);
		h264_buf = NULL;
		return -1;
	}
	nv12_tmp = malloc(ENC_IN_SIZE);
	au_buf = malloc(BFLB_H264_BS_SIZE);
	au_cap = BFLB_H264_BS_SIZE;
	if (!nv12_tmp || !au_buf)
		return -1;

	/* Pre-encode one frame to capture SPS/PPS for the RTSP DESCRIBE SDP */
	if (h264_encode_frame(0, &len, &is_idr) == 0)
		extract_sps_pps(au_buf, len);

	return 0;
}

/* Bytes queued for this TCP socket and not yet acknowledged */
static int tcp_backlog(int fd)
{
	int queued = 0;

	if (ioctl(fd, SIOCOUTQ, &queued) < 0)
		return 0;
	return queued;
}

/*
 * One interleaved RTP packet: '$' ch len(2) | RTP header(12) | pre | payload.
 * Assembled in one buffer so each packet is a single send().
 */
static int send_rtp_pkt(int fd, uint8_t ch, uint16_t seq, uint32_t ts, uint32_t ssrc,
			int marker, const uint8_t *pre, size_t npre,
			const uint8_t *payload, size_t len)
{
	uint8_t pkt[4 + RTP_HDR_LEN + RTP_MTU];
	size_t body = RTP_HDR_LEN + npre + len;

	if (npre + len > RTP_MTU)
		return -1;

	/* RTSP interleaved frame header */
	pkt[0] = '$';
	pkt[1] = ch;
	pkt[2] = (uint8_t)(body >> 8);
	pkt[3] = (uint8_t)(body & 0xFF);

	/* RTP header (PT=96) */
	pkt[4]  = 0x80;
	pkt[5]  = (uint8_t)((marker ? 0x80 : 0x00) | 96);
	pkt[6]  = (uint8_t)(seq >> 8);
	pkt[7]  = (uint8_t)(seq & 0xFF);
	pkt[8]  = (uint8_t)(ts >> 24);
	pkt[9]  = (uint8_t)(ts >> 16);
	pkt[10] = (uint8_t)(ts >> 8);
	pkt[11] = (uint8_t)(ts & 0xFF);
	pkt[12] = (uint8_t)(ssrc >> 24);
	pkt[13] = (uint8_t)(ssrc >> 16);
	pkt[14] = (uint8_t)(ssrc >> 8);
	pkt[15] = (uint8_t)(ssrc & 0xFF);

	/* payload sits at arbitrary offsets inside the AU: byte-wise copy */
	copy_bytes(pkt + 16, pre, npre);
	copy_bytes(pkt + 16 + npre, payload, len);
	return send_all(fd, pkt, 16 + npre + len);
}

static int send_nal_rtp(int fd, uint8_t ch, uint16_t *seq, uint32_t ts,
			uint32_t ssrc, int is_last_nal, const uint8_t *nal, size_t len)
{
	if (len == 0)
		return 0;

	if (len <= RTP_MTU)
		return send_rtp_pkt(fd, ch, (*seq)++, ts, ssrc, is_last_nal, NULL, 0, nal, len);

	/* RFC 6184 FU-A fragmentation */
	uint8_t nri = nal[0] & 0x60;
	uint8_t ntype = nal[0] & 0x1F;
	const uint8_t *p = nal + 1;
	size_t rem = len - 1;
	int first = 1;

	while (rem > 0) {
		size_t chunk = rem > (RTP_MTU - 2) ? (RTP_MTU - 2) : rem;
		int last = (chunk == rem);
		uint8_t fu[2];

		fu[0] = (uint8_t)(nri | 28);	/* FU indicator */
		fu[1] = (uint8_t)((first ? 0x80 : 0x00) | (last ? 0x40 : 0x00) | ntype);

		if (send_rtp_pkt(fd, ch, (*seq)++, ts, ssrc, last && is_last_nal, fu, 2, p, chunk))
			return -1;

		p += chunk;
		rem -= chunk;
		first = 0;
	}
	return 0;
}

static int send_access_unit_rtp(int fd, uint8_t ch, uint16_t *seq, uint32_t ts,
				uint32_t ssrc, const uint8_t *bs, size_t len)
{
	size_t sc_len = 0;
	int pos = find_start_code(bs, len, 0, &sc_len);

	while (pos >= 0) {
		size_t nal_start = (size_t)pos + sc_len;
		size_t next_sc_len = 0;
		int next_pos = find_start_code(bs, len, nal_start, &next_sc_len);
		size_t nal_end = (next_pos >= 0) ? (size_t)next_pos : len;
		int is_last = (next_pos < 0);

		if (nal_end > nal_start) {
			if (send_nal_rtp(fd, ch, seq, ts, ssrc, is_last,
					 bs + nal_start, nal_end - nal_start))
				return -1;
		}
		pos = next_pos;
		sc_len = next_sc_len;
	}
	return 0;
}

static int parse_cseq(const char *req)
{
	const char *p = strstr(req, "CSeq:");

	if (!p)
		p = strstr(req, "cseq:");
	return p ? atoi(p + 5) : 1;
}

static void rtsp_handle_client(int fd)
{
	char req[2048], resp[1024], sdp[512];
	uint8_t rtp_ch = 0;
	int playing = 0;
	uint16_t seq = 1;
	uint64_t sess_t0 = 0;	/* PLAY time: RTP timestamps are relative to it */
	int need_idr = 1;	/* the first frame of a session must be an IDR */
	const uint32_t ssrc = 0x4D315338U; /* "M1S8" */
	const uint64_t frame_period_us = 1000000ULL / (uint64_t)(g_fps > 0 ? g_fps : 10);

	while (!g_quit) {
		if (!playing) {
			struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
			size_t used = 0;

			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			while (used < sizeof(req) - 1) {
				ssize_t n = recv(fd, req + used, sizeof(req) - 1 - used, 0);
				if (n <= 0)
					return;
				used += (size_t)n;
				req[used] = '\0';
				if (strstr(req, "\r\n\r\n"))
					break;
			}

			int cseq = parse_cseq(req);

			if (!strncmp(req, "OPTIONS ", 8)) {
				int n = snprintf(resp, sizeof(resp),
						 "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
						 "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n\r\n",
						 cseq);
				if (send_all(fd, resp, n))
					return;
			} else if (!strncmp(req, "DESCRIBE ", 9)) {
				char sps_b64[200] = "", pps_b64[200] = "";
				char fmtp[440] = "";

				if (g_sps_len && g_pps_len) {
					base64_encode(g_sps, g_sps_len, sps_b64);
					base64_encode(g_pps, g_pps_len, pps_b64);
					snprintf(fmtp, sizeof(fmtp),
						 "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=%s,%s\r\n",
						 sps_b64, pps_b64);
				} else {
					snprintf(fmtp, sizeof(fmtp),
						 "a=fmtp:96 packetization-mode=1\r\n");
				}
				int sdp_len = snprintf(sdp, sizeof(sdp),
						       "v=0\r\n"
						       "o=- 0 0 IN IP4 0.0.0.0\r\n"
						       "s=M1s Screen H264\r\n"
						       "c=IN IP4 0.0.0.0\r\n"
						       "t=0 0\r\n"
						       "m=video 0 RTP/AVP 96\r\n"
						       "a=rtpmap:96 H264/90000\r\n"
						       "%s"
						       "a=control:track0\r\n",
						       fmtp);
				int n = snprintf(resp, sizeof(resp),
						 "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
						 "Content-Type: application/sdp\r\n"
						 "Content-Length: %d\r\n\r\n%s",
						 cseq, sdp_len, sdp);
				if (send_all(fd, resp, n))
					return;
			} else if (!strncmp(req, "SETUP ", 6)) {
				if (!strstr(req, "TCP")) {
					int n = snprintf(resp, sizeof(resp),
							 "RTSP/1.0 461 Unsupported Transport\r\n"
							 "CSeq: %d\r\n\r\n", cseq);
					send_all(fd, resp, n);
					return;
				}
				const char *il = strstr(req, "interleaved=");
				if (il)
					rtp_ch = (uint8_t)atoi(il + 12);
				int n = snprintf(resp, sizeof(resp),
						 "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
						 "Transport: RTP/AVP/TCP;unicast;interleaved=%u-%u\r\n"
						 "Session: 12345678\r\n\r\n",
						 cseq, rtp_ch, rtp_ch + 1);
				if (send_all(fd, resp, n))
					return;
			} else if (!strncmp(req, "PLAY ", 5)) {
				int n = snprintf(resp, sizeof(resp),
						 "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
						 "Session: 12345678\r\n"
						 "Range: npt=0.000-\r\n\r\n", cseq);
				if (send_all(fd, resp, n))
					return;
				playing = 1;
				sess_t0 = now_us();
				need_idr = 1;
				printf("[RTSP] client streaming started (%d fps)\n", g_fps);
				fflush(stdout);
			} else if (!strncmp(req, "TEARDOWN ", 9)) {
				int n = snprintf(resp, sizeof(resp),
						 "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
						 "Session: 12345678\r\n\r\n", cseq);
				send_all(fd, resp, n);
				return;
			} else {
				int n = snprintf(resp, sizeof(resp),
						 "RTSP/1.0 501 Not Implemented\r\nCSeq: %d\r\n\r\n", cseq);
				send_all(fd, resp, n);
			}
		} else {
			/* Streaming: one access unit per frame period */
			uint64_t t0 = now_us();
			char drain[256];
			ssize_t dn = recv(fd, drain, sizeof(drain) - 1, MSG_DONTWAIT);

			if (dn == 0)
				break;	/* peer closed */
			if (dn > 0) {
				drain[dn] = '\0';
				if (strstr(drain, "TEARDOWN"))
					break;
			}

			if (tcp_backlog(fd) > RTSP_LAG_LIMIT) {
				/*
				 * Client is behind: drop this frame rather than queue it (the
				 * queue is the latency). The next frame sent must be an IDR,
				 * otherwise it would reference the dropped one.
				 */
				need_idr = 1;
			} else {
				uint32_t bs_len = 0;
				int is_idr = 0;
				int forced = need_idr;

				if (h264_encode_frame(forced, &bs_len, &is_idr))
					break;
				if (forced && !is_idr)
					fprintf(stderr, "[RTSP] IDR requested, encoder returned P frame\n");
				need_idr = 0;

				/* RTP timestamp from capture time on a 90 kHz clock */
				uint32_t ts = (uint32_t)(((t0 - sess_t0) * 9ULL) / 100ULL);
				if (send_access_unit_rtp(fd, rtp_ch, &seq, ts, ssrc, au_buf, bs_len))
					break;
			}

			uint64_t elapsed = now_us() - t0;
			if (elapsed < frame_period_us)
				usleep((useconds_t)(frame_period_us - elapsed));
		}
	}

	if (playing) {
		printf("[RTSP] client disconnected\n");
		fflush(stdout);
	}
}

static void *rtsp_thread(void *arg)
{
	(void)arg;
	int ls = listen_tcp((uint16_t)g_rtsp_port);

	if (ls < 0)
		return NULL;

	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
	setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	printf("[RTSP] H.264 server listening on :%d  (rtsp://<ip>:%d/screen)\n",
	       g_rtsp_port, g_rtsp_port);
	fflush(stdout);

	while (!g_quit) {
		int c = accept(ls, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
				continue;
			usleep(100000);
			continue;
		}
		int one = 1;
		int sndbuf = RTSP_SNDBUF;
		setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		setsockopt(c, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
		rtsp_handle_client(c);
		shutdown(c, SHUT_RDWR);
		close(c);
	}
	close(ls);
	return NULL;
}

/* =========================================================================
 * Main
 * ========================================================================= */

static void usage(const char *prog)
{
	printf("Usage: %s [-h http_port] [-r rtsp_port] [-f fps] [-p pidfile]\n"
	       "  -h  HTTP/MJPEG port (default %d, 0=disable)\n"
	       "  -r  RTSP/H.264 port (default %d, 0=disable)\n"
	       "  -f  RTSP target FPS (default %d)\n"
	       "  -p  write our PID to this file while running (removed on exit)\n",
	       prog, DEF_HTTP_PORT, DEF_RTSP_PORT, DEF_FPS);
}

static void pidfile_write(void)
{
	FILE *f;

	if (!g_pidfile)
		return;
	f = fopen(g_pidfile, "w");
	if (!f)
		return;
	fprintf(f, "%d\n", (int)getpid());
	fclose(f);
}

static void pidfile_remove(void)
{
	if (g_pidfile)
		unlink(g_pidfile);
}

/* =========================================================================
 * Main
 * ========================================================================= */

int main(int argc, char **argv)
{
	int opt;
	pthread_t th_http = 0, th_rtsp = 0;
	int has_http = 0, has_rtsp = 0;

	while ((opt = getopt(argc, argv, "h:r:f:p:?")) != -1) {
		switch (opt) {
		case 'h': g_http_port = atoi(optarg); break;
		case 'r': g_rtsp_port = atoi(optarg); break;
		case 'f': g_fps = atoi(optarg); break;
		case 'p': g_pidfile = optarg; break;
		default:  usage(argv[0]); return 0;
		}
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	tables_init();
	if (fb_open())
		return 1;

	/* Only the requested engine is initialised, so only its kernel buffer is allocated */
	if (g_http_port > 0) {
		if (mjpeg_init() == 0) {
			if (pthread_create(&th_http, NULL, http_thread, NULL) == 0)
				has_http = 1;
		} else {
			fprintf(stderr, "[HTTP] MJPEG init failed, disabled\n");
		}
	}

	if (g_rtsp_port > 0) {
		if (fb_w == ENC_W && fb_h == ENC_H && h264_init() == 0) {
			if (pthread_create(&th_rtsp, NULL, rtsp_thread, NULL) == 0)
				has_rtsp = 1;
		} else {
			fprintf(stderr, "[RTSP] H.264 init failed, disabled\n");
		}
	}

	if (!has_http && !has_rtsp) {
		fprintf(stderr, "no streaming service started\n");
		return 1;
	}

	pidfile_write();
	if (has_http)
		pthread_join(th_http, NULL);
	if (has_rtsp)
		pthread_join(th_rtsp, NULL);
	pidfile_remove();

	free(yuyv_tmp);
	if (mj_buf) munmap(mj_buf, BFLB_MJPEG_BUF_SIZE);
	if (mj_fd >= 0) close(mj_fd);

	free(nv12_tmp);
	free(au_buf);
	if (h264_buf) munmap(h264_buf, BFLB_H264_BUF_SIZE);
	if (h264_fd >= 0) close(h264_fd);

	if (fb_mem) munmap(fb_mem, fb_mem_size);
	if (fb_fd >= 0) close(fb_fd);
	return 0;
}
