/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_BFLB_CAM_H
#define _UAPI_LINUX_BFLB_CAM_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define BFLB_CAM_IOC_MAGIC	'C'

/*
 * Hardware NV12 capture:
 *   Default ISP path (module_param isp_mode=1):
 *     CSI RAW10 → DVP_TSRC0 → DSP2 ISP → Scaler A (DSP2_OUTPUT) →
 *     OSD A → YUV Adjust A → YUV420_0 → CAM0/CAM1.
 *   Bypass (isp_mode=0): Scaler A (DSP2_INPUT) skips Bayer ISP.
 * Default sensor window: 1280×720 RAW10 → 1280×720 NV12.
 *
 * mmap layout (two DMA rings, contiguous):
 *   [Y0][Y1]...[Yn-1][UV0][UV1]...[UVn-1]
 * GET_FRAME returns Y offset and UV offset within that mmap.
 * frame_size = out_w * out_h * 3 / 2 (full NV12 bytes).
 *
 * ISP_* ioctls drive post-scaler YUV Adjust A (OEM DSP2_MISC) and, when the
 * RAW+DSP2 path is active, also DSP2 YUVC brightness/contrast (DSP2+0x34C).
 */
struct bflb_cam_start {
	__u32 src_width;	/* sensor width (default 1600; RAW path 1280) */
	__u32 src_height;	/* sensor height (default 1200; RAW path 720) */
	__u32 out_width;	/* scaled output width (default 1280) */
	__u32 out_height;	/* scaled output height (default 720) */
	__u32 buf_count;	/* number of frame buffers (2..4, default 2) */
	/* out: */
	__u32 frame_size;	/* NV12 bytes per frame (W*H*3/2) */
	__u32 buf_size;		/* total mmap size in bytes */
	__u32 y_size;		/* Y plane bytes (W*H) */
	__u32 uv_size;		/* UV plane bytes (W*H/2) */
};

struct bflb_cam_frame {
	__u32 timeout_ms;	/* in: max wait time in ms */
	/* out: */
	__u32 offset;		/* Y plane byte offset within mmap */
	__u32 uv_offset;	/* UV plane byte offset within mmap */
	__u32 size;		/* NV12 frame size (y_size + uv_size) */
	__u32 valid_frames;	/* queued frames before pop (min of Y/UV) */
	__u32 csi_status;	/* CSI INT_STATUS for diagnostics */
	__u32 cam_status;	/* CAM0 (Y) STATUS_AND_ERROR */
};

/*
 * Picture control (live, works while streaming):
 *   brightness: -128..127  → YUV Adjust y_luma + DSP2 YUVC brightness
 *   contrast:     50..200  → % of OEM y_mul0/1 + DSP2 YUVC contrast
 *   saturation:   50..200  → % of OEM uv_mul0/1 + DSP2 YUVC Cb/Cr sat
 */
struct bflb_cam_isp {
	__s32 brightness;
	__u32 contrast;
	__u32 saturation;
	__u32 reserved;
};

/*
 * DSP2 3DNR reference frame (YUV422, W*H*2), DMA-coherent + AXI_CTRL_NR3D.
 * enable=1 allocates/programs; enable=0 frees and disables AXI.
 */
struct bflb_cam_nr3d {
	__u32 enable;		/* in */
	__u32 width;		/* in: ISP active width (e.g. 1600) */
	__u32 height;		/* in: ISP active height (e.g. 1200) */
	__u32 phys;		/* out: buffer DMA address */
	__u32 size;		/* out: bytes allocated */
	__s32 status;		/* out: 0 ok, negative errno */
};

#define BFLB_CAM_IOC_START	_IOWR(BFLB_CAM_IOC_MAGIC, 1, struct bflb_cam_start)
#define BFLB_CAM_IOC_STOP	_IO(BFLB_CAM_IOC_MAGIC, 2)
#define BFLB_CAM_IOC_GET_FRAME	_IOWR(BFLB_CAM_IOC_MAGIC, 3, struct bflb_cam_frame)
#define BFLB_CAM_IOC_POP_FRAME	_IO(BFLB_CAM_IOC_MAGIC, 4)
#define BFLB_CAM_IOC_ENABLE	_IO(BFLB_CAM_IOC_MAGIC, 5)	/* CAM_Enable after sensor streams */
#define BFLB_CAM_IOC_GET_ISP	_IOR(BFLB_CAM_IOC_MAGIC, 6, struct bflb_cam_isp)
#define BFLB_CAM_IOC_SET_ISP	_IOW(BFLB_CAM_IOC_MAGIC, 7, struct bflb_cam_isp)
#define BFLB_CAM_IOC_NR3D	_IOWR(BFLB_CAM_IOC_MAGIC, 8, struct bflb_cam_nr3d)

#endif /* _UAPI_LINUX_BFLB_CAM_H */
