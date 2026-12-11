/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * BL808 hardware H.264 encoder (VIDEO block @0x30022000), user API.
 *
 * Usage:
 *   fd  = open("/dev/bflb_h264", O_RDWR);   // allocates the DMA buffers
 *   buf = mmap(NULL, BFLB_H264_BUF_SIZE, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
 *   // write NV12 frame into buf[IN_Y_OFFSET ..], then ioctl(BFLB_H264_IOC_ENCODE)
 *   // bitstream is at buf + req.bs_offset, length req.bs_len
 *
 * The DMA buffers are allocated on the first open() and freed on the last
 * close(), so the ~2.25 MB is only held while an encoder user is active.
 *
 * Buffer layout (one mmap'ed region of BFLB_H264_BUF_SIZE bytes):
 *   [BFLB_H264_IN_Y_OFFSET,  +W*H)        input NV12 Y plane
 *   [BFLB_H264_IN_UV_OFFSET, +W*H/2)      input NV12 interleaved UV plane
 *   [BFLB_H264_BS_OFFSET,    +BS_SIZE)    output H.264 bitstream (Annex-B)
 */
#ifndef _UAPI_LINUX_BFLB_H264_H
#define _UAPI_LINUX_BFLB_H264_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define BFLB_H264_WIDTH			800
#define BFLB_H264_HEIGHT		480

#define BFLB_H264_IN_Y_OFFSET		0x00000000U
#define BFLB_H264_IN_UV_OFFSET		0x0005DC00U	/* 800*480 = 384000 */
#define BFLB_H264_IN_SIZE		0x0008CA00U	/* 800*480*3/2 = 576000 */
#define BFLB_H264_REF0_OFFSET		0x00090000U	/* reference frame slot 0 */
#define BFLB_H264_REF1_OFFSET		0x00122000U	/* reference frame slot 1 */
#define BFLB_H264_EXT_OFFSET		0x001B4000U	/* EXT_DATA buffer */
#define BFLB_H264_REF_SIZE		0x00092000U	/* >= luvsize<<10 = 596992 */
#define BFLB_H264_BS_OFFSET		0x00200000U
#define BFLB_H264_BS_SIZE		0x00040000U	/* 256 KB, >> one 800x480 IDR */
#define BFLB_H264_BUF_SIZE		(BFLB_H264_BS_OFFSET + BFLB_H264_BS_SIZE)

#define BFLB_H264_FRAME_I		0
#define BFLB_H264_FRAME_P		1

/* struct bflb_h264_encode.flags */
#define BFLB_H264_FLAG_FORCE_IDR	0x00000001U	/* in: request an I frame */

struct bflb_h264_encode {
	__u32 width;		/* in: must be BFLB_H264_WIDTH */
	__u32 height;		/* in: must be BFLB_H264_HEIGHT */
	__u32 frame_type;	/* out: BFLB_H264_FRAME_I / _P */
	__u32 bs_offset;	/* out: offset of the NAL bytes in the mmap region */
	__u32 bs_len;		/* out: byte count of this access unit */
	__u32 flags;		/* in: BFLB_H264_FLAG_* */
};

#define BFLB_H264_IOC_ENCODE	_IOWR('H', 1, struct bflb_h264_encode)

#endif /* _UAPI_LINUX_BFLB_H264_H */
