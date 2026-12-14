/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * BL808 hardware H.264 encoder (VIDEO block @0x30022000), user API.
 *
 * mmap region (userspace): input NV12 + bitstream only.
 * Reference/EXT DMA buffers are allocated separately inside the driver.
 *
 *   buf[IN_Y_OFFSET ..] = NV12 (UV at width*height)
 *   ioctl(ENCODE) → bitstream at buf + req.bs_offset
 */
#ifndef _UAPI_LINUX_BFLB_H264_H
#define _UAPI_LINUX_BFLB_H264_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define BFLB_H264_MAX_WIDTH		1280
#define BFLB_H264_MAX_HEIGHT		720

#define BFLB_H264_WIDTH			BFLB_H264_MAX_WIDTH
#define BFLB_H264_HEIGHT		BFLB_H264_MAX_HEIGHT

#define BFLB_H264_IN_Y_OFFSET		0x00000000U
#define BFLB_H264_IN_SIZE_MAX		(BFLB_H264_MAX_WIDTH * BFLB_H264_MAX_HEIGHT * 3 / 2)

/* Userspace mmap: input region then bitstream (refs are kernel-private). */
#define BFLB_H264_IN_REGION		0x00160000U	/* ≥ IN_SIZE_MAX, 4K aligned */
#define BFLB_H264_BS_OFFSET		BFLB_H264_IN_REGION
#define BFLB_H264_BS_SIZE		0x00040000U	/* 256 KB */
#define BFLB_H264_BUF_SIZE		(BFLB_H264_BS_OFFSET + BFLB_H264_BS_SIZE)

#define BFLB_H264_FRAME_I		0
#define BFLB_H264_FRAME_P		1
#define BFLB_H264_FLAG_FORCE_IDR	0x00000001U

struct bflb_h264_encode {
	__u32 width;
	__u32 height;
	__u32 frame_type;
	__u32 bs_offset;
	__u32 bs_len;
	__u32 flags;
};

#define BFLB_H264_IOC_ENCODE	_IOWR('H', 1, struct bflb_h264_encode)

#endif /* _UAPI_LINUX_BFLB_H264_H */
