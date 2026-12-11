/*
 * m1s_h264_test - hardware H.264 encoder smoke test
 *
 * Grabs the LVGL framebuffer (/dev/fb0, RGB565, 800x480), converts it to NV12,
 * encodes N frames with the BL808 hardware H.264 encoder (/dev/bflb_h264),
 * keeps the Annex-B bitstream in RAM and reports per-frame statistics.
 *
 * usage: m1s_h264_test [frames=30] [out.h264]
 *   out.h264 (optional): write the whole in-memory stream to this file.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/fb.h>

#include "bflb_h264.h"

#define FB_DEV		"/dev/fb0"
#define H264_DEV	"/dev/bflb_h264"
#define STREAM_CAP	(4 * 1024 * 1024)

static uint16_t *fb_mem;
static size_t fb_mem_size;
static uint32_t fb_w, fb_h, fb_stride_px;

static int fb_open(void)
{
	struct fb_var_screeninfo vi;
	struct fb_fix_screeninfo fi;
	int fd = open(FB_DEV, O_RDONLY);

	if (fd < 0) {
		perror("open " FB_DEV);
		return -1;
	}
	if (ioctl(fd, FBIOGET_VSCREENINFO, &vi) || ioctl(fd, FBIOGET_FSCREENINFO, &fi)) {
		perror("fb ioctl");
		return -1;
	}
	if (vi.bits_per_pixel != 16) {
		fprintf(stderr, "fb bpp %u unsupported (need RGB565)\n", vi.bits_per_pixel);
		return -1;
	}
	fb_w = vi.xres;
	fb_h = vi.yres;
	fb_stride_px = fi.line_length / 2;
	fb_mem_size = fi.smem_len;
	fb_mem = mmap(NULL, fb_mem_size, PROT_READ, MAP_SHARED, fd, 0);
	if (fb_mem == MAP_FAILED) {
		perror("mmap " FB_DEV);
		fb_mem = NULL;
		return -1;
	}
	return 0;
}

static inline int clamp8(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* RGB565 framebuffer -> NV12 (Y plane, then interleaved UV), BT.601 limited */
static void fb_to_nv12(uint8_t *dst)
{
	uint8_t *yp = dst;
	uint8_t *uvp = dst + BFLB_H264_WIDTH * BFLB_H264_HEIGHT;

	for (uint32_t y = 0; y < BFLB_H264_HEIGHT; y += 2) {
		const uint16_t *r0 = fb_mem + (size_t)y * fb_stride_px;
		const uint16_t *r1 = r0 + fb_stride_px;

		for (uint32_t x = 0; x < BFLB_H264_WIDTH; x += 2) {
			int R[4], G[4], B[4];
			const uint16_t p[4] = { r0[x], r0[x + 1], r1[x], r1[x + 1] };

			for (int i = 0; i < 4; i++) {
				int r = (p[i] >> 11) & 0x1F, g = (p[i] >> 5) & 0x3F, b = p[i] & 0x1F;

				R[i] = (r << 3) | (r >> 2);
				G[i] = (g << 2) | (g >> 4);
				B[i] = (b << 3) | (b >> 2);
				int yv = ((66 * R[i] + 129 * G[i] + 25 * B[i] + 128) >> 8) + 16;
				uint8_t *out = (i & 2) ? yp + (size_t)(y + 1) * BFLB_H264_WIDTH
						       : yp + (size_t)y * BFLB_H264_WIDTH;
				out[x + (i & 1)] = (uint8_t)clamp8(yv);
			}

			int ar = (R[0] + R[1] + R[2] + R[3]) / 4;
			int ag = (G[0] + G[1] + G[2] + G[3]) / 4;
			int ab = (B[0] + B[1] + B[2] + B[3]) / 4;
			int u = ((-38 * ar - 74 * ag + 112 * ab + 128) >> 8) + 128;
			int v = ((112 * ar - 94 * ag - 18 * ab + 128) >> 8) + 128;
			uint8_t *uv = uvp + (size_t)(y / 2) * BFLB_H264_WIDTH + x;

			uv[0] = (uint8_t)clamp8(u);
			uv[1] = (uint8_t)clamp8(v);
		}
	}
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
	int frames = (argc > 1) ? atoi(argv[1]) : 30;
	const char *out_path = (argc > 2) ? argv[2] : NULL;
	uint8_t *tmp_nv12 = NULL;
	uint8_t *stream = NULL;
	size_t stream_len = 0;
	int hw = -1, rc = 1;
	uint8_t *in_map = NULL, *bs_map = NULL;
	uint32_t nal_cnt[32] = {0};
	uint32_t n_i = 0, n_p = 0;
	double t_total = 0, t_max = 0, t_min = 1e9;

	if (frames < 1)
		frames = 1;

	if (fb_open())
		return 1;
	if (fb_w != BFLB_H264_WIDTH || fb_h != BFLB_H264_HEIGHT) {
		fprintf(stderr, "screen %ux%u, encoder needs %ux%u\n",
			fb_w, fb_h, BFLB_H264_WIDTH, BFLB_H264_HEIGHT);
		return 1;
	}

	hw = open(H264_DEV, O_RDWR);
	if (hw < 0) {
		perror("open " H264_DEV);
		return 1;
	}
	in_map = mmap(NULL, BFLB_H264_BUF_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, hw, 0);
	if (in_map == MAP_FAILED) {
		perror("mmap " H264_DEV);
		in_map = NULL;
		goto out;
	}
	bs_map = in_map + BFLB_H264_BS_OFFSET;

	tmp_nv12 = malloc(BFLB_H264_IN_SIZE);
	stream = malloc(STREAM_CAP);
	if (!tmp_nv12 || !stream) {
		fprintf(stderr, "out of memory\n");
		goto out;
	}

	printf("m1s_h264_test: %d frames of %ux%u NV12 -> H.264 (in-memory)\n",
	       frames, BFLB_H264_WIDTH, BFLB_H264_HEIGHT);

	for (int i = 0; i < frames; i++) {
		struct bflb_h264_encode req;
		double t0, dt;

		fb_to_nv12(tmp_nv12);
		memcpy(in_map + BFLB_H264_IN_Y_OFFSET, tmp_nv12, BFLB_H264_IN_SIZE);

		memset(&req, 0, sizeof(req));
		req.width = BFLB_H264_WIDTH;
		req.height = BFLB_H264_HEIGHT;

		t0 = now_ms();
		if (ioctl(hw, BFLB_H264_IOC_ENCODE, &req) < 0) {
			printf("frame %d: ENCODE failed: %s\n", i, strerror(errno));
			goto out;
		}
		dt = now_ms() - t0;
		t_total += dt;
		if (dt > t_max) t_max = dt;
		if (dt < t_min) t_min = dt;

		/*
		 * Keep the access unit in RAM. Each unit starts 16-byte aligned:
		 * glibc memcpy may issue 8-byte loads from a misaligned source,
		 * which the C906 traps (SIGBUS BUS_ADRALN). Zero padding between
		 * access units is legal in an Annex-B byte stream.
		 */
		stream_len = (stream_len + 15) & ~(size_t)15;
		if (stream_len + req.bs_len <= STREAM_CAP) {
			memcpy(stream + stream_len, bs_map, req.bs_len);
			stream_len += req.bs_len;
		} else {
			printf("in-memory stream full at frame %d\n", i);
		}

		/* count NAL units of this access unit */
		for (uint32_t k = 0; k + 3 < req.bs_len; k++) {
			if (bs_map[k] == 0 && bs_map[k + 1] == 0 && bs_map[k + 2] == 1) {
				nal_cnt[bs_map[k + 3] & 0x1F]++;
				k += 2;
			}
		}

		if (req.frame_type == BFLB_H264_FRAME_I) n_i++;
		else n_p++;

		printf("frame %3d %s bytes %7u enc %6.1f ms  head %02x %02x %02x %02x %02x\n",
		       i, req.frame_type == BFLB_H264_FRAME_I ? "I" : "P",
		       req.bs_len, dt,
		       bs_map[0], bs_map[1], bs_map[2], bs_map[3], bs_map[4]);
		fflush(stdout);
	}

	printf("\nsummary: I=%u P=%u, stream %zu bytes in RAM, enc min/avg/max = %.1f/%.1f/%.1f ms\n",
	       n_i, n_p, stream_len, t_min, t_total / frames, t_max);
	printf("NAL types: SPS(7)=%u PPS(8)=%u IDR(5)=%u non-IDR(1)=%u\n",
	       nal_cnt[7], nal_cnt[8], nal_cnt[5], nal_cnt[1]);

	if (out_path) {
		FILE *f = fopen(out_path, "wb");

		if (!f) {
			perror("fopen");
		} else {
			fwrite(stream, 1, stream_len, f);
			fclose(f);
			printf("wrote %s (%zu bytes); play with: ffplay %s\n",
			       out_path, stream_len, out_path);
		}
	}
	rc = 0;

out:
	free(tmp_nv12);
	free(stream);
	if (in_map)
		munmap(in_map, BFLB_H264_BUF_SIZE);
	if (hw >= 0)
		close(hw);
	if (fb_mem)
		munmap(fb_mem, fb_mem_size);
	return rc;
}
