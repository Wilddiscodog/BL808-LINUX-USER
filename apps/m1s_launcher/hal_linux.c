#include "hal_linux.h"
#include "lvgl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>

static int fb_fd = -1;
static int tty_fd = -1;
static uint16_t *fb_mem = NULL;
static size_t fb_size = 0;
static uint32_t fb_w = SCREEN_WIDTH;
static uint32_t fb_h = SCREEN_HEIGHT;
static uint32_t fb_line_len = SCREEN_WIDTH * 2;

static int touch_fd = -1;
static int touch_x = 0;
static int touch_y = 0;
static bool touch_pressed = false;

static lv_disp_draw_buf_t draw_buf;
static lv_color_t *buf1 = NULL;
static lv_disp_drv_t disp_drv;
static lv_indev_drv_t indev_drv;

uint32_t hal_get_tick_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000U + ts.tv_nsec / 1000000U);
}

static void fb_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
    if (!fb_mem) {
        lv_disp_flush_ready(drv);
        return;
    }

    int32_t x1 = area->x1 < 0 ? 0 : area->x1;
    int32_t y1 = area->y1 < 0 ? 0 : area->y1;
    int32_t x2 = area->x2 >= (int32_t)fb_w ? (int32_t)fb_w - 1 : area->x2;
    int32_t y2 = area->y2 >= (int32_t)fb_h ? (int32_t)fb_h - 1 : area->y2;

    int32_t w = x2 - x1 + 1;
    uint32_t stride_px = fb_line_len / 2;

    for (int32_t y = y1; y <= y2; y++) {
        memcpy(&fb_mem[y * stride_px + x1], color_p, (size_t)w * sizeof(uint16_t));
        color_p += w;
    }

    lv_disp_flush_ready(drv);
}

static void touch_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    struct input_event ev;

    if (touch_fd >= 0) {
        while (read(touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_X || ev.code == ABS_MT_POSITION_X) {
                    touch_x = ev.value;
                } else if (ev.code == ABS_Y || ev.code == ABS_MT_POSITION_Y) {
                    touch_y = ev.value;
                } else if (ev.code == ABS_MT_TRACKING_ID) {
                    touch_pressed = (ev.value >= 0);
                }
            } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                touch_pressed = (ev.value != 0);
            }
        }
    }

    if (touch_x < 0) touch_x = 0;
    if (touch_x >= (int)fb_w) touch_x = (int)fb_w - 1;
    if (touch_y < 0) touch_y = 0;
    if (touch_y >= (int)fb_h) touch_y = (int)fb_h - 1;

    data->point.x = (lv_coord_t)touch_x;
    data->point.y = (lv_coord_t)touch_y;
    data->state = touch_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void disable_fbcon_cursor(void)
{
    int fd = open("/sys/class/graphics/fbcon/cursor_blink", O_WRONLY);
    if (fd >= 0) {
        ssize_t n = write(fd, "0\n", 2);
        (void)n;
        close(fd);
    }

    tty_fd = open("/dev/tty0", O_RDWR);
    if (tty_fd < 0) {
        tty_fd = open("/dev/tty1", O_RDWR);
    }
    if (tty_fd >= 0) {
        /* Switch VT to graphics mode so fbcon stops drawing its blinking cursor */
        (void)ioctl(tty_fd, KDSETMODE, KD_GRAPHICS);
    }
}

int hal_linux_init(void)
{
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;

    disable_fbcon_cursor();

    fb_fd = open("/dev/fb0", O_RDWR);
    if (fb_fd < 0) {
        perror("open /dev/fb0");
        return -1;
    }

    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &finfo) == 0 &&
        ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
        fb_w = vinfo.xres;
        fb_h = vinfo.yres;
        fb_line_len = finfo.line_length;
        fb_size = finfo.smem_len;
    } else {
        fb_w = SCREEN_WIDTH;
        fb_h = SCREEN_HEIGHT;
        fb_line_len = SCREEN_WIDTH * 2;
        fb_size = SCREEN_WIDTH * SCREEN_HEIGHT * 2;
    }

    fb_mem = (uint16_t *)mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb_mem == MAP_FAILED) {
        perror("mmap /dev/fb0");
        fb_mem = NULL;
        close(fb_fd);
        fb_fd = -1;
        return -1;
    }

    /* Open GT911 touchscreen */
    touch_fd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    if (touch_fd < 0) {
        perror("open /dev/input/event0 (continuing without touch)");
    }

    lv_init();

    size_t buf_pixels = fb_w * 80;
    buf1 = (lv_color_t *)malloc(buf_pixels * sizeof(lv_color_t));
    if (!buf1) {
        fprintf(stderr, "Failed to allocate LVGL draw buffer\n");
        return -1;
    }

    lv_disp_draw_buf_init(&draw_buf, buf1, NULL, buf_pixels);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = (lv_coord_t)fb_w;
    disp_drv.ver_res = (lv_coord_t)fb_h;
    disp_drv.flush_cb = fb_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);

    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = touch_read_cb;
    lv_indev_drv_register(&indev_drv);

    printf("m1s_launcher HAL ready: %ux%u, touch_fd=%d\n", fb_w, fb_h, touch_fd);
    return 0;
}

void hal_linux_deinit(void)
{
    if (buf1) {
        free(buf1);
        buf1 = NULL;
    }
    if (touch_fd >= 0) {
        close(touch_fd);
        touch_fd = -1;
    }
    if (fb_mem) {
        munmap(fb_mem, fb_size);
        fb_mem = NULL;
    }
    if (fb_fd >= 0) {
        close(fb_fd);
        fb_fd = -1;
    }
    if (tty_fd >= 0) {
        (void)ioctl(tty_fd, KDSETMODE, KD_TEXT);
        close(tty_fd);
        tty_fd = -1;
    }
}
