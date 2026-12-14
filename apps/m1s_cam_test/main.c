/*
 * m1s_cam_test - OV2685 MIPI CSI-2 NV12 capture verification.
 *
 * 1. Enables 24 MHz CAM_MCLK0, OV2685 PWDN/RST.
 * 2. Initializes OV2685 to 1600x1200 YUV422 2-lane MIPI.
 * 3. /dev/bflb_cam: Scaler A 1280x720 → YUV420 → CAM0/CAM1 NV12.
 * 4. Captures N frames, prints FPS and Y/UV statistics.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>

#include "bflb_cam.h"
#include "ov2685_regs.h"

#define GLB_BASE        0x20000000UL
#define GLB_MAP_SIZE    0x1000UL
#define GLB_CAM_CFG0    0x420
#define GLB_GPIO_CFG(n) (0x8c4 + (n) * 4)

#define OV2685_ADDR     0x3C

#define HBN_BASE            0x2000f000UL
#define HBN_PAD_CTRL_0      0x38

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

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
	if (fd < 0) { perror("open /dev/mem"); return -1; }
	volatile uint8_t *pg = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
				    HBN_BASE & ~0xfffUL);
	close(fd);
	if (pg == MAP_FAILED) { perror("mmap HBN"); return -1; }
	volatile uint32_t *hbn = (volatile uint32_t *)(pg + (HBN_BASE & 0xfffUL));
	uint32_t before = hbn[HBN_PAD_CTRL_0 / 4];
	uint32_t after = before & ~((1U << 27) | (1U << 28)) & ~((1U << 7) | (1U << 8));
	hbn[HBN_PAD_CTRL_0 / 4] = after;
	printf("HBN PAD_CTRL_0: 0x%08x -> 0x%08x\n", before, hbn[HBN_PAD_CTRL_0 / 4]);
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
	if (fd < 0) { perror("open /dev/i2c-0"); return -1; }

	uint8_t id_h = 0, id_l = 0;
	if (sccb_read(fd, 0x300A, &id_h) || sccb_read(fd, 0x300B, &id_l)) {
		fprintf(stderr, "OV2685 ID read failed\n");
		close(fd);
		return -1;
	}
	uint16_t id = ((uint16_t)id_h << 8) | id_l;
	printf("OV2685 chip ID: 0x%04x\n", id);
	if (id != 0x2685) {
		fprintf(stderr, "Unexpected chip ID!\n");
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
		if (sccb_write(fd, reg, (uint8_t)(val & 0xff)) != 0) {
			fprintf(stderr, "OV2685 write 0x%04x=0x%02x failed at idx %zu\n", reg, val, i);
			close(fd);
			return -1;
		}
	}
	close(fd);
	printf("OV2685 initialized (%zu regs written, streaming on)\n", n);
	return 0;
}

static void plane_stats(const char *tag, const uint8_t *p, uint32_t len)
{
	uint32_t nz = 0;
	uint64_t sum = 0;
	uint32_t step = len > 4096 ? 16 : 1;

	for (uint32_t k = 0; k < len; k += step) {
		if (p[k]) nz++;
		sum += p[k];
	}
	printf("  %s: len=%u sample_nz=%u avg=%llu\n", tag, len, nz,
	       (unsigned long long)(sum / (len / step ? len / step : 1)));
}

int main(int argc, char **argv)
{
	int nframes = (argc > 1) ? atoi(argv[1]) : 30;
	if (nframes <= 0) nframes = 30;

	if (gpio_hw_init() != 0) return 1;
	if (hbn_aon_pad_40_41_disable() != 0) return 1;

	int cfd = open("/dev/bflb_cam", O_RDWR);
	if (cfd < 0) { perror("open /dev/bflb_cam"); return 1; }

	struct bflb_cam_start st = {
		.src_width  = 1600,
		.src_height = 1200,
		.out_width  = 1280,
		.out_height = 720,
		.buf_count  = (argc > 2) ? atoi(argv[2]) : 2,
	};
	if (ioctl(cfd, BFLB_CAM_IOC_START, &st) < 0) {
		perror("BFLB_CAM_IOC_START");
		close(cfd);
		return 1;
	}
	printf("CAM started: NV12 %ux%u frame=%u y=%u uv=%u buf=%u\n",
	       st.out_width, st.out_height, st.frame_size, st.y_size, st.uv_size, st.buf_size);

	if (ov2685_init() != 0) {
		ioctl(cfd, BFLB_CAM_IOC_STOP);
		close(cfd);
		return 1;
	}

	uint8_t *buf = mmap(NULL, st.buf_size, PROT_READ, MAP_SHARED, cfd, 0);
	if (buf == MAP_FAILED) {
		perror("mmap /dev/bflb_cam");
		close(cfd);
		return 1;
	}

	if (ioctl(cfd, BFLB_CAM_IOC_ENABLE) < 0) {
		perror("BFLB_CAM_IOC_ENABLE");
		ioctl(cfd, BFLB_CAM_IOC_STOP);
		close(cfd);
		return 1;
	}

	uint64_t t0 = now_ms();
	int got = 0;
	for (int i = 0; i < nframes; i++) {
		struct bflb_cam_frame fr = { .timeout_ms = 2000 };
		if (ioctl(cfd, BFLB_CAM_IOC_GET_FRAME, &fr) < 0) {
			fprintf(stderr, "Frame %d GET_FRAME err=%d (%s) csi=0x%08x cam=0x%08x\n",
				i, errno, strerror(errno), fr.csi_status, fr.cam_status);
			break;
		}
		got++;
		if (i == 0 || i == nframes - 1) {
			const uint8_t *yp = buf + fr.offset;
			const uint8_t *uvp = buf + fr.uv_offset;
			uint32_t w = st.out_width, h = st.out_height;
			int best_s = (int)w;
			uint64_t best_score = 0;

			printf("Frame %d: y_off=%u uv_off=%u size=%u valid=%u csi=0x%x cam=0x%x\n",
			       i, fr.offset, fr.uv_offset, fr.size, fr.valid_frames,
			       fr.csi_status, fr.cam_status);
			plane_stats("Y", yp, st.y_size);
			plane_stats("UV", uvp, st.uv_size);
			printf("  Y head:");
			for (int k = 0; k < 16; k++) printf(" %02x", yp[k]);
			printf("\n  UV head:");
			for (int k = 0; k < 16; k++) printf(" %02x", uvp[k]);
			printf("\n");
			/* Guess luma stride: correlate row0 vs row1 for candidate pitches. */
			for (int s = 640; s <= 1920; s += 16) {
				uint64_t score = 0;
				if ((uint32_t)s * 2u > st.y_size)
					break;
				for (int x = 0; x < 256; x++) {
					int d = (int)yp[x] - (int)yp[s + x];
					score += (uint64_t)(256 - (d < 0 ? -d : d));
				}
				if (score > best_score) {
					best_score = score;
					best_s = s;
				}
			}
			printf("  Y stride guess: %d (expect %u) score=%llu\n",
			       best_s, w, (unsigned long long)best_score);
			/* UV even/odd byte means (NV12 U/V roughly ~128). */
			{
				uint64_t u_sum = 0, v_sum = 0;
				uint32_t n = st.uv_size / 2;
				if (n > 4096) n = 4096;
				for (uint32_t k = 0; k < n; k++) {
					u_sum += uvp[k * 2];
					v_sum += uvp[k * 2 + 1];
				}
				printf("  UV pair avg U=%llu V=%llu (n=%u)\n",
				       (unsigned long long)(u_sum / n),
				       (unsigned long long)(v_sum / n), n);
			}
			if (i == 0) {
				FILE *fy = fopen("/tmp/cam_y.bin", "wb");
				FILE *fu = fopen("/tmp/cam_uv.bin", "wb");
				if (fy) { fwrite(yp, 1, st.y_size, fy); fclose(fy); }
				if (fu) { fwrite(uvp, 1, st.uv_size, fu); fclose(fu); }
				printf("  dumped /tmp/cam_y.bin /tmp/cam_uv.bin\n");
			}
		}
		ioctl(cfd, BFLB_CAM_IOC_POP_FRAME);
		if (i < 6 || i % 10 == 0)
			printf("  [%d] valid=%u\n", i, fr.valid_frames);
		fflush(stdout);
	}
	uint64_t dt = now_ms() - t0;
	if (got > 0 && dt > 0)
		printf("Captured %d frames in %llu ms (%.1f FPS)\n",
		       got, (unsigned long long)dt, (double)got * 1000.0 / (double)dt);

	munmap(buf, st.buf_size);
	ioctl(cfd, BFLB_CAM_IOC_STOP);
	close(cfd);
	return got > 0 ? 0 : 1;
}
