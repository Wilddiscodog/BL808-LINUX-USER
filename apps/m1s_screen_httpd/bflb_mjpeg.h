/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * BL808 hardware MJPEG encoder user API (/dev/bflb_mjpeg)
 *
 * Usage:
 *   fd  = open("/dev/bflb_mjpeg", O_RDWR);
 *   buf = mmap(NULL, BFLB_MJPEG_BUF_SIZE, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
 *   // write YUYV (Y0 U Y1 V) frame of width x height into buf[0 .. w*h*2)
 *   req = { .width = w, .height = h };
 *   ioctl(fd, BFLB_MJPEG_IOC_ENCODE, &req);
 *   // JPEG is at buf + req.jpeg_offset, length req.jpeg_len
 */
#ifndef _UAPI_LINUX_BFLB_MJPEG_H
#define _UAPI_LINUX_BFLB_MJPEG_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define BFLB_MJPEG_MAX_W        800
#define BFLB_MJPEG_MAX_H        480
#define BFLB_MJPEG_IN_SIZE      0x100000U
#define BFLB_MJPEG_OUT_SIZE     0x080000U
#define BFLB_MJPEG_BUF_SIZE     (BFLB_MJPEG_IN_SIZE + BFLB_MJPEG_OUT_SIZE)

struct bflb_mjpeg_encode {
	__u32 width;        /* in: frame width  (multiple of 16) */
	__u32 height;       /* in: frame height (multiple of 8)  */
	__u32 jpeg_offset;  /* out: JPEG offset inside the mmap buffer */
	__u32 jpeg_len;     /* out: JPEG length in bytes */
};

#define BFLB_MJPEG_IOC_ENCODE   _IOWR('M', 1, struct bflb_mjpeg_encode)

#endif /* _UAPI_LINUX_BFLB_MJPEG_H */
