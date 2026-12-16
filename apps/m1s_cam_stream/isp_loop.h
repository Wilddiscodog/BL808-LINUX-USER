/*
 * Closed-loop ISP control for BL808 DSP2 (AE/AWB/WDR/NR/EE/…).
 * Runs as a pthread alongside RTSP; consumes NV12 stats published by encode path.
 */
#ifndef M1S_ISP_LOOP_H
#define M1S_ISP_LOOP_H

#include <stdint.h>

struct isp_loop_frame_stats {
	unsigned mean;
	unsigned std;
	unsigned chroma;
	unsigned clip_lo;	/* count of samples <=2 */
	unsigned clip_hi;	/* count of samples >=253 */
	unsigned samples;
	unsigned u_mean;	/* 0..255, 128 neutral */
	unsigned v_mean;
	uint8_t min_y;
	uint8_t max_y;
};

/* Publish latest NV12 stats from encoder thread (non-blocking). */
void isp_loop_publish_stats(const struct isp_loop_frame_stats *st);

/* Start/stop closed-loop thread. Returns 0 on success. */
int isp_loop_start(void);
void isp_loop_stop(void);

/* Reload enables/targets from /etc/m1s_isp.conf (also called on SIGHUP). */
void isp_loop_reload_conf(void);

/* One-shot apply static modules (BLC/DPC/LSC/CCM/Gamma/BNR defaults). */
void isp_loop_apply_static_modules(void);

#endif
