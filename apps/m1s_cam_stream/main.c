/*
 * m1s_cam_stream — OV2685 NV12 1280×720 → H.264 → RTSP TCP /cam
 *
 * Usage: m1s_cam_stream [-r rtsp_port] [-f fps] [-p pidfile]
 *   ffplay -rtsp_transport tcp rtsp://<ip>:8554/cam
 */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/sockios.h>

#include "bflb_cam.h"
#include "bflb_h264.h"
#include "ov2685_regs.h"

#define CAM_DEV		"/dev/bflb_cam"
#define H264_DEV	"/dev/bflb_h264"
#define DEF_RTSP_PORT	8554
#define DEF_FPS		10
#define ENC_W		1280
#define ENC_H		720
#define ENC_Y_SIZE	(ENC_W * ENC_H)
#define ENC_UV_SIZE	(ENC_Y_SIZE / 2)
#define ENC_IN_SIZE	(ENC_Y_SIZE + ENC_UV_SIZE)

#define RTP_MTU		1400
#define RTP_HDR_LEN	12
/* Keep TCP backlog small so lag stays low (~0.25s @ ~1Mbps). */
#define RTSP_LAG_LIMIT	(32 * 1024)
#define RTSP_SNDBUF	(32 * 1024)

#define GLB_BASE	0x20000000UL
#define GLB_MAP_SIZE	0x1000UL
#define GLB_CAM_CFG0	0x420
#define GLB_GPIO_CFG(n)	(0x8c4 + (n) * 4)
#define HBN_BASE	0x2000f000UL
#define HBN_PAD_CTRL_0	0x38
#define OV2685_ADDR	0x3C

static volatile sig_atomic_t g_quit;
static int g_rtsp_port = DEF_RTSP_PORT;
static int g_fps = DEF_FPS;
static const char *g_pidfile;

static int cam_fd = -1;
static uint8_t *cam_buf;
static uint32_t cam_buf_size, cam_y_size, cam_uv_size;

static int h264_fd = -1;
static uint8_t *h264_buf;
static uint8_t *au_buf;
static size_t au_cap;
static uint8_t g_sps[128], g_pps[128];
static size_t g_sps_len, g_pps_len;

static void on_signal(int sig)
{
	(void)sig;
	g_quit = 1;
}

static uint64_t now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void copy_bytes(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const volatile uint8_t *s = src;
	while (n--)
		*d++ = *s++;
}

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
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(s, 4) < 0) {
		perror("bind/listen");
		close(s);
		return -1;
	}
	return s;
}

static int tcp_backlog(int fd)
{
	int queued = 0;
	if (ioctl(fd, SIOCOUTQ, &queued) < 0)
		return 0;
	return queued;
}

/* ---- Sensor / GPIO ---- */

static int gpio_hw_init(void)
{
	int fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) { perror("open /dev/mem"); return -1; }
	volatile uint32_t *glb = mmap(NULL, GLB_MAP_SIZE, PROT_READ | PROT_WRITE,
				      MAP_SHARED, fd, GLB_BASE);
	close(fd);
	if (glb == MAP_FAILED) { perror("mmap GLB"); return -1; }

	uint32_t v = glb[GLB_CAM_CFG0 / 4];
	v &= ~((3u << 28) | (3u << 30));
	v |= (1u << 27) | (1u << 28) | (3u << 30);
	glb[GLB_CAM_CFG0 / 4] = v;
	glb[GLB_GPIO_CFG(33) / 4] = (31u << 8) | (1u << 2) | (1u << 1);

	uint32_t out0 = (11u << 8) | (1u << 6) | (1u << 2) | (1u << 1);
	uint32_t out1 = out0 | (1u << 24);
	glb[GLB_GPIO_CFG(40) / 4] = out1;
	glb[GLB_GPIO_CFG(41) / 4] = out0;
	usleep(10000);
	glb[GLB_GPIO_CFG(41) / 4] = out1;
	usleep(20000);
	munmap((void *)glb, GLB_MAP_SIZE);
	return 0;
}

static int hbn_aon_pad_40_41_disable(void)
{
	int fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) return -1;
	volatile uint8_t *pg = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
				    HBN_BASE & ~0xfffUL);
	close(fd);
	if (pg == MAP_FAILED) return -1;
	volatile uint32_t *hbn = (volatile uint32_t *)(pg + (HBN_BASE & 0xfffUL));
	uint32_t v = hbn[HBN_PAD_CTRL_0 / 4];
	hbn[HBN_PAD_CTRL_0 / 4] = v & ~((1U << 27) | (1U << 28) | (1U << 7) | (1U << 8));
	munmap((void *)pg, 0x1000);
	return 0;
}

static int sccb_write(int fd, uint16_t reg, uint8_t val)
{
	uint8_t buf[3] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xff), val };
	struct i2c_msg msg = { .addr = OV2685_ADDR, .flags = 0, .len = 3, .buf = buf };
	struct i2c_rdwr_ioctl_data data = { .msgs = &msg, .nmsgs = 1 };
	return ioctl(fd, I2C_RDWR, &data) < 0 ? -1 : 0;
}

static int sccb_read(int fd, uint16_t reg, uint8_t *val)
{
	uint8_t abuf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xff) };
	struct i2c_msg msgs[2] = {
		{ .addr = OV2685_ADDR, .flags = 0, .len = 2, .buf = abuf },
		{ .addr = OV2685_ADDR, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	struct i2c_rdwr_ioctl_data data = { .msgs = msgs, .nmsgs = 2 };
	return ioctl(fd, I2C_RDWR, &data) < 0 ? -1 : 0;
}

static int ov2685_init(void)
{
	int fd = open("/dev/i2c-0", O_RDWR);
	uint8_t id_h = 0, id_l = 0;
	if (fd < 0) { perror("open /dev/i2c-0"); return -1; }
	if (sccb_read(fd, 0x300A, &id_h) || sccb_read(fd, 0x300B, &id_l)) {
		close(fd);
		return -1;
	}
	if ((((uint16_t)id_h << 8) | id_l) != 0x2685) {
		fprintf(stderr, "OV2685 bad ID 0x%02x%02x\n", id_h, id_l);
		close(fd);
		return -1;
	}
	size_t n = sizeof(ov2685_yuv422_regs) / sizeof(ov2685_yuv422_regs[0]);
	for (size_t i = 0; i < n; i++) {
		uint16_t reg = ov2685_yuv422_regs[i][0];
		uint16_t val = ov2685_yuv422_regs[i][1];
		if (reg == 0xffff) {
			usleep((useconds_t)val * 1000u);
			continue;
		}
		if (sccb_write(fd, reg, (uint8_t)(val & 0xff))) {
			close(fd);
			return -1;
		}
	}
	close(fd);
	printf("[cam] OV2685 streaming 1600x1200 YUV422\n");
	return 0;
}

static int cam_init(void)
{
	struct bflb_cam_start st = {
		.src_width = 1600, .src_height = 1200,
		.out_width = ENC_W, .out_height = ENC_H,
		.buf_count = 1, /* save DMA: single NV12 slot (~1.4MB) */
	};

	cam_fd = open(CAM_DEV, O_RDWR);
	if (cam_fd < 0) { perror("open " CAM_DEV); return -1; }
	if (ioctl(cam_fd, BFLB_CAM_IOC_START, &st) < 0) {
		perror("BFLB_CAM_IOC_START");
		return -1;
	}
	cam_buf_size = st.buf_size;
	cam_y_size = st.y_size;
	cam_uv_size = st.uv_size;
	cam_buf = mmap(NULL, cam_buf_size, PROT_READ, MAP_SHARED, cam_fd, 0);
	if (cam_buf == MAP_FAILED) {
		perror("mmap cam");
		cam_buf = NULL;
		return -1;
	}
	if (ov2685_init())
		return -1;
	if (ioctl(cam_fd, BFLB_CAM_IOC_ENABLE) < 0) {
		perror("BFLB_CAM_IOC_ENABLE");
		return -1;
	}
	/* Apply saved picture controls from Settings → ISP (/etc/m1s_isp.conf). */
	{
		FILE *fp = fopen("/etc/m1s_isp.conf", "r");
		struct bflb_cam_isp isp = {
			.brightness = 18, .contrast = 120, .saturation = 125,
		};
		int bri = 18, con = 120, sat = 125, wbr = 0x98, wbb = 0x90;
		char line[128];
		int v, i2c;

		if (fp) {
			while (fgets(line, sizeof(line), fp)) {
				if (sscanf(line, "brightness=%d", &v) == 1)
					bri = v;
				else if (sscanf(line, "contrast=%d", &v) == 1)
					con = v;
				else if (sscanf(line, "saturation=%d", &v) == 1)
					sat = v;
				else if (sscanf(line, "wb_r=%d", &v) == 1)
					wbr = v;
				else if (sscanf(line, "wb_b=%d", &v) == 1)
					wbb = v;
			}
			fclose(fp);
		}
		isp.brightness = bri;
		isp.contrast = (unsigned)con;
		isp.saturation = (unsigned)sat;
		if (ioctl(cam_fd, BFLB_CAM_IOC_SET_ISP, &isp) == 0)
			printf("[cam] ISP yuv bri=%d con=%d sat=%d\n", bri, con, sat);
		i2c = open("/dev/i2c-0", O_RDWR);
		if (i2c >= 0) {
			sccb_write(i2c, 0x5186, (uint8_t)wbr);
			sccb_write(i2c, 0x5187, (uint8_t)wbb);
			close(i2c);
			printf("[cam] ISP awb r=%d b=%d\n", wbr, wbb);
		}
	}
	printf("[cam] NV12 %ux%u y=%u uv=%u buf=%u\n",
	       ENC_W, ENC_H, cam_y_size, cam_uv_size, cam_buf_size);
	return 0;
}

/* ---- H.264 ---- */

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
	if (len % 3 == 1) { out[j - 2] = '='; out[j - 1] = '='; }
	else if (len % 3 == 2) { out[j - 1] = '='; }
	out[j] = '\0';
	return j;
}

static int find_start_code(const uint8_t *buf, size_t len, size_t pos, size_t *sc_len)
{
	for (size_t i = pos; i + 3 < len; i++) {
		if (buf[i] == 0 && buf[i + 1] == 0) {
			if (buf[i + 2] == 1) { *sc_len = 3; return (int)i; }
			if (buf[i + 2] == 0 && buf[i + 3] == 1) { *sc_len = 4; return (int)i; }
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

static int h264_encode_frame(int force_idr, uint32_t *out_len, int *is_idr)
{
	struct bflb_cam_frame fr = { .timeout_ms = 500 };
	struct bflb_h264_encode req;

	if (ioctl(cam_fd, BFLB_CAM_IOC_GET_FRAME, &fr) < 0)
		return -1;

	memcpy(h264_buf + BFLB_H264_IN_Y_OFFSET, cam_buf + fr.offset, cam_y_size);
	/* CAM YUV420 chroma is already NV12 (UV); pass through to H.264. */
	memcpy(h264_buf + BFLB_H264_IN_Y_OFFSET + cam_y_size,
	       cam_buf + fr.uv_offset, cam_uv_size);
	ioctl(cam_fd, BFLB_CAM_IOC_POP_FRAME);
	/* Datetime OSD is blended in hardware (OSD_A) before NV12 capture. */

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
	memcpy(au_buf, h264_buf + req.bs_offset, req.bs_len);
	*out_len = req.bs_len;
	*is_idr = (req.frame_type == BFLB_H264_FRAME_I);
	return 0;
}

static int h264_open_dev(void)
{
	h264_fd = open(H264_DEV, O_RDWR);
	if (h264_fd < 0) { perror("open " H264_DEV); return -1; }
	h264_buf = mmap(NULL, BFLB_H264_BUF_SIZE, PROT_READ | PROT_WRITE,
			MAP_SHARED, h264_fd, 0);
	if (h264_buf == MAP_FAILED) {
		perror("mmap h264");
		h264_buf = NULL;
		return -1;
	}
	au_buf = malloc(BFLB_H264_BS_SIZE);
	au_cap = BFLB_H264_BS_SIZE;
	if (!au_buf)
		return -1;
	printf("[h264] device ready %ux%u (mmap %u KB)\n",
	       ENC_W, ENC_H, BFLB_H264_BUF_SIZE / 1024);
	return 0;
}

static int h264_warmup_sps(void)
{
	uint32_t len = 0;
	int is_idr = 0;

	if (h264_encode_frame(1, &len, &is_idr) == 0)
		extract_sps_pps(au_buf, len);
	printf("[h264] SPS=%zu PPS=%zu\n", g_sps_len, g_pps_len);
	return (g_sps_len && g_pps_len) ? 0 : -1;
}

/* ---- RTSP / RTP ---- */

static int send_rtp_pkt(int fd, uint8_t ch, uint16_t seq, uint32_t ts, uint32_t ssrc,
			int marker, const uint8_t *pre, size_t npre,
			const uint8_t *payload, size_t len)
{
	uint8_t pkt[4 + RTP_HDR_LEN + RTP_MTU];
	size_t body = RTP_HDR_LEN + npre + len;

	if (npre + len > RTP_MTU)
		return -1;
	pkt[0] = '$';
	pkt[1] = ch;
	pkt[2] = (uint8_t)(body >> 8);
	pkt[3] = (uint8_t)(body & 0xFF);
	pkt[4] = 0x80;
	pkt[5] = (uint8_t)((marker ? 0x80 : 0x00) | 96);
	pkt[6] = (uint8_t)(seq >> 8);
	pkt[7] = (uint8_t)(seq & 0xFF);
	pkt[8] = (uint8_t)(ts >> 24);
	pkt[9] = (uint8_t)(ts >> 16);
	pkt[10] = (uint8_t)(ts >> 8);
	pkt[11] = (uint8_t)(ts & 0xFF);
	pkt[12] = (uint8_t)(ssrc >> 24);
	pkt[13] = (uint8_t)(ssrc >> 16);
	pkt[14] = (uint8_t)(ssrc >> 8);
	pkt[15] = (uint8_t)(ssrc & 0xFF);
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

	uint8_t nri = nal[0] & 0x60;
	uint8_t ntype = nal[0] & 0x1F;
	const uint8_t *p = nal + 1;
	size_t rem = len - 1;
	int first = 1;

	while (rem > 0) {
		size_t chunk = rem > (RTP_MTU - 2) ? (RTP_MTU - 2) : rem;
		int last = (chunk == rem);
		uint8_t fu[2];
		fu[0] = (uint8_t)(nri | 28);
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
	uint64_t sess_t0 = 0;
	int need_idr = 1;
	const uint32_t ssrc = 0x43414D31U; /* "CAM1" */
	const uint64_t frame_period_us = 1000000ULL / (uint64_t)(g_fps > 0 ? g_fps : 15);
	int snd = RTSP_SNDBUF;
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof(snd));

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
				char sps_b64[200] = "", pps_b64[200] = "", fmtp[440];
				if (g_sps_len && g_pps_len) {
					base64_encode(g_sps, g_sps_len, sps_b64);
					base64_encode(g_pps, g_pps_len, pps_b64);
					snprintf(fmtp, sizeof(fmtp),
						 "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=%s,%s\r\n",
						 sps_b64, pps_b64);
				} else {
					snprintf(fmtp, sizeof(fmtp), "a=fmtp:96 packetization-mode=1\r\n");
				}
				int sdp_len = snprintf(sdp, sizeof(sdp),
						       "v=0\r\n"
						       "o=- 0 0 IN IP4 0.0.0.0\r\n"
						       "s=M1s Camera H264\r\n"
						       "c=IN IP4 0.0.0.0\r\n"
						       "t=0 0\r\n"
						       "m=video 0 RTP/AVP 96\r\n"
						       "a=rtpmap:96 H264/90000\r\n"
						       "a=framesize:96 %d-%d\r\n"
						       "%s"
						       "a=control:track0\r\n",
						       ENC_W, ENC_H, fmtp);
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
				printf("[RTSP] PLAY %dx%d @ %d fps\n", ENC_W, ENC_H, g_fps);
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
			uint64_t t0 = now_us();
			char drain[256];
			ssize_t dn = recv(fd, drain, sizeof(drain) - 1, MSG_DONTWAIT);
			if (dn == 0)
				break;
			if (dn > 0) {
				drain[dn] = '\0';
				if (strstr(drain, "TEARDOWN"))
					break;
			}
			if (tcp_backlog(fd) > RTSP_LAG_LIMIT) {
				need_idr = 1;
			} else {
				uint32_t bs_len = 0;
				int is_idr = 0;
				if (h264_encode_frame(need_idr, &bs_len, &is_idr)) {
					usleep(5000);
					continue;
				}
				need_idr = 0;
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

static void usage(const char *prog)
{
	printf("Usage: %s [-r rtsp_port] [-f fps] [-p pidfile]\n"
	       "  -r  RTSP port (default %d)\n"
	       "  -f  target FPS (default %d)\n"
	       "  URI: rtsp://<ip>:%d/cam\n",
	       prog, DEF_RTSP_PORT, DEF_FPS, DEF_RTSP_PORT);
}

int main(int argc, char **argv)
{
	int opt;

	while ((opt = getopt(argc, argv, "r:f:p:h")) != -1) {
		switch (opt) {
		case 'r': g_rtsp_port = atoi(optarg); break;
		case 'f': g_fps = atoi(optarg); break;
		case 'p': g_pidfile = optarg; break;
		default: usage(argv[0]); return 1;
		}
	}
	if (g_fps < 1) g_fps = DEF_FPS;
	if (g_rtsp_port <= 0) {
		fprintf(stderr, "rtsp port required\n");
		return 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	if (g_pidfile) {
		FILE *f = fopen(g_pidfile, "w");
		if (f) {
			fprintf(f, "%d\n", (int)getpid());
			fclose(f);
		}
	}

	/* Prefer China Standard Time if TZ is unset (board ships /etc/TZ=CST-8). */
	if (!getenv("TZ"))
		setenv("TZ", "CST-8", 0);
	tzset();

	if (gpio_hw_init() || hbn_aon_pad_40_41_disable())
		return 1;
	/* Open H.264 before cam so IN+BS DMA is reserved before the NV12 rings. */
	if (h264_open_dev())
		return 1;
	if (cam_init())
		return 1;
	if (h264_warmup_sps())
		fprintf(stderr, "[h264] warning: SPS/PPS not captured yet\n");

	int ls = listen_tcp((uint16_t)g_rtsp_port);
	if (ls < 0)
		return 1;
	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
	setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	printf("[RTSP] camera H.264 on :%d  (rtsp://<ip>:%d/cam) %dx%d @%dfps\n",
	       g_rtsp_port, g_rtsp_port, ENC_W, ENC_H, g_fps);
	fflush(stdout);

	while (!g_quit) {
		int c = accept(ls, NULL, NULL);
		if (c < 0) {
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
				continue;
			usleep(100000);
			continue;
		}
		rtsp_handle_client(c);
		close(c);
	}

	close(ls);
	free(au_buf);
	if (h264_buf) munmap(h264_buf, BFLB_H264_BUF_SIZE);
	if (h264_fd >= 0) close(h264_fd);
	if (cam_buf) munmap(cam_buf, cam_buf_size);
	if (cam_fd >= 0) {
		ioctl(cam_fd, BFLB_CAM_IOC_STOP);
		close(cam_fd);
	}
	if (g_pidfile)
		unlink(g_pidfile);
	return 0;
}
