/*
 * m1s_cam_stream — OV2685 RAW10 → DSP2 ISP → NV12 → H.264 → RTSP TCP /cam
 *
 * Usage:
 *   m1s_cam_stream [-r rtsp_port] [-f fps] [-p pidfile] [-t] [-2]
 *   m1s_cam_stream -d [-H http_port]          # ISP debug HTTP (NV12/PGM/stats)
 *   m1s_cam_stream -d -n N [-o /tmp/isp_dbg]  # one-shot dump N frames, exit
 *   m1s_cam_stream -d [-S 800x600]            # optional low-res (1-lane default)
 *   ffplay -rtsp_transport tcp rtsp://<ip>:8554/cam
 *   wget http://<ip>:8080/y.pgm   /  /nv12  /stats  /regs
 *
 * Default: 1-lane RAW10 → DSP2 ISP → 1280x720 NV12 → H.264 RTSP.
 * Picture: /etc/m1s_isp.conf (bri/con/sat + wb_r/wb_b); SIGHUP reloads live.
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
#include "isp_loop.h"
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
static volatile sig_atomic_t g_reload_isp;
static int g_rtsp_port = DEF_RTSP_PORT;
static int g_fps = DEF_FPS;
static const char *g_pidfile;
static int g_csi_lanes = 1;		/* default: proven 1-lane + mainline PLL */
static int g_sns_w = 1600;
static int g_sns_h = 1200;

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
	if (sig == SIGHUP) {
		g_reload_isp = 1;
		return;
	}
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
	const uint16_t (*regs)[2];
	size_t n, i;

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
	if (g_csi_lanes == 1 && g_sns_w == 800 && g_sns_h == 600) {
		regs = ov2685_raw10_1lane_800x600_regs;
		n = sizeof(ov2685_raw10_1lane_800x600_regs) /
		    sizeof(ov2685_raw10_1lane_800x600_regs[0]);
	} else if (g_csi_lanes == 1) {
		regs = ov2685_raw10_1lane_regs;
		n = sizeof(ov2685_raw10_1lane_regs) /
		    sizeof(ov2685_raw10_1lane_regs[0]);
		g_sns_w = 1600;
		g_sns_h = 1200;
	} else {
		regs = ov2685_raw10_regs;
		n = sizeof(ov2685_raw10_regs) / sizeof(ov2685_raw10_regs[0]);
		g_sns_w = 1600;
		g_sns_h = 1200;
	}
	for (i = 0; i < n; i++) {
		uint16_t reg = regs[i][0];
		uint16_t val = regs[i][1];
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
	printf("[cam] OV2685 streaming %dx%d RAW10 %d-lane (ISP path RAW+DSP2)\n",
	       g_sns_w, g_sns_h, g_csi_lanes);
	return 0;
}

/* After bflb_cam hw_start (always programs 2-lane), force CSI back to 1-lane. */
static void csi_apply_1lane(void)
{
	int mem = open("/dev/mem", O_RDWR | O_SYNC);
	volatile uint32_t *csi, *dvp;
	uint32_t mipi, dphy;

	if (mem < 0)
		return;
	csi = mmap(NULL, 0x100, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0x3001a000UL);
	dvp = mmap(NULL, 0x100, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0x30012800UL);
	close(mem);
	if (csi == MAP_FAILED)
		return;
	if (dvp != MAP_FAILED)
		dvp[0] &= ~1U; /* pause TSRC while reprogramming CSI */
	csi[0] &= ~1U; /* CSI_EN off */
	/* Full DPHY lane disable + reset_n pulse (match bflb_cam hw_start) */
	dphy = csi[0x80 / 4];
	dphy &= ~((1U << 0) | (1U << 1) | (1U << 2) | (1U << 12) | (1U << 13));
	csi[0x80 / 4] = dphy;
	dphy &= ~(1U << 31);
	csi[0x80 / 4] = dphy;
	usleep(10);
	dphy |= (1U << 31);
	csi[0x80 / 4] = dphy;
	/* MIPI: lane_num=0, sync_sp + unpack */
	mipi = csi[0];
	mipi &= ~((0x3U << 1) | (1U << 3) | (1U << 4) | (1U << 5) | (1U << 6) |
		  (0x3U << 12));
	mipi |= (1U << 5) | (1U << 6);
	csi[0] = mipi;
	csi[0x18 / 4] = 0x3fU; /* INT clear */
	csi[0] |= 1U; /* enable */
	/* DPHY: CL + DL0 only */
	dphy = csi[0x80 / 4];
	dphy |= (1U << 0) | (1U << 2) | (1U << 12);
	dphy &= ~((1U << 1) | (1U << 13));
	csi[0x80 / 4] = dphy;
	if (dvp != MAP_FAILED) {
		dvp[0] |= 1U;
		munmap((void *)dvp, 0x100);
	}
	mipi = csi[0];
	dphy = csi[0x80 / 4];
	munmap((void *)csi, 0x100);
	printf("[cam] CSI forced 1-lane MIPI=0x%08x DPHY=0x%08x\n", mipi, dphy);
}

static int cam_init(void)
{
	struct bflb_cam_start st = {
		.src_width = (uint32_t)g_sns_w, .src_height = (uint32_t)g_sns_h,
		.out_width = ENC_W, .out_height = ENC_H,
		.buf_count = 1, /* single NV12 slot (~1.4MB); dual often OOMs */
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
	/* 1-lane: program CSI before sensor 0x0100=1 (live poke order that locks). */
	if (g_csi_lanes == 1)
		csi_apply_1lane();
	if (ov2685_init())
		return -1;
	if (ioctl(cam_fd, BFLB_CAM_IOC_ENABLE) < 0) {
		perror("BFLB_CAM_IOC_ENABLE");
		return -1;
	}
	/*
	 * ISP TG + Bayer + PIX_DATA after ENABLE.
	 * Empirically tot_w from DSP2_Calc_Total_Width(fps=15)≈4168 kills frames;
	 * Bouffalo HAL uses pix_clk≈66MHz: tot_w = HTS*DSP2/pix + 48 ≈ 2109, and
	 * sensor HTS 1700 also produces frames. Prefer sns*clk formula; keep ≤4000.
	 * pattern_mode[31:16]=ACT_HSIZE must match active width.
	 */
	{
		int mem = open("/dev/mem", O_RDWR | O_SYNC);
		if (mem >= 0) {
			volatile uint32_t *dsp2 = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
						       MAP_SHARED, mem, 0x30011000UL);
			volatile uint32_t *misc = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
						       MAP_SHARED, mem, 0x30010000UL);
			volatile uint32_t *dvp = mmap(NULL, 0x100, PROT_READ | PROT_WRITE,
						      MAP_SHARED, mem, 0x30012800UL);
			close(mem);
			if (dsp2 != MAP_FAILED && misc != MAP_FAILED) {
				const uint32_t tot_h = 1294, hts = 1700;
				const uint32_t act_w = (uint32_t)g_sns_w;
				const uint32_t act_h = (uint32_t)g_sns_h;
				const uint32_t dsp2_clk = 80000000U, pix_clk = 66000000U;
				/*
				 * Board CB sweep: HTS*DSP2/pix (no +48) ≈2060 maximizes
				 * vertical structure; Bouffalo +48≈2108 is worse here.
				 * Still hx≲hy (CSI line shear ~1.5px/line) — not upright yet.
				 */
				uint32_t tot_w = (uint32_t)((uint64_t)hts * dsp2_clk / pix_clk) & ~1U;
				uint32_t v;
				if (tot_w < act_w + 64)
					tot_w = (act_w + 64) & ~1U;
				if (tot_w > 4000)
					tot_w = 2060;
				/* VBLANK_NO_TOGGLE + act_vsync_rst */
				dsp2[0x08 / 4] = (1U << 24) | (3U << 20);
				dsp2[0x0c / 4] = (tot_w & 0xffffU) | ((tot_h & 0xffffU) << 16);
				dsp2[0x10 / 4] = (act_w & 0xffffU) << 16;
				dsp2[0x14 / 4] = (act_h & 0xffffU) << 16;
				dsp2[0x18 / 4] = (act_w & 0xffffU) << 16;
				dsp2[0x1c / 4] = (act_h & 0xffffU) << 16;
				/* Bayer BG + ACT_HSIZE (lpid_sel|lid_inv|pid_inv) */
				dsp2[0x110 / 4] = ((act_w & 0xffffU) << 16) | (1U << 10) | (1U << 9) | (1U << 8);
				/*
				 * Upstream stage DSP2_Misc_Config (B0+ / NEW_ARCH):
				 * 10-bit on DVP[0:9] → mask 0x3FF, left-shift 2.
				 * A0 path used 0xFFC/<<6; wrong for this silicon.
				 */
				v = misc[0x4 / 4];
				v &= ~((0xfffU) | (0xfU << 16) | (1U << 20));
				v |= 0x3ffU | (2U << 16) | (1U << 31);
				misc[0x4 / 4] = v;
				/*
				 * ENABLE_DVP_RESHAPE + TG HVCTRL (same as bflb_cam.c).
				 * Without this, CAM validY stays 0 after cold start / kill -9.
				 * Pair with DVP_TSRC snsr_vsync_inv=0.
				 */
				misc[0x2c / 4] = misc[0x2c / 4] | (1U << 7); /* CLR */
				misc[0x2c / 4] = (2U << 0) | (1U << 6) | (1U << 8); /* TGL|VSYNC_INV|EN */
				dsp2[0x34 / 4] = (1U << 3) | (1U << 7); /* START|OSTART */
				if (dvp != MAP_FAILED) {
					uint32_t d = dvp[0];
					d &= ~((0x7U << 16) | (0x3fU << 20));
					d &= ~(1U << 5); /* snsr_vsync_inv=0 with reshape */
					dvp[0] = d;
				}
				printf("[cam] ISP TG tot_w=%u act=%ux%u PIX=0x%08x BAYER=0x%08x RSHP=0x%08x HV=0x%08x\n",
				       tot_w, act_w, act_h, v, dsp2[0x110 / 4],
				       misc[0x2c / 4], dsp2[0x34 / 4]);
				munmap((void *)dsp2, 0x1000);
				munmap((void *)misc, 0x1000);
			} else {
				if (dsp2 != MAP_FAILED) munmap((void *)dsp2, 0x1000);
				if (misc != MAP_FAILED) munmap((void *)misc, 0x1000);
			}
			if (dvp != MAP_FAILED)
				munmap((void *)dvp, 0x100);
		}
	}
	printf("[cam] NV12 %ux%u y=%u uv=%u buf=%u\n",
	       ENC_W, ENC_H, cam_y_size, cam_uv_size, cam_buf_size);
	/* Picture controls applied after cam_init returns (isp_reload_from_conf). */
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

	/* Feed closed-loop ISP with a sparse NV12 sample (no extra GET_FRAME). */
	{
		struct isp_loop_frame_stats st;
		const uint8_t *y = cam_buf + fr.offset;
		const uint8_t *uv = cam_buf + fr.uv_offset;
		uint64_t sum = 0, chrom = 0, us = 0, vs = 0;
		unsigned n = 0, clo = 0, chi = 0, un = 0;
		uint8_t mn = 255, mx = 0;
		size_t i, step = 64;
		for (i = 0; i < cam_y_size; i += step) {
			uint8_t v = y[i];
			sum += v;
			if (v < mn) mn = v;
			if (v > mx) mx = v;
			if (v <= 2) clo++;
			if (v >= 240) chi++; /* soft highlight for AE */
			n++;
		}
		for (i = 0; i + 1 < cam_uv_size; i += step) {
			us += uv[i];
			vs += uv[i + 1];
			{
				int u = (int)uv[i] - 128, vv = (int)uv[i + 1] - 128;
				if (u < 0) u = -u;
				if (vv < 0) vv = -vv;
				chrom += (unsigned)(u + vv);
			}
			un++;
		}
		if (n) {
			st.mean = (unsigned)(sum / n);
			st.std = 0;
			st.chroma = un ? (unsigned)(chrom / un) : 0;
			st.clip_lo = clo;
			st.clip_hi = chi;
			st.samples = n;
			st.u_mean = un ? (unsigned)(us / un) : 128;
			st.v_mean = un ? (unsigned)(vs / un) : 128;
			st.min_y = mn;
			st.max_y = mx;
			isp_loop_publish_stats(&st);
		}
	}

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
	int attempt;

	/* Boot can fragment DMA32; retry while compaction frees a 2MB buddy. */
	for (attempt = 0; attempt < 10; attempt++) {
		h264_fd = open(H264_DEV, O_RDWR);
		if (h264_fd >= 0)
			break;
		fprintf(stderr, "[h264] open %s failed (%s), retry %d/10\n",
			H264_DEV, strerror(errno), attempt + 1);
		usleep(500000);
	}
	if (h264_fd < 0) {
		perror("open " H264_DEV);
		return -1;
	}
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

static int send_rtp_pkt(int fd, uint8_t ch, uint8_t pt, uint16_t seq, uint32_t ts, uint32_t ssrc,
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
	pkt[5] = (uint8_t)((marker ? 0x80 : 0x00) | (pt & 0x7F));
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
		return send_rtp_pkt(fd, ch, 96, (*seq)++, ts, ssrc, is_last_nal, NULL, 0, nal, len);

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
		if (send_rtp_pkt(fd, ch, 96, (*seq)++, ts, ssrc, last && is_last_nal, fu, 2, p, chunk))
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

/* Pull HW FIFO into soft ring (drop oldest on overflow). */
static void rtsp_handle_client(int fd)
{
	char req[2048], resp[1024], sdp[768];
	uint8_t v_ch = 0;
	int playing = 0;
	uint16_t v_seq = 1;
	uint64_t sess_t0 = 0;
	uint64_t v_next_us = 0;
	int need_idr = 1;
	const uint32_t v_ssrc = 0x43414D31U; /* "CAM1" */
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
				uint8_t ch = il ? (uint8_t)atoi(il + 12) : 0;
				v_ch = ch;
				int n = snprintf(resp, sizeof(resp),
						 "RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
						 "Transport: RTP/AVP/TCP;unicast;interleaved=%u-%u\r\n"
						 "Session: 12345678\r\n\r\n",
						 cseq, ch, ch + 1);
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
				v_next_us = sess_t0;
				printf("[RTSP] PLAY %dx%d @ %d fps\n",
				       ENC_W, ENC_H, g_fps);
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
			uint64_t now = now_us();
			char drain[256];
			ssize_t dn = recv(fd, drain, sizeof(drain) - 1, MSG_DONTWAIT);
			int lagged = (tcp_backlog(fd) > RTSP_LAG_LIMIT);

			if (dn == 0)
				break;
			if (dn > 0) {
				drain[dn] = '\0';
				if (strstr(drain, "TEARDOWN"))
					break;
			}

			if (lagged) {
				need_idr = 1;
			} else if (now >= v_next_us) {
				uint32_t bs_len = 0;
				int is_idr = 0;
				if (h264_encode_frame(need_idr, &bs_len, &is_idr) == 0) {
					uint32_t ts = (uint32_t)(((now - sess_t0) * 9ULL) / 100ULL);
					need_idr = 0;
					if (send_access_unit_rtp(fd, v_ch, &v_seq, ts,
								 v_ssrc, au_buf, bs_len))
						break;
					v_next_us += frame_period_us;
					if (v_next_us + 2 * frame_period_us < now)
						v_next_us = now + frame_period_us;
				}
			}

			{
				uint64_t next = v_next_us;
				uint64_t wake = now_us();
				uint64_t left = (next > wake + 1000) ? (next - wake) : 1000;
				if (left > 5000)
					left = 5000;
				usleep((useconds_t)left);
			}
		}
	}
	if (playing) {
		printf("[RTSP] client disconnected\n");
		fflush(stdout);
	}
}

static int g_isp_tune;
static int g_debug;
static int g_dbg_http_port = 8080;
static int g_dbg_count;		/* >0: one-shot dump this many frames then exit */
static const char *g_dbg_prefix = "/tmp/isp_dbg";

struct isp_frame_stats {
	unsigned mean;		/* 0..255 */
	unsigned std;		/* approx stddev */
	unsigned chroma;	/* mean |U-128|+|V-128| */
	unsigned clip_lo;
	unsigned clip_hi;
	unsigned samples;
	uint8_t min_y;
	uint8_t max_y;
};

/* Integer sqrt for variance → std (no libm on tiny rootfs). */
static unsigned isqrt_u64(uint64_t x)
{
	uint64_t op = x, res = 0, one = 1ULL << 62;
	while (one > op)
		one >>= 2;
	while (one) {
		if (op >= res + one) {
			op -= res + one;
			res = (res >> 1) + one;
		} else {
			res >>= 1;
		}
		one >>= 2;
	}
	return (unsigned)res;
}

static int sample_nv12_stats(struct isp_frame_stats *st)
{
	struct bflb_cam_frame fr = { .timeout_ms = 800 };
	const uint8_t *y, *uv;
	uint64_t sum = 0, sum2 = 0, chrom = 0;
	unsigned n = 0, clo = 0, chi = 0, uv_n_samp = 0;
	uint8_t mn = 255, mx = 0;
	size_t i, step = 32;
	size_t y_n, uv_n;
	uint64_t mean, var;

	if (ioctl(cam_fd, BFLB_CAM_IOC_GET_FRAME, &fr) < 0) {
		static int once;
		if (!once++)
			fprintf(stderr,
				"[isp-tune] GET_FRAME fail errno=%d csi=0x%x cam=0x%x\n",
				errno, fr.csi_status, fr.cam_status);
		return -1;
	}
	y = cam_buf + fr.offset;
	uv = cam_buf + fr.uv_offset;
	y_n = cam_y_size;
	uv_n = cam_uv_size;
	for (i = 0; i < y_n; i += step) {
		uint8_t v = y[i];
		sum += v;
		sum2 += (uint64_t)v * v;
		if (v < mn)
			mn = v;
		if (v > mx)
			mx = v;
		if (v <= 2)
			clo++;
		if (v >= 240)
			chi++;
		n++;
	}
	{
		uint64_t us = 0, vs = 0;
		for (i = 0; i + 1 < uv_n; i += step) {
			int u = (int)uv[i] - 128;
			int v = (int)uv[i + 1] - 128;
			us += uv[i];
			vs += uv[i + 1];
			if (u < 0)
				u = -u;
			if (v < 0)
				v = -v;
			chrom += (unsigned)(u + v);
			uv_n_samp++;
		}
		ioctl(cam_fd, BFLB_CAM_IOC_POP_FRAME);
		if (!n)
			return -1;
		mean = sum / n;
		var = (sum2 / n) - mean * mean;
		st->mean = (unsigned)mean;
		st->std = isqrt_u64(var);
		st->chroma = uv_n_samp ? (unsigned)(chrom / uv_n_samp) : 0;
		st->clip_lo = clo;
		st->clip_hi = chi;
		st->samples = n;
		st->min_y = mn;
		st->max_y = mx;
		{
			struct isp_loop_frame_stats ls = {
				.mean = st->mean,
				.std = st->std,
				.chroma = st->chroma,
				.clip_lo = clo,
				.clip_hi = chi,
				.samples = n,
				.u_mean = uv_n_samp ? (unsigned)(us / uv_n_samp) : 128,
				.v_mean = uv_n_samp ? (unsigned)(vs / uv_n_samp) : 128,
				.min_y = mn,
				.max_y = mx,
			};
			isp_loop_publish_stats(&ls);
		}
	}
	return 0;
}

static int score_isp(const struct isp_frame_stats *st)
{
	int score = 0;
	int mean_err = (int)st->mean - 112;
	if (mean_err < 0)
		mean_err = -mean_err;
	score -= mean_err * 22 / 10;
	score += (int)st->std * 16 / 10;
	score += (int)st->chroma * 35 / 100;
	score -= (int)st->clip_lo * 8 / 100;
	score -= (int)st->clip_hi * 12 / 100;
	if (st->max_y < st->min_y + 25)
		score -= 80;
	if (st->mean < 35 || st->mean > 200)
		score -= 120;
	if (st->std < 12)
		score -= 60;
	return score;
}

static int write_isp_conf(int bri, unsigned con, unsigned sat, int wbr, int wbb)
{
	FILE *fp = fopen("/etc/m1s_isp.conf", "w");
	if (!fp)
		return -1;
	fprintf(fp,
		"# M1s RAW+DSP2 picture + closed-loop enables\n"
		"brightness=%d\n"
		"contrast=%u\n"
		"saturation=%u\n"
		"wb_r=%d\n"
		"wb_b=%d\n"
		"ae_enable=1\n"
		"awb_enable=1\n"
		"wdr_enable=1\n"
		"wdr_strength=40\n"
		"ae_target=120\n"
		"bnr_enable=0\n"
		"nr2d_enable=1\n"
		"nr3d_enable=1\n"
		"ee_enable=1\n"
		"cs_enable=0\n"
		"blc_enable=0\n"
		"dpc_enable=0\n"
		"lsc_enable=0\n"
		"ccm_enable=0\n"
		"gamma_enable=0\n",
		bri, con, sat, wbr, wbb);
	fclose(fp);
	return 0;
}

static int apply_isp(int bri, unsigned con, unsigned sat, int wbr, int wbb)
{
	struct bflb_cam_isp isp = {
		.brightness = bri,
		.contrast = con,
		.saturation = sat,
	};
	int i2c;

	if (cam_fd < 0)
		return -1;
	if (ioctl(cam_fd, BFLB_CAM_IOC_SET_ISP, &isp) < 0)
		return -1;
	i2c = open("/dev/i2c-0", O_RDWR);
	if (i2c >= 0) {
		sccb_write(i2c, 0x5186, (uint8_t)wbr);
		sccb_write(i2c, 0x5187, (uint8_t)wbb);
		close(i2c);
	}
	return 0;
}

/* Load /etc/m1s_isp.conf → DSP2 YUV Adjust + OV2685 AWB (live-safe). */
static int isp_reload_from_conf(void)
{
	FILE *fp = fopen("/etc/m1s_isp.conf", "r");
	int bri = 18, con = 120, sat = 125, wbr = 0x98, wbb = 0x90;
	char line[128];
	int v;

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
	if (apply_isp(bri, (unsigned)con, (unsigned)sat, wbr, wbb))
		return -1;
	printf("[cam] ISP RAW+DSP2 bri=%d con=%d sat=%d awb r=%d b=%d\n",
	       bri, con, sat, wbr, wbb);
	/* Optional RAW bring-up knobs from auto_scene_fix */
		fp = fopen("/etc/m1s_isp_raw.conf", "r");
	if (fp) {
		unsigned exp = 0, gain = 0, bayer = 0, pix = 0;
		unsigned act_sx = 0, act_sy = 0, have_sx = 0, have_sy = 0;
		unsigned reshape = 1; /* default on: required for ISP frames */
		unsigned awb_rgr = 0, awb_bgb = 0; /* DSP2 AWB gains @0x290/0x294 */
		int i2c, mem;
		while (fgets(line, sizeof(line), fp)) {
			unsigned u;
			if (sscanf(line, "exp=%i", &u) == 1)
				exp = u;
			else if (sscanf(line, "gain=%i", &u) == 1)
				gain = u;
			else if (sscanf(line, "bayer=%i", &u) == 1)
				bayer = u;
			else if (sscanf(line, "pix=%i", &u) == 1)
				pix = u;
			else if (sscanf(line, "reshape=%i", &u) == 1)
				reshape = u;
			else if (sscanf(line, "awb_rgr=%i", &u) == 1)
				awb_rgr = u;
			else if (sscanf(line, "awb_bgb=%i", &u) == 1)
				awb_bgb = u;
			else if (sscanf(line, "act_sx=%i", &u) == 1) {
				act_sx = u;
				have_sx = 1;
			} else if (sscanf(line, "act_sy=%i", &u) == 1) {
				act_sy = u;
				have_sy = 1;
			}
		}
		fclose(fp);
		i2c = open("/dev/i2c-0", O_RDWR);
		if (i2c >= 0) {
			if (exp) {
				sccb_write(i2c, 0x3503, 0x27);
				sccb_write(i2c, 0x3501, (uint8_t)((exp >> 8) & 0xff));
				sccb_write(i2c, 0x3502, (uint8_t)(exp & 0xff));
			}
			if (gain)
				sccb_write(i2c, 0x350b, (uint8_t)(gain & 0xff));
			close(i2c);
			printf("[cam] ISP raw exp=0x%x gain=0x%x\n", exp, gain);
		}
		mem = open("/dev/mem", O_RDWR | O_SYNC);
		if (mem >= 0) {
			volatile uint32_t *dsp2 = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
						       MAP_SHARED, mem, 0x30011000UL);
			volatile uint32_t *misc = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
						       MAP_SHARED, mem, 0x30010000UL);
			close(mem);
			if (dsp2 != MAP_FAILED) {
				if (bayer)
					dsp2[0x110 / 4] = bayer;
				if (have_sx) {
					uint32_t cur = dsp2[0x10 / 4];
					uint32_t aw = (cur >> 16) & 0xffffU;
					dsp2[0x10 / 4] = (act_sx & 0xffffU) | (aw << 16);
				}
				if (have_sy) {
					uint32_t cur = dsp2[0x14 / 4];
					uint32_t ah = (cur >> 16) & 0xffffU;
					dsp2[0x14 / 4] = (act_sy & 0xffffU) | (ah << 16);
				}
				if (reshape) {
					dsp2[0x34 / 4] = (1U << 3) | (1U << 7);
				}
				/* DSP2_MIDDLE_AWB_RGR/BGB_GAIN — unity 4096 */
				if (awb_rgr)
					dsp2[0x290 / 4] = awb_rgr;
				if (awb_bgb)
					dsp2[0x294 / 4] = awb_bgb;
				munmap((void *)dsp2, 0x1000);
				printf("[cam] ISP bayer=0x%08x act_s=%u,%u reshape=%u awb=%08x/%08x\n",
				       bayer, act_sx, act_sy, reshape, awb_rgr, awb_bgb);
			}
			if (misc != MAP_FAILED) {
				if (pix)
					misc[0x4 / 4] = pix;
				if (reshape) {
					misc[0x2c / 4] = misc[0x2c / 4] | (1U << 7);
					misc[0x2c / 4] = (2U << 0) | (1U << 6) | (1U << 8);
				}
				munmap((void *)misc, 0x1000);
			}
			if (reshape) {
				int mem2 = open("/dev/mem", O_RDWR | O_SYNC);
				if (mem2 >= 0) {
					volatile uint32_t *dvp = mmap(NULL, 0x100, PROT_READ | PROT_WRITE,
								      MAP_SHARED, mem2, 0x30012800UL);
					close(mem2);
					if (dvp != MAP_FAILED) {
						dvp[0] &= ~(1U << 5);
						munmap((void *)dvp, 0x100);
					}
				}
			}
		}
	}
	fflush(stdout);
	return 0;
}

/* Auto-tune DSP2 YUV Adjust + OV2685 AWB; write /etc/m1s_isp.conf. */
static int run_isp_tune(void)
{
	static const int bris[] = { -20, -5, 8, 18, 28, 42, 55 };
	static const unsigned cons[] = { 90, 110, 120, 135, 150, 170 };
	static const unsigned sats[] = { 100, 120, 135, 155 };
	static const int wbrs[] = { 0x88, 0x98, 0xa8 };
	static const int wbbs[] = { 0x80, 0x90, 0xa0 };
	struct isp_frame_stats st, best_st;
	int best = -1000000;
	int best_bri = 18, best_wbr = 0x98, best_wbb = 0x90;
	unsigned best_con = 120, best_sat = 125;
	unsigned i, j, k, pass = 0;
	int warmed = 0;

	printf("[isp-tune] RAW+DSP2 auto tune start\n");
	fflush(stdout);

	/* Let sensor AE settle. */
	for (i = 0; i < 8; i++) {
		if (sample_nv12_stats(&st) == 0)
			warmed++;
	}
	if (!warmed) {
		fprintf(stderr, "[isp-tune] no frames from ISP path\n");
		return 2;
	}
	printf("[isp-tune] baseline mean=%u std=%u chroma=%u min=%u max=%u\n",
	       st.mean, st.std, st.chroma, st.min_y, st.max_y);

	memset(&best_st, 0, sizeof(best_st));
	for (i = 0; i < sizeof(bris) / sizeof(bris[0]); i++) {
		for (j = 0; j < sizeof(cons) / sizeof(cons[0]); j++) {
			for (k = 0; k < sizeof(sats) / sizeof(sats[0]); k++) {
				int sc;
				int ok = 0;
				struct isp_frame_stats acc = { 0 };
				unsigned t;

				if (apply_isp(bris[i], cons[j], sats[k], best_wbr, best_wbb))
					continue;
				usleep(80000);
				for (t = 0; t < 3; t++) {
					if (sample_nv12_stats(&st))
						continue;
					acc.mean += st.mean;
					acc.std += st.std;
					acc.chroma += st.chroma;
					acc.clip_lo += st.clip_lo;
					acc.clip_hi += st.clip_hi;
					acc.samples += st.samples;
					if (!ok || st.min_y < acc.min_y)
						acc.min_y = st.min_y;
					if (!ok || st.max_y > acc.max_y)
						acc.max_y = st.max_y;
					ok++;
				}
				if (!ok)
					continue;
				acc.mean /= (unsigned)ok;
				acc.std /= (unsigned)ok;
				acc.chroma /= (unsigned)ok;
				acc.clip_lo /= (unsigned)ok;
				acc.clip_hi /= (unsigned)ok;
				sc = score_isp(&acc);
				printf("[isp-tune] bri=%d con=%u sat=%u mean=%u std=%u ch=%u score=%d\n",
				       bris[i], cons[j], sats[k], acc.mean, acc.std, acc.chroma, sc);
				if (sc > best) {
					best = sc;
					best_bri = bris[i];
					best_con = cons[j];
					best_sat = sats[k];
					best_st = acc;
				}
			}
		}
	}

	/* Fine AWB around best YUV Adjust. */
	for (i = 0; i < sizeof(wbrs) / sizeof(wbrs[0]); i++) {
		for (j = 0; j < sizeof(wbbs) / sizeof(wbbs[0]); j++) {
			int sc;
			int ok = 0;
			struct isp_frame_stats acc = { 0 };
			unsigned t;

			if (apply_isp(best_bri, best_con, best_sat, wbrs[i], wbbs[j]))
				continue;
			usleep(80000);
			for (t = 0; t < 3; t++) {
				if (sample_nv12_stats(&st))
					continue;
				acc.mean += st.mean;
				acc.std += st.std;
				acc.chroma += st.chroma;
				acc.clip_lo += st.clip_lo;
				acc.clip_hi += st.clip_hi;
				acc.samples += st.samples;
				if (!ok || st.min_y < acc.min_y)
					acc.min_y = st.min_y;
				if (!ok || st.max_y > acc.max_y)
					acc.max_y = st.max_y;
				ok++;
			}
			if (!ok)
				continue;
			acc.mean /= (unsigned)ok;
			acc.std /= (unsigned)ok;
			acc.chroma /= (unsigned)ok;
			acc.clip_lo /= (unsigned)ok;
			acc.clip_hi /= (unsigned)ok;
			sc = score_isp(&acc);
			printf("[isp-tune] awb r=%d b=%d mean=%u std=%u ch=%u score=%d\n",
			       wbrs[i], wbbs[j], acc.mean, acc.std, acc.chroma, sc);
			if (sc > best) {
				best = sc;
				best_wbr = wbrs[i];
				best_wbb = wbbs[j];
				best_st = acc;
			}
		}
	}

	apply_isp(best_bri, best_con, best_sat, best_wbr, best_wbb);
	write_isp_conf(best_bri, best_con, best_sat, best_wbr, best_wbb);

	pass = (best_st.mean >= 55 && best_st.mean <= 175 &&
		best_st.std >= 14 &&
		best_st.max_y > best_st.min_y + 20 &&
		best_st.samples > 100);
	printf("ISP_TUNE_BEST bri=%d con=%u sat=%u wb_r=%d wb_b=%d "
	       "mean=%u std=%u chroma=%u min=%u max=%u score=%d\n",
	       best_bri, best_con, best_sat, best_wbr, best_wbb,
	       best_st.mean, best_st.std, best_st.chroma,
	       best_st.min_y, best_st.max_y, best);
	if (pass) {
		printf("ISP_TUNE_OK\n");
		return 0;
	}
	printf("ISP_TUNE_FAIL\n");
	return 3;
}

static uint32_t dbg_read32(uint32_t addr)
{
	int mem = open("/dev/mem", O_RDONLY | O_SYNC);
	volatile uint32_t *p;
	uint32_t page = addr & ~0xfffU;
	uint32_t off = addr & 0xfffU;
	uint32_t v = 0;

	if (mem < 0)
		return 0;
	p = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, mem, page);
	close(mem);
	if (p == MAP_FAILED)
		return 0;
	v = p[off / 4];
	munmap((void *)p, 0x1000);
	return v;
}

static void dbg_write32(uint32_t addr, uint32_t val)
{
	int mem = open("/dev/mem", O_RDWR | O_SYNC);
	volatile uint32_t *p;
	uint32_t page = addr & ~0xfffU;
	uint32_t off = addr & 0xfffU;

	if (mem < 0)
		return;
	p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, mem, page);
	close(mem);
	if (p == MAP_FAILED)
		return;
	p[off / 4] = val;
	munmap((void *)p, 0x1000);
}

static int dbg_query_u32(const char *q, const char *key, uint32_t *out)
{
	char pat[64];
	const char *p;
	char *end;

	snprintf(pat, sizeof(pat), "%s=", key);
	p = strstr(q, pat);
	if (!p)
		return 0;
	p += strlen(pat);
	*out = (uint32_t)strtoul(p, &end, 0);
	return end != p;
}

static void dbg_apply_cfg(const char *q)
{
	uint32_t tot_w = 0, tot_h = 0, act_w = 0, act_h = 0;
	uint32_t act_sx = 0, act_sy = 0, fifo = 0, blc = 0;
	uint32_t bayer = 0, pix = 0, tg_mode = 0, cb = 0;
	uint32_t scaler = 0, preisp = 0, reshape = 0, camsrc = 0, pmode = 0;
	uint32_t exp = 0, gain = 0, bri = 0, con = 0, sat = 0, wbr = 0, wbb = 0;
	int have_tw, have_th, have_aw, have_ah, have_bayer, have_pix, have_mode, have_cb;
	int have_sx, have_sy, have_fifo, have_blc, have_scaler, have_preisp, have_reshape;
	int have_camsrc, have_pmode;
	int have_exp, have_gain, have_bri, have_con, have_sat, have_wbr, have_wbb;

	have_tw = dbg_query_u32(q, "tot_w", &tot_w);
	have_th = dbg_query_u32(q, "tot_h", &tot_h);
	have_aw = dbg_query_u32(q, "act_w", &act_w);
	have_ah = dbg_query_u32(q, "act_h", &act_h);
	have_sx = dbg_query_u32(q, "act_sx", &act_sx);
	have_sy = dbg_query_u32(q, "act_sy", &act_sy);
	have_bayer = dbg_query_u32(q, "bayer", &bayer);
	have_pix = dbg_query_u32(q, "pix", &pix);
	have_mode = dbg_query_u32(q, "tg_mode", &tg_mode);
	have_fifo = dbg_query_u32(q, "fifo", &fifo);
	have_blc = dbg_query_u32(q, "blc", &blc);
	have_cb = dbg_query_u32(q, "cb", &cb);
	have_scaler = dbg_query_u32(q, "scaler", &scaler);
	have_preisp = dbg_query_u32(q, "preisp", &preisp);
	have_reshape = dbg_query_u32(q, "reshape", &reshape);
	have_camsrc = dbg_query_u32(q, "camsrc", &camsrc);
	have_pmode = dbg_query_u32(q, "pmode", &pmode);
	have_exp = dbg_query_u32(q, "exp", &exp);
	have_gain = dbg_query_u32(q, "gain", &gain);
	have_bri = dbg_query_u32(q, "bri", &bri);
	have_con = dbg_query_u32(q, "con", &con);
	have_sat = dbg_query_u32(q, "sat", &sat);
	have_wbr = dbg_query_u32(q, "wbr", &wbr);
	have_wbb = dbg_query_u32(q, "wbb", &wbb);

	/* preisp=1: Scaler eats CSI/DVP (DSP2_INPUT), skip demosaic — for RAW sanity */
	if (have_preisp && preisp) {
		scaler = 1;
		have_scaler = 1;
		if (!have_pix) {
			pix = 0x80000000U; /* CSI src, no Bayer shift */
			have_pix = 1;
		}
	}

	if (have_mode)
		dbg_write32(0x30011008, tg_mode);
	if (have_tw || have_th) {
		uint32_t cur = dbg_read32(0x3001100c);
		uint32_t tw = have_tw ? tot_w : (cur & 0xffffU);
		uint32_t th = have_th ? tot_h : ((cur >> 16) & 0xffffU);
		dbg_write32(0x3001100c, (tw & 0xffffU) | ((th & 0xffffU) << 16));
	}
	if (have_aw || have_sx) {
		uint32_t cur = dbg_read32(0x30011010);
		uint32_t sx = have_sx ? act_sx : (cur & 0xffffU);
		uint32_t aw = have_aw ? act_w : ((cur >> 16) & 0xffffU);
		dbg_write32(0x30011010, (sx & 0xffffU) | ((aw & 0xffffU) << 16));
		/* FACT start=0 width=active for full-frame out into scaler */
		dbg_write32(0x30011018, (aw & 0xffffU) << 16);
	}
	if (have_ah || have_sy) {
		uint32_t cur = dbg_read32(0x30011014);
		uint32_t sy = have_sy ? act_sy : (cur & 0xffffU);
		uint32_t ah = have_ah ? act_h : ((cur >> 16) & 0xffffU);
		dbg_write32(0x30011014, (sy & 0xffffU) | ((ah & 0xffffU) << 16));
		dbg_write32(0x3001101c, (ah & 0xffffU) << 16);
	}
	if (have_pmode) {
		/*
		 * FRONT_PATTERN_MODE low bits: 0 = sensor Bayer, 5 = ISP test
		 * pattern (upright bars — proves TG/demosaic OK). Keep ACT_HSIZE.
		 */
		uint32_t cur = dbg_read32(0x30011110);
		uint32_t aw = have_aw ? act_w : ((cur >> 16) & 0xffffU);
		uint32_t low = (pmode == 0) ? 0x700U : (pmode & 0xffffU);
		dbg_write32(0x30011110, ((aw & 0xffffU) << 16) | low);
	} else if (have_bayer) {
		if (have_aw)
			bayer = (bayer & 0xffffU) | ((act_w & 0xffffU) << 16);
		dbg_write32(0x30011110, bayer);
	} else if (have_aw) {
		uint32_t cur = dbg_read32(0x30011110);
		dbg_write32(0x30011110, (cur & 0xffffU) | ((act_w & 0xffffU) << 16));
	}
	if (have_pix)
		dbg_write32(0x30010004, pix);
	if (have_fifo)
		dbg_write32(0x30012838, fifo & 0x7ffU);
	if (have_blc) {
		uint32_t c = blc & 0x3ffU;
		dbg_write32(0x30011114, c | (c << 16)); /* R/Gr clamp */
		dbg_write32(0x30011118, c | (c << 16)); /* Gb/B clamp */
	}
	if (have_reshape) {
		if (reshape) {
			/* Match upstream bl_dsp2_misc_init + Set_TG_Reshape_Cfg */
			dbg_write32(0x3001002c, dbg_read32(0x3001002c) | (1U << 7));
			dbg_write32(0x3001002c, (2U << 0) | (1U << 6) | (1U << 8));
			dbg_write32(0x30011034, (1U << 3) | (1U << 7));
			/* ENABLE_DVP_RESHAPE ⇒ snsr_vsync_inv=0 */
			{
				uint32_t dvp = dbg_read32(0x30012800);
				dbg_write32(0x30012800, dvp & ~(1U << 5));
			}
		} else {
			dbg_write32(0x3001002c, 0);
			/* non-reshape path uses snsr_vsync_inv=1 */
			{
				uint32_t dvp = dbg_read32(0x30012800);
				dbg_write32(0x30012800, dvp | (1U << 5));
			}
		}
	}
	if (have_scaler) {
		/* SCALERA_I_SIZE @0x40: [10:0]w [26:16]h [29]=input (0=DSP2_OUT ISP, 1=DSP2_IN RAW) */
		uint32_t cur = dbg_read32(0x30010040);
		uint32_t w = cur & 0x7ffU;
		uint32_t h = (cur >> 16) & 0x7ffU;
		uint32_t v = (w & 0x7ffU) | ((h & 0x7ffU) << 16) |
			     ((scaler ? 1U : 0U) << 29) | (1U << 27);
		dbg_write32(0x30010040, v);
	}
	if (have_camsrc) {
		/* CAM0/1 DVP2BUS src: 0=DSP2_INPUT 1=ACTIVE_DVP 0x19=YUV420_0 */
		uint32_t cur = dbg_read32(0x30010008);
		uint32_t s = camsrc & 0x3fU;
		dbg_write32(0x30010008, (cur & ~0xffffU) | s | (s << 8));
	}
	if (have_cb || have_exp || have_gain || have_wbr || have_wbb) {
		int i2c = open("/dev/i2c-0", O_RDWR);
		if (i2c >= 0) {
			if (have_cb)
				sccb_write(i2c, 0x5080, cb ? 0x80 : 0x00);
			if (have_exp) {
				/* OV2685 0x3501/0x3502 exposure (manual); clamp */
				uint32_t e = exp > 0xffffU ? 0xffffU : exp;
				sccb_write(i2c, 0x3503, 0x27); /* manual AE bits as in RAW tables */
				sccb_write(i2c, 0x3501, (uint8_t)((e >> 8) & 0xff));
				sccb_write(i2c, 0x3502, (uint8_t)(e & 0xff));
			}
			if (have_gain)
				sccb_write(i2c, 0x350b, (uint8_t)(gain & 0xff));
			if (have_wbr)
				sccb_write(i2c, 0x5186, (uint8_t)(wbr & 0xff));
			if (have_wbb)
				sccb_write(i2c, 0x5187, (uint8_t)(wbb & 0xff));
			close(i2c);
		}
	}
	if (have_bri || have_con || have_sat) {
		struct bflb_cam_isp cur = { .brightness = 0, .contrast = 120, .saturation = 125 };
		struct bflb_cam_isp isp;

		ioctl(cam_fd, BFLB_CAM_IOC_GET_ISP, &cur);
		isp = cur;
		/* bri URL: 0..255 → brightness -128..127 (128 = 0) */
		if (have_bri)
			isp.brightness = (int)(bri & 0xffU) - 128;
		if (have_con)
			isp.contrast = con < 50 ? 50 : (con > 200 ? 200 : con);
		if (have_sat)
			isp.saturation = sat < 50 ? 50 : (sat > 200 ? 200 : sat);
		ioctl(cam_fd, BFLB_CAM_IOC_SET_ISP, &isp);
	}
	usleep(250000);
}

static int dbg_capture_frame(uint8_t *nv12, size_t nv12_cap,
			     struct isp_frame_stats *st, uint32_t *csi, uint32_t *camst)
{
	struct bflb_cam_frame fr = { .timeout_ms = 1000 };
	size_t need = (size_t)cam_y_size + (size_t)cam_uv_size;

	if (!nv12 || nv12_cap < need)
		return -1;
	if (ioctl(cam_fd, BFLB_CAM_IOC_GET_FRAME, &fr) < 0) {
		if (csi)
			*csi = fr.csi_status;
		if (camst)
			*camst = fr.cam_status;
		return -1;
	}
	copy_bytes(nv12, cam_buf + fr.offset, cam_y_size);
	copy_bytes(nv12 + cam_y_size, cam_buf + fr.uv_offset, cam_uv_size);
	if (csi)
		*csi = fr.csi_status;
	if (camst)
		*camst = fr.cam_status;
	ioctl(cam_fd, BFLB_CAM_IOC_POP_FRAME);

	if (st) {
		uint64_t sum = 0, sum2 = 0, chrom = 0;
		unsigned n = 0, clo = 0, chi = 0, uv_n = 0;
		uint8_t mn = 255, mx = 0;
		size_t i, step = 32;
		const uint8_t *y = nv12;
		const uint8_t *uv = nv12 + cam_y_size;

		for (i = 0; i < cam_y_size; i += step) {
			uint8_t v = y[i];
			sum += v;
			sum2 += (uint64_t)v * v;
			if (v < mn) mn = v;
			if (v > mx) mx = v;
			if (v <= 2) clo++;
			if (v >= 253) chi++;
			n++;
		}
		for (i = 0; i + 1 < cam_uv_size; i += step) {
			int u = (int)uv[i] - 128, vv = (int)uv[i + 1] - 128;
			if (u < 0) u = -u;
			if (vv < 0) vv = -vv;
			chrom += (unsigned)(u + vv);
			uv_n++;
		}
		if (!n)
			return -1;
		st->mean = (unsigned)(sum / n);
		st->std = isqrt_u64((sum2 / n) - (uint64_t)st->mean * st->mean);
		st->chroma = uv_n ? (unsigned)(chrom / uv_n) : 0;
		st->clip_lo = clo;
		st->clip_hi = chi;
		st->samples = n;
		st->min_y = mn;
		st->max_y = mx;
	}
	return 0;
}

static int dbg_write_pgm(const char *path, const uint8_t *y, unsigned w, unsigned h)
{
	FILE *fp = fopen(path, "wb");
	if (!fp)
		return -1;
	fprintf(fp, "P5\n%u %u\n255\n", w, h);
	if (fwrite(y, 1, (size_t)w * h, fp) != (size_t)w * h) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	return 0;
}

static int dbg_write_nv12(const char *path, const uint8_t *nv12, size_t n)
{
	FILE *fp = fopen(path, "wb");
	if (!fp)
		return -1;
	if (fwrite(nv12, 1, n, fp) != n) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	return 0;
}

static void dbg_format_stats(char *buf, size_t cap, const struct isp_frame_stats *st,
			     uint32_t csi, uint32_t camst)
{
	snprintf(buf, cap,
		 "nv12=%ux%u y=%u uv=%u\n"
		 "mean=%u std=%u chroma=%u min=%u max=%u clip_lo=%u clip_hi=%u\n"
		 "csi_status=0x%08x cam_status=0x%08x validY=%u\n"
		 "TG_MODE=0x%08x TG_TOT=0x%08x ACT1=0x%08x ACT2=0x%08x\n"
		 "BAYER=0x%08x PIX=0x%08x SCAL_I=0x%08x CAM_SEL=0x%08x\n"
		 "CSI_CFG=0x%08x DVP_CFG=0x%08x RSHP=0x%08x HVCTRL=0x%08x\n",
		 ENC_W, ENC_H, cam_y_size, cam_uv_size,
		 st->mean, st->std, st->chroma, st->min_y, st->max_y,
		 st->clip_lo, st->clip_hi,
		 csi, camst, (camst >> 16) & 0x3fU,
		 dbg_read32(0x30011008), dbg_read32(0x3001100c),
		 dbg_read32(0x30011010), dbg_read32(0x30011014),
		 dbg_read32(0x30011110), dbg_read32(0x30010004),
		 dbg_read32(0x30010040), dbg_read32(0x30010008),
		 dbg_read32(0x3001a000), dbg_read32(0x30012800),
		 dbg_read32(0x3001002c), dbg_read32(0x30011034));
}

static int dbg_http_send(int fd, int code, const char *ctype,
			 const void *body, size_t len)
{
	char hdr[256];
	int n = snprintf(hdr, sizeof(hdr),
			 "HTTP/1.0 %d %s\r\n"
			 "Content-Type: %s\r\n"
			 "Content-Length: %zu\r\n"
			 "Connection: close\r\n"
			 "Access-Control-Allow-Origin: *\r\n"
			 "\r\n",
			 code, code == 200 ? "OK" : "Error", ctype, len);
	if (n < 0 || send_all(fd, hdr, (size_t)n) < 0)
		return -1;
	if (len && body && send_all(fd, body, len) < 0)
		return -1;
	return 0;
}

static void dbg_http_client(int cfd, uint8_t *nv12, size_t nv12_sz)
{
	char req[512];
	ssize_t n;
	struct isp_frame_stats st;
	uint32_t csi = 0, camst = 0;
	char text[1024];
	const char *path;
	char *sp;

	n = recv(cfd, req, sizeof(req) - 1, 0);
	if (n <= 0)
		return;
	req[n] = 0;
	path = req;
	if (!strncmp(req, "GET ", 4))
		path = req + 4;
	sp = strpbrk(path, " \r\n");
	if (sp)
		*sp = 0;

	printf("[dbg] GET %s\n", path);
	fflush(stdout);

	if (!strcmp(path, "/") || !strcmp(path, "/help")) {
		const char *help =
			"ISP debug dump (no RTSP)\n"
			"  GET /stats|/nv12|/y.pgm|/regs|/sns\n"
			"  GET /cfg?tot_w=&bayer=&pix=&cb=0|1&tg_mode=&act_w=&act_h=\n"
			"           &act_sx=&act_sy=&fifo=&blc=&scaler=0|1&preisp=0|1\n"
			"           &exp=&gain=&bri=&con=&sat=&wbr=&wbb=\n"
			"      bri 0..255 → YUVC -128..127 (128=0); exp→0x3501/02 gain→0x350b\n"
			"           &reshape=0|1&pmode=0|5\n"
			"      scaler 0=DSP2_OUTPUT(ISP) 1=DSP2_INPUT(pre-ISP/RAW)\n"
			"      preisp=1 => scaler=1 + PIX=CSI-only (RAW sanity)\n"
			"      reshape=1 => upstream DVP reshape + TG HVCTRL\n"
			"      pmode 0=sensor Bayer(BG) 5=ISP test pattern (upright)\n";
		dbg_http_send(cfd, 200, "text/plain; charset=utf-8", help, strlen(help));
		return;
	}
	/* /cfg?... — poke then fall through to capture+stats */
	if (!strncmp(path, "/cfg", 4)) {
		const char *q = strchr(path, '?');
		if (q)
			dbg_apply_cfg(q + 1);
		/* force stats response below after capture */
		path = "/stats";
	}
	if (!strcmp(path, "/sns")) {
		int i2c = open("/dev/i2c-0", O_RDWR);
		uint8_t b[24];
		unsigned xout, yout, hts, vts, xstart, ystart, xend, yend;
		unsigned raw10_packed, raw16_unpacked;
		uint32_t csi, dvp, scal;
		int ok;
		if (i2c < 0) {
			dbg_http_send(cfd, 500, "text/plain", "i2c open fail\n", 14);
			return;
		}
		memset(b, 0, sizeof(b));
		sccb_read(i2c, 0x300A, &b[0]);
		sccb_read(i2c, 0x300B, &b[1]);
		sccb_read(i2c, 0x3808, &b[2]);
		sccb_read(i2c, 0x3809, &b[3]);
		sccb_read(i2c, 0x380a, &b[4]);
		sccb_read(i2c, 0x380b, &b[5]);
		sccb_read(i2c, 0x380c, &b[6]);
		sccb_read(i2c, 0x380d, &b[7]);
		sccb_read(i2c, 0x380e, &b[8]);
		sccb_read(i2c, 0x380f, &b[9]);
		sccb_read(i2c, 0x5080, &b[10]);
		sccb_read(i2c, 0x0100, &b[11]);
		sccb_read(i2c, 0x4300, &b[12]); /* format: 0x00=RAW */
		sccb_read(i2c, 0x3018, &b[13]); /* lanes */
		sccb_read(i2c, 0x4837, &b[14]); /* MIPI PCLK period */
		sccb_read(i2c, 0x3820, &b[15]);
		sccb_read(i2c, 0x3814, &b[16]); /* x inc */
		sccb_read(i2c, 0x3815, &b[17]); /* y inc */
		sccb_read(i2c, 0x3800, &b[18]);
		sccb_read(i2c, 0x3801, &b[19]);
		sccb_read(i2c, 0x3802, &b[20]);
		sccb_read(i2c, 0x3803, &b[21]);
		sccb_read(i2c, 0x3804, &b[22]);
		sccb_read(i2c, 0x3805, &b[23]);
		/* reuse text buf — need more window bytes via second pass */
		{
			uint8_t w6, w7;
			sccb_read(i2c, 0x3806, &w6);
			sccb_read(i2c, 0x3807, &w7);
			ystart = ((unsigned)b[20] << 8) | b[21];
			yend = ((unsigned)w6 << 8) | w7;
		}
		close(i2c);
		xout = ((unsigned)b[2] << 8) | b[3];
		yout = ((unsigned)b[4] << 8) | b[5];
		hts = ((unsigned)b[6] << 8) | b[7];
		vts = ((unsigned)b[8] << 8) | b[9];
		xstart = ((unsigned)b[18] << 8) | b[19];
		xend = ((unsigned)b[22] << 8) | b[23];
		raw10_packed = (xout * 10 + 7) / 8;
		raw16_unpacked = xout * 2;
		csi = dbg_read32(0x3001a000);
		dvp = dbg_read32(0x30012800);
		scal = dbg_read32(0x30010040);
		/* 2-lane 0x84 or 1-lane 0x44; allow 1600x1200 or 800x600 crop */
		ok = (b[0] == 0x26 && b[1] == 0x85) &&
		     (((xout == 1600 && yout == 1200) || (xout == 800 && yout == 600)) &&
		      (hts == 1700 && vts == 1294) &&
		      (b[12] == 0x00) &&
		      (((b[13] & 0xf0) == 0x80) || ((b[13] & 0xf0) == 0x40)) &&
		      (b[11] & 0x01));
		snprintf(text, sizeof(text),
			 "ID=0x%02x%02x XOUT=%u YOUT=%u HTS=%u VTS=%u\n"
			 "FMT=0x%02x(%s) LANES=0x%02x MIPI_PCLK=0x%02x\n"
			 "MODE=0x%02x CB=0x%02x XINC=0x%02x YINC=0x%02x FLIP=0x%02x\n"
			 "WIN=[%u,%u]-[%u,%u]\n"
			 "RAW10_PACKED_BPL=%u RAW16_BPL=%u FRAME_RAW10=%u FRAME_RAW16=%u\n"
			 "CSI=0x%08x DVP=0x%08x SCAL_I=0x%08x scaler_in=%s\n"
			 "RAW_SENSOR_%s\n",
			 b[0], b[1], xout, yout, hts, vts,
			 b[12], b[12] == 0x00 ? "RAW" : (b[12] == 0x32 ? "YUV422" : "OTHER"),
			 b[13], b[14],
			 b[11], b[10], b[16], b[17], b[15],
			 xstart, ystart, xend, yend,
			 raw10_packed, raw16_unpacked,
			 raw10_packed * yout, raw16_unpacked * yout,
			 csi, dvp, scal,
			 (scal & (1U << 29)) ? "DSP2_INPUT(pre-ISP)" : "DSP2_OUTPUT(ISP)",
			 ok ? "OK" : "FAIL");
		dbg_http_send(cfd, 200, "text/plain; charset=utf-8", text, strlen(text));
		return;
	}
	if (!strcmp(path, "/regs")) {
		snprintf(text, sizeof(text),
			 "TG_MODE=0x%08x\nTG_TOT=0x%08x\nACT1=0x%08x\nACT2=0x%08x\n"
			 "FACT1=0x%08x\nFACT2=0x%08x\nBAYER=0x%08x\nPIX=0x%08x\n"
			 "SCAL_I=0x%08x\nSCAL_O=0x%08x\nCAM_SEL=0x%08x\n"
			 "CSI=0x%08x\nDVP=0x%08x\nRSHP=0x%08x\nHVCTRL=0x%08x\n"
			 "CAM0=0x%08x\nCAM0_ST=0x%08x\n",
			 dbg_read32(0x30011008), dbg_read32(0x3001100c),
			 dbg_read32(0x30011010), dbg_read32(0x30011014),
			 dbg_read32(0x30011018), dbg_read32(0x3001101c),
			 dbg_read32(0x30011110), dbg_read32(0x30010004),
			 dbg_read32(0x30010040), dbg_read32(0x30010044),
			 dbg_read32(0x30010008), dbg_read32(0x3001a000),
			 dbg_read32(0x30012800), dbg_read32(0x3001002c),
			 dbg_read32(0x30011034), dbg_read32(0x30012000),
			 dbg_read32(0x3001200c));
		dbg_http_send(cfd, 200, "text/plain; charset=utf-8", text, strlen(text));
		return;
	}

	if (dbg_capture_frame(nv12, nv12_sz, &st, &csi, &camst) < 0) {
		snprintf(text, sizeof(text),
			 "GET_FRAME fail errno=%d csi=0x%x cam=0x%x\n",
			 errno, csi, camst);
		dbg_http_send(cfd, 503, "text/plain; charset=utf-8", text, strlen(text));
		return;
	}

	if (!strcmp(path, "/stats") || !strcmp(path, "/snap")) {
		dbg_format_stats(text, sizeof(text), &st, csi, camst);
		dbg_http_send(cfd, 200, "text/plain; charset=utf-8", text, strlen(text));
		return;
	}
	if (!strcmp(path, "/nv12") || !strcmp(path, "/last.nv12")) {
		dbg_http_send(cfd, 200, "application/octet-stream", nv12, nv12_sz);
		return;
	}
	if (!strcmp(path, "/y.pgm")) {
		/* Build PGM in-place ahead of Y? Use stack header + send in two parts. */
		char hdr[64];
		int hl = snprintf(hdr, sizeof(hdr), "P5\n%u %u\n255\n", ENC_W, ENC_H);
		char http[256];
		size_t body = (size_t)hl + cam_y_size;
		int hn = snprintf(http, sizeof(http),
				  "HTTP/1.0 200 OK\r\n"
				  "Content-Type: image/x-portable-graymap\r\n"
				  "Content-Length: %zu\r\n"
				  "Connection: close\r\n\r\n", body);
		if (hn > 0 && send_all(cfd, http, (size_t)hn) == 0 &&
		    send_all(cfd, hdr, (size_t)hl) == 0)
			send_all(cfd, nv12, cam_y_size);
		return;
	}
	{
		const char *msg = "404 try /help /stats /nv12 /y.pgm /regs\n";
		dbg_http_send(cfd, 404, "text/plain; charset=utf-8", msg, strlen(msg));
	}
}

static int run_isp_debug(void)
{
	uint8_t *nv12;
	size_t nv12_sz = (size_t)ENC_IN_SIZE;
	int attempt;

	nv12 = malloc(nv12_sz);
	if (!nv12) {
		perror("malloc nv12");
		return 1;
	}

	printf("[dbg] waiting 5s for CSI/ISP free-run...\n");
	fflush(stdout);
	usleep(5000000);
	for (attempt = 0; attempt < 15; attempt++) {
		struct isp_frame_stats st;
		uint32_t csi = 0, camst = 0;
		if (dbg_capture_frame(nv12, nv12_sz, &st, &csi, &camst) == 0) {
			printf("[dbg] live mean=%u std=%u chroma=%u min=%u max=%u\n",
			       st.mean, st.std, st.chroma, st.min_y, st.max_y);
			break;
		}
		usleep(300000);
		if (attempt == 14) {
			fprintf(stderr, "[dbg] no ISP frames yet (csi=0x%x cam=0x%x) — HTTP anyway\n",
				csi, camst);
			/* Keep going: /sns /regs /cfg still useful for 1-lane bring-up. */
		}
	}

	if (g_dbg_count > 0) {
		int i;
		for (i = 0; i < g_dbg_count && !g_quit; i++) {
			struct isp_frame_stats st;
			uint32_t csi = 0, camst = 0;
			char path[160], pgm[160], txt[160];
			if (dbg_capture_frame(nv12, nv12_sz, &st, &csi, &camst) < 0) {
				fprintf(stderr, "[dbg] dump %d GET_FRAME fail\n", i);
				continue;
			}
			snprintf(path, sizeof(path), "%s_%d.nv12", g_dbg_prefix, i);
			snprintf(pgm, sizeof(pgm), "%s_%d.pgm", g_dbg_prefix, i);
			snprintf(txt, sizeof(txt), "%s_%d.txt", g_dbg_prefix, i);
			dbg_write_nv12(path, nv12, nv12_sz);
			dbg_write_pgm(pgm, nv12, ENC_W, ENC_H);
			{
				FILE *fp = fopen(txt, "w");
				char body[1024];
				dbg_format_stats(body, sizeof(body), &st, csi, camst);
				if (fp) {
					fputs(body, fp);
					fclose(fp);
				}
				printf("[dbg] wrote %s %s %s  mean=%u std=%u\n",
				       path, pgm, txt, st.mean, st.std);
			}
		}
		free(nv12);
		return 0;
	}

	{
		int ls = listen_tcp((uint16_t)g_dbg_http_port);
		struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
		if (ls < 0) {
			free(nv12);
			return 1;
		}
		setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		printf("[dbg] HTTP on :%d  (/stats /nv12 /y.pgm /regs /help)\n",
		       g_dbg_http_port);
		fflush(stdout);
		while (!g_quit) {
			int c = accept(ls, NULL, NULL);
			if (c < 0) {
				if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
					continue;
				usleep(50000);
				continue;
			}
			dbg_http_client(c, nv12, nv12_sz);
			close(c);
		}
		close(ls);
	}
	free(nv12);
	return 0;
}

static void usage(const char *prog)
{
	printf("Usage: %s [-r rtsp_port] [-f fps] [-p pidfile] [-t] [-d] [-2] [-S WxH]\n"
	       "  -r  RTSP port (default %d)\n"
	       "  -f  target FPS (default %d)\n"
	       "  -t  auto-tune DSP2 ISP + write /etc/m1s_isp.conf, then exit\n"
	       "  -d  ISP debug dump (HTTP :8080, or -n N one-shot files)\n"
	       "  -H  debug HTTP port (default 8080, used with -d)\n"
	       "  -n  one-shot dump N frames then exit (with -d)\n"
	       "  -o  dump file prefix (default /tmp/isp_dbg)\n"
	       "  -L  MIPI 1-lane (default; kept for scripts)\n"
	       "  -2  legacy MIPI 2-lane (board YUV PLL; CSI shear on RAW)\n"
	       "  -S  sensor WxH (800x600 binning experimental; default 1600x1200)\n"
	       "  URI: rtsp://<ip>:%d/cam  (H.264 1280x720)\n"
	       "  ISP: edit /etc/m1s_isp.conf then kill -HUP <pid>\n"
	       "  dbg: wget http://<ip>:8080/y.pgm|nv12|stats\n",
	       prog, DEF_RTSP_PORT, DEF_FPS, DEF_RTSP_PORT);
}

int main(int argc, char **argv)
{
	int opt;

	while ((opt = getopt(argc, argv, "r:f:p:tdH:n:o:L2S:h")) != -1) {
		switch (opt) {
		case 'r': g_rtsp_port = atoi(optarg); break;
		case 'f': g_fps = atoi(optarg); break;
		case 'p': g_pidfile = optarg; break;
		case 't': g_isp_tune = 1; break;
		case 'd': g_debug = 1; break;
		case 'H': g_dbg_http_port = atoi(optarg); break;
		case 'n': g_dbg_count = atoi(optarg); break;
		case 'o': g_dbg_prefix = optarg; break;
		case 'L': g_csi_lanes = 1; break;
		case '2': g_csi_lanes = 2; break;
		case 'S':
			if (sscanf(optarg, "%dx%d", &g_sns_w, &g_sns_h) != 2 ||
			    g_sns_w < 16 || g_sns_h < 16) {
				fprintf(stderr, "bad -S %s (want WxH)\n", optarg);
				return 1;
			}
			break;
		default: usage(argv[0]); return 1;
		}
	}
	if (g_csi_lanes == 1 && !(g_sns_w == 800 && g_sns_h == 600) &&
	    !(g_sns_w == 1600 && g_sns_h == 1200)) {
		fprintf(stderr, "1-lane supports 1600x1200 or -S 800x600 only\n");
		return 1;
	}
	if (g_fps < 1) g_fps = DEF_FPS;
	if (!g_debug && !g_isp_tune && g_rtsp_port <= 0) {
		fprintf(stderr, "rtsp port required\n");
		return 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);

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

	if (g_debug) {
		int rc;
		if (h264_open_dev())
			return 1;
		if (cam_init())
			return 1;
		isp_reload_from_conf();
		rc = run_isp_debug();
		free(au_buf);
		if (h264_buf)
			munmap(h264_buf, BFLB_H264_BUF_SIZE);
		if (h264_fd >= 0)
			close(h264_fd);
		if (cam_buf)
			munmap(cam_buf, cam_buf_size);
		if (cam_fd >= 0) {
			ioctl(cam_fd, BFLB_CAM_IOC_STOP);
			close(cam_fd);
		}
		if (g_pidfile)
			unlink(g_pidfile);
		return rc;
	}

	if (g_isp_tune) {
		int rc;
		int attempt;
		/* Same bring-up order as RTSP path — H.264 DMA before NV12 rings. */
		if (h264_open_dev())
			return 1;
		if (cam_init())
			return 1;
		isp_reload_from_conf();
		/*
		 * Do not poll GET_FRAME immediately. Empirically the DVP FIFO
		 * stays empty if we wait-with-mutex right after ENABLE; letting
		 * CSI/ISP free-run for a few seconds matches the RTSP path
		 * (client connects later) and then frames appear.
		 */
		printf("[isp-tune] waiting 5s for CSI/ISP free-run...\n");
		fflush(stdout);
		usleep(5000000);
		for (attempt = 0; attempt < 10; attempt++) {
			struct isp_frame_stats st;
			if (sample_nv12_stats(&st) == 0) {
				printf("[isp-tune] live mean=%u std=%u before sweep\n",
				       st.mean, st.std);
				break;
			}
			usleep(200000);
			if (attempt == 9) {
				fprintf(stderr, "[isp-tune] still no ISP frames\n");
				return 2;
			}
		}
		rc = run_isp_tune();
		free(au_buf);
		if (h264_buf)
			munmap(h264_buf, BFLB_H264_BUF_SIZE);
		if (h264_fd >= 0)
			close(h264_fd);
		if (cam_buf)
			munmap(cam_buf, cam_buf_size);
		if (cam_fd >= 0) {
			ioctl(cam_fd, BFLB_CAM_IOC_STOP);
			close(cam_fd);
		}
		if (g_pidfile)
			unlink(g_pidfile);
		return rc;
	}

	/* Open H.264 before cam so IN+BS DMA is reserved before the NV12 rings. */
	if (h264_open_dev())
		return 1;
	if (cam_init())
		return 1;
	isp_reload_from_conf();
	if (isp_loop_start())
		fprintf(stderr, "[isp] closed-loop start failed (continuing)\n");
	if (h264_warmup_sps())
		fprintf(stderr, "[h264] warning: SPS/PPS not captured yet\n");

	int ls = listen_tcp((uint16_t)g_rtsp_port);
	if (ls < 0)
		return 1;
	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
	setsockopt(ls, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	printf("[RTSP] H.264 on :%d  (rtsp://<ip>:%d/cam) %dx%d @%dfps  %d-lane RAW+ISP\n",
	       g_rtsp_port, g_rtsp_port, ENC_W, ENC_H, g_fps, g_csi_lanes);
	printf("[RTSP] ISP live: Settings→ISP  or  edit /etc/m1s_isp.conf && kill -HUP %d\n",
	       (int)getpid());
	fflush(stdout);

	while (!g_quit) {
		int c;
		static uint64_t last_idle_sample;

		if (g_reload_isp) {
			g_reload_isp = 0;
			if (isp_reload_from_conf() == 0)
				printf("[RTSP] ISP reloaded from /etc/m1s_isp.conf\n");
			else
				fprintf(stderr, "[RTSP] ISP reload failed\n");
			isp_loop_reload_conf();
			fflush(stdout);
		}
		/* Keep AE/AWB fed when no RTSP client is pulling frames. */
		if (now_us() - last_idle_sample > 250000ULL) {
			struct isp_frame_stats st;
			sample_nv12_stats(&st);
			last_idle_sample = now_us();
		}
		c = accept(ls, NULL, NULL);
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
	isp_loop_stop();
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
