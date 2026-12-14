/*
 * m1s_ov2685_probe - Stage 1 hardware bring-up check for OV2685 MIPI camera
 *
 * Pinout:
 *   IO40 : CAM_PWDN  (output, 0 = normal / active)
 *   IO41 : CAM_RST   (output, 0 -> 1 reset pulse)
 *   IO33 : CAM_MCLK0 (CLOCK_OUT = 31, cam_ref_clk = 96 MHz / 4 = 24 MHz)
 *   IO6  : CAM_I2C0_SCL (/dev/i2c-0)
 *   IO7  : CAM_I2C0_SDA (/dev/i2c-0)
 *
 * Reads OV2685 chip ID registers 0x300A/0x300B (expected 0x26 0x85) at I2C 0x3C.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define GLB_BASE        0x20000000U
#define GLB_MAP_SIZE    0x1000U
#define GLB_CAM_CFG0    0x420U
#define GLB_GPIO_CFG0   0x8C4U

#define PIN_MCLK0       33
#define PIN_PWDN        40
#define PIN_RST         41

#define GPIO_FUN_SWGPIO     11U
#define GPIO_FUN_CLOCK_OUT  31U

#define OV2685_I2C_ADDR 0x3C

static inline uint32_t rd32(volatile uint8_t *base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
}

static void gpio_set_out(volatile uint8_t *glb, int pin, int val)
{
	uint32_t off = GLB_GPIO_CFG0 + (uint32_t)pin * 4U;
	uint32_t cfg = (GPIO_FUN_SWGPIO << 8) | (1U << 6) | (1U << 1) | (val ? (1U << 24) : 0U);

	/* SWGPIO, OE=1 (bit 6), SMT=1 (bit 1), O=val (bit 24) */
	wr32(glb, off, cfg);
}

static void cam_mclk_enable_24m(volatile uint8_t *glb)
{
	uint32_t v;

	/* GLB_CAM_CFG0: disable -> WIFIPLL_96M (1) / 4 (div=3) -> enable */
	v = rd32(glb, GLB_CAM_CFG0);
	v &= ~(1U << 27);
	wr32(glb, GLB_CAM_CFG0, v);

	v &= ~((3U << 28) | (3U << 30));
	v |= (1U << 28) | (3U << 30);
	wr32(glb, GLB_CAM_CFG0, v);

	v |= (1U << 27);
	wr32(glb, GLB_CAM_CFG0, v);

	/* IO33 -> CLOCK_OUT (func 31), drive=1, SMT=1 */
	wr32(glb, GLB_GPIO_CFG0 + PIN_MCLK0 * 4U, (GPIO_FUN_CLOCK_OUT << 8) | (1U << 2) | (1U << 1));
}

static int ov_read_reg16(int fd, uint8_t addr, uint16_t reg, uint8_t *val)
{
	uint8_t wbuf[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF) };
	struct i2c_msg msgs[2] = {
		{ .addr = addr, .flags = 0,        .len = 2, .buf = wbuf },
		{ .addr = addr, .flags = I2C_M_RD, .len = 1, .buf = val  },
	};
	struct i2c_rdwr_ioctl_data data = { .msgs = msgs, .nmsgs = 2 };

	return ioctl(fd, I2C_RDWR, &data) < 0 ? -1 : 0;
}

int main(void)
{
	int mfd = open("/dev/mem", O_RDWR | O_SYNC);
	if (mfd < 0) {
		perror("open /dev/mem");
		return 1;
	}
	volatile uint8_t *glb = mmap(NULL, GLB_MAP_SIZE, PROT_READ | PROT_WRITE,
				     MAP_SHARED, mfd, GLB_BASE);
	if (glb == MAP_FAILED) {
		perror("mmap GLB");
		close(mfd);
		return 1;
	}

	printf("1) Enabling 24 MHz CAM_MCLK0 on IO%d...\n", PIN_MCLK0);
	cam_mclk_enable_24m(glb);

	printf("2) Powering on OV2685 (IO%d PWDN=0, IO%d RST 0->1)...\n", PIN_PWDN, PIN_RST);
	gpio_set_out(glb, PIN_PWDN, 0);
	gpio_set_out(glb, PIN_RST, 0);
	usleep(20000);
	gpio_set_out(glb, PIN_RST, 1);
	usleep(20000);

	munmap((void *)glb, GLB_MAP_SIZE);
	close(mfd);

	int ifd = open("/dev/i2c-0", O_RDWR);
	if (ifd < 0) {
		perror("open /dev/i2c-0");
		return 1;
	}

	uint8_t id_h = 0, id_l = 0;
	if (ov_read_reg16(ifd, OV2685_I2C_ADDR, 0x300A, &id_h) == 0 &&
	    ov_read_reg16(ifd, OV2685_I2C_ADDR, 0x300B, &id_l) == 0) {
		printf("3) OV2685 @ 0x%02X: CHIP ID = 0x%02X%02X (%s)\n",
		       OV2685_I2C_ADDR, id_h, id_l,
		       (id_h == 0x26 && id_l == 0x85) ? "OK - OV2685 detected!" : "unexpected ID");
	} else {
		fprintf(stderr, "3) Failed to read OV2685 @ 0x%02X: %s\n",
			OV2685_I2C_ADDR, strerror(errno));
		close(ifd);
		return 1;
	}

	close(ifd);
	return 0;
}
