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

static int mouse_fd = -1;
static int mouse_x = SCREEN_WIDTH / 2;
static int mouse_y = SCREEN_HEIGHT / 2;
static bool mouse_pressed = false;
static uint32_t mouse_last_scan_ms = 0;
static lv_obj_t *mouse_cursor_obj = NULL;

static lv_disp_draw_buf_t draw_buf;
static lv_color_t *buf1 = NULL;
static lv_disp_drv_t disp_drv;
static lv_indev_drv_t indev_drv;
static lv_indev_drv_t mouse_indev_drv;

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

/* 12x18 crisp white-with-black-outline arrow cursor (RGB565 + alpha) */
#define CURSOR_W 12
#define CURSOR_H 18
static const char *cursor_art[CURSOR_H] = {
    "X...........",
    "XX..........",
    "XOX.........",
    "XOOX........",
    "XOOOX.......",
    "XOOOOX......",
    "XOOOOOX.....",
    "XOOOOOOX....",
    "XOOOOOOOX...",
    "XOOOOOOOOX..",
    "XOOOOOOOOOX.",
    "XOOOOOOXXXXX",
    "XOOOXOOX....",
    "XOOX.XOOX...",
    "XOX..XOOX...",
    "XX....XOOX..",
    "X.....XOOX..",
    ".......XX..."
};
static uint8_t cursor_map[CURSOR_W * CURSOR_H * LV_IMG_PX_SIZE_ALPHA_BYTE];
static lv_img_dsc_t cursor_img_dsc;

static void build_cursor_img(void)
{
    uint8_t *p = cursor_map;
    for (int y = 0; y < CURSOR_H; y++) {
        for (int x = 0; x < CURSOR_W; x++) {
            char c = cursor_art[y][x];
            lv_color_t col;
            uint8_t opa;
            if (c == 'X') {
                col = lv_color_hex(0x000000);
                opa = 255;
            } else if (c == 'O') {
                col = lv_color_hex(0xFFFFFF);
                opa = 255;
            } else {
                col = lv_color_hex(0x000000);
                opa = 0;
            }
            p[0] = (uint8_t)(col.full & 0xFF);
            p[1] = (uint8_t)((col.full >> 8) & 0xFF);
            p[2] = opa;
            p += LV_IMG_PX_SIZE_ALPHA_BYTE;
        }
    }
    cursor_img_dsc.header.always_zero = 0;
    cursor_img_dsc.header.w = CURSOR_W;
    cursor_img_dsc.header.h = CURSOR_H;
    cursor_img_dsc.header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA;
    cursor_img_dsc.data_size = sizeof(cursor_map);
    cursor_img_dsc.data = cursor_map;
}

#define TEST_BIT(arr, bit) ((arr[(bit) / (8 * sizeof(unsigned long))] >> ((bit) % (8 * sizeof(unsigned long)))) & 1UL)

static int open_mouse_evdev(void)
{
    char path[32];
    for (int i = 1; i <= 10; i++) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        unsigned long ev_bits[(EV_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))] = {0};
        unsigned long rel_bits[(REL_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))] = {0};
        unsigned long key_bits[(KEY_MAX + 8 * sizeof(unsigned long)) / (8 * sizeof(unsigned long))] = {0};

        if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) >= 0 &&
            TEST_BIT(ev_bits, EV_REL) && TEST_BIT(ev_bits, EV_KEY) &&
            ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits) >= 0 &&
            TEST_BIT(rel_bits, REL_X) && TEST_BIT(rel_bits, REL_Y) &&
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) >= 0 &&
            TEST_BIT(key_bits, BTN_LEFT)) {
            char name[64] = "mouse";
            (void)ioctl(fd, EVIOCGNAME(sizeof(name)), name);
            printf("m1s_launcher: USB mouse attached: %s (%s)\n", path, name);
            return fd;
        }
        close(fd);
    }
    return -1;
}

static void mouse_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;
    struct input_event ev;

    if (mouse_fd < 0) {
        uint32_t now = hal_get_tick_ms();
        if (now - mouse_last_scan_ms >= 1000U) {
            mouse_last_scan_ms = now;
            mouse_fd = open_mouse_evdev();
            if (mouse_fd >= 0 && mouse_cursor_obj) {
                lv_obj_clear_flag(mouse_cursor_obj, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    if (mouse_fd >= 0) {
        ssize_t n;
        while ((n = read(mouse_fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_REL) {
                if (ev.code == REL_X) {
                    mouse_x += ev.value;
                } else if (ev.code == REL_Y) {
                    mouse_y += ev.value;
                }
            } else if (ev.type == EV_KEY && ev.code == BTN_LEFT) {
                mouse_pressed = (ev.value != 0);
            }
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            printf("m1s_launcher: USB mouse disconnected\n");
            close(mouse_fd);
            mouse_fd = -1;
            mouse_pressed = false;
            if (mouse_cursor_obj) {
                lv_obj_add_flag(mouse_cursor_obj, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    if (mouse_x < 0) mouse_x = 0;
    if (mouse_x >= (int)fb_w) mouse_x = (int)fb_w - 1;
    if (mouse_y < 0) mouse_y = 0;
    if (mouse_y >= (int)fb_h) mouse_y = (int)fb_h - 1;

    data->point.x = (lv_coord_t)mouse_x;
    data->point.y = (lv_coord_t)mouse_y;
    data->state = mouse_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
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

    /* USB mouse input device (auto-detects & hot-plugs /dev/input/event1..10) */
    mouse_x = (int)(fb_w / 2);
    mouse_y = (int)(fb_h / 2);
    mouse_fd = open_mouse_evdev();
    mouse_last_scan_ms = hal_get_tick_ms();

    lv_indev_drv_init(&mouse_indev_drv);
    mouse_indev_drv.type = LV_INDEV_TYPE_POINTER;
    mouse_indev_drv.read_cb = mouse_read_cb;
    lv_indev_t *mouse_indev = lv_indev_drv_register(&mouse_indev_drv);

    build_cursor_img();
    mouse_cursor_obj = lv_img_create(lv_scr_act());
    lv_img_set_src(mouse_cursor_obj, &cursor_img_dsc);
    lv_indev_set_cursor(mouse_indev, mouse_cursor_obj);
    if (mouse_fd < 0) {
        lv_obj_add_flag(mouse_cursor_obj, LV_OBJ_FLAG_HIDDEN);
    }

    printf("m1s_launcher HAL ready: %ux%u, touch_fd=%d, mouse_fd=%d\n",
           fb_w, fb_h, touch_fd, mouse_fd);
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
    if (mouse_fd >= 0) {
        close(mouse_fd);
        mouse_fd = -1;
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
