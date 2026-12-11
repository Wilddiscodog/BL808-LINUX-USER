/* AUTO-GENERATED from M1s_BL808_SDK vdo_reg.h - do not edit by hand */
#ifndef __BFLB_H264_REGS_H__
#define __BFLB_H264_REGS_H__

struct bflb_h264_field {
	u32 off;
	u8 pos;
	u8 len;
};

/* register offsets (from base 0x30022000) */
#define R_H264_FRAME_BASE_ADDR_Y 0x8
#define R_H264_FRAME_BASE_ADDR_UV 0xc
#define R_H264_BS_BASE_ADDR 0x10
#define R_H264_BS_SIZE 0x18
#define R_H264_BS_FULL_THR 0x1c
#define R_H264_Y_FRAME_MEM_SIZE 0x144
#define R_H264_UV_FRAME_MEM_SIZE 0x148
#define R_SRC_CTRL 0x188
#define R_H264_Y_SRCBF_SIZE 0x1cc
#define R_H264_UV_SRCBF_SIZE 0x1d0
#define R_H264_REFY0_BASE_ADDR 0x18c
#define R_H264_REFU0_BASE_ADDR 0x190
#define R_H264_REFV0_BASE_ADDR 0x194
#define R_H264_REFY1_BASE_ADDR 0x198
#define R_H264_REFU1_BASE_ADDR 0x19c
#define R_H264_REFV1_BASE_ADDR 0x1a0
#define R_H264_EXT_BASE_ADDR 0x1a4
#define R_TOTAL_BYTECOUNT 0x10c
#define R_FRAME_BYTECOUNT 0x110
#define R_INT_CLR 0x104
#define R_H264_SRC_BF_HEIGHT 0x20
#define R_H264_ENCODER_CTRL 0x0
#define R_CORE_REG0 0x24
#define R_CORE_REG8 0x44
#define R_PADDING_CTRL 0xc4
#define R_CORE_DBG2 0x1c4
#define R_INT 0x100
#define R_H264_PFCH_CTRL 0x228
#define R_H264_HWBACK_MODE 0x240
#define R_H264_FRAME_SIZE 0x4
#define R_H264_LB_BASE_ADDR 0x14
#define R_SRC_DVP_SEL 0xc0
#define R_H264_ENCODER_CTRL 0x0
#define R_H264_FRAME_SIZE 0x4
#define R_PADDING_CTRL 0xc4
#define R_H264_SRC_BF_HEIGHT 0x20
#define R_H264_PFCH_CTRL 0x228
#define R_H264_HWBACK_MODE 0x240
#define R_CORE_DBG2 0x1c4
#define R_INT 0x100
#define R_CORE_REG0 0x24
#define R_CORE_REG1 0x28
#define R_CORE_REG2 0x2c
#define R_CORE_REG3 0x30
#define R_CORE_REG4 0x34
#define R_CORE_REG5 0x38
#define R_CORE_REG6 0x3c
#define R_CORE_REG7 0x40
#define R_CORE_REG8 0x44
#define R_CORE_REG9 0x48
#define R_CORE_REG10 0x4c
#define R_CORE_REG11 0x50
#define R_CORE_REG12 0x54
#define R_CORE_REG13 0x58
#define R_CORE_REG14 0x5c
#define R_CORE_REG16 0x64
#define R_CORE_REG17 0x68
#define R_CORE_REG18 0x6c
#define R_CORE_REG19 0x70
#define R_CORE_REG20 0x74
#define R_CORE_REG21 0x78
#define R_CORE_REG22 0x7c
#define R_CORE_REG23 0x80
#define R_CORE_REG24 0x84
#define R_CORE_REG25 0x88
#define R_CORE_REG28 0x94
#define R_CORE_REG30 0x9c
#define R_CORE_REG31 0xa0
#define R_CORE_REG32 0xa4
#define R_CORE_REG33 0xa8
#define R_CORE_REG34 0xac
#define R_CORE_REG35 0xb0
#define R_CORE_REG36 0xb4
#define R_CORE_REG37 0xb8
#define R_CORE_REG38 0xbc

/* field: offset, pos, len */
#define F_CFG_ENC_CTRL_MBY_IDX ((struct bflb_h264_field){ 0x0, 0, 7 })
#define F_CFG_CORE_CLK_EN ((struct bflb_h264_field){ 0x0, 8, 1 })
#define F_CFG_MEM_CLK_EN ((struct bflb_h264_field){ 0x0, 12, 1 })
#define F_CFG_CTRL_MODE ((struct bflb_h264_field){ 0x0, 24, 2 })
#define F_CFG_FRAME_START ((struct bflb_h264_field){ 0x0, 28, 1 })
#define F_CFG_ENC_SEQ_EN ((struct bflb_h264_field){ 0x0, 29, 1 })
#define F_CFG_DUO_BS_EN ((struct bflb_h264_field){ 0x0, 15, 1 })
#define F_CFG_BS_STATUS_INIT ((struct bflb_h264_field){ 0x0, 20, 1 })
#define F_CFG_SRC_LINE_CLR ((struct bflb_h264_field){ 0x0, 22, 1 })
#define F_CFG_CREF_EN ((struct bflb_h264_field){ 0x0, 26, 1 })
#define F_CFG_FRAME_WIDTH ((struct bflb_h264_field){ 0x4, 0, 11 })
#define F_CFG_FRAME_HEIGHT ((struct bflb_h264_field){ 0x4, 16, 11 })
#define F_Y_LINE_PAD ((struct bflb_h264_field){ 0xc4, 24, 5 })
#define F_CFG_Y_SRC_BF_HEIGHT ((struct bflb_h264_field){ 0x20, 16, 15 })
#define F_CFG_C_SRC_BF_HEIGHT ((struct bflb_h264_field){ 0x20, 0, 15 })
#define F_CFG_PFCH_EN ((struct bflb_h264_field){ 0x228, 16, 1 })
#define F_CFG_NAL_MP_MODE ((struct bflb_h264_field){ 0x240, 1, 1 })
#define F_PFRAME ((struct bflb_h264_field){ 0x1c4, 0, 1 })
#define F_FRM_DONE_INT ((struct bflb_h264_field){ 0x100, 0, 1 })
#define F_SEQ_DONE_INT ((struct bflb_h264_field){ 0x100, 4, 1 })
#define F_BS_FULL_INT ((struct bflb_h264_field){ 0x100, 8, 1 })
#define F_ENC_EN ((struct bflb_h264_field){ 0x24, 0, 1 })
#define F_VUI_ASPECT_INFO ((struct bflb_h264_field){ 0x24, 12, 1 })
#define F_VUI_FIXED_F_RATE ((struct bflb_h264_field){ 0x24, 13, 1 })
#define F_VUI_TIMING_INFO ((struct bflb_h264_field){ 0x24, 14, 1 })
#define F_IDR_ENABLE ((struct bflb_h264_field){ 0x24, 15, 1 })
#define F_IMG_WIDTH ((struct bflb_h264_field){ 0x28, 0, 11 })
#define F_IMG_HEIGHT ((struct bflb_h264_field){ 0x2c, 0, 11 })
#define F_TARGET_I_QP ((struct bflb_h264_field){ 0x30, 0, 6 })
#define F_CQP_OFFSET ((struct bflb_h264_field){ 0x34, 0, 5 })
#define F_TARGET_P_QP ((struct bflb_h264_field){ 0x38, 0, 6 })
#define F_MB_LINES ((struct bflb_h264_field){ 0x3c, 0, 7 })
#define F_NUM_SLICES ((struct bflb_h264_field){ 0x40, 0, 4 })
#define F_NUM_PFRAMES ((struct bflb_h264_field){ 0x44, 0, 10 })
#define F_DIS_FILTER ((struct bflb_h264_field){ 0x48, 0, 1 })
#define F_ALPHA_OFF ((struct bflb_h264_field){ 0x4c, 0, 4 })
#define F_BETA_OFF ((struct bflb_h264_field){ 0x50, 0, 4 })
#define F_PROFILE_IDC ((struct bflb_h264_field){ 0x54, 0, 1 })
#define F_LEVEL_IDC ((struct bflb_h264_field){ 0x58, 0, 8 })
#define F_LUMA8X8_COST ((struct bflb_h264_field){ 0x5c, 0, 3 })
#define F_LUMA16X16_COST ((struct bflb_h264_field){ 0x5c, 3, 3 })
#define F_CHROMA8X8_COST ((struct bflb_h264_field){ 0x5c, 6, 3 })
#define F_FRAME0 ((struct bflb_h264_field){ 0x64, 0, 14 })
#define F_FRAME1 ((struct bflb_h264_field){ 0x68, 0, 14 })
#define F_EXT_DATA ((struct bflb_h264_field){ 0x6c, 0, 14 })
#define F_EXT_MEM_CONFIG0 ((struct bflb_h264_field){ 0x70, 0, 6 })
#define F_EXT_MEM_CONFIG1 ((struct bflb_h264_field){ 0x74, 0, 5 })
#define F_EXT_MEM_CONFIG2 ((struct bflb_h264_field){ 0x78, 0, 12 })
#define F_EXT_MEM_CONFIG3 ((struct bflb_h264_field){ 0x7c, 0, 10 })
#define F_NUM_IMB_BITS ((struct bflb_h264_field){ 0x80, 0, 12 })
#define F_NAL_ALIGN ((struct bflb_h264_field){ 0x80, 13, 1 })
#define F_CONS_IPRED ((struct bflb_h264_field){ 0x80, 14, 1 })
#define F_NUM_PMB_BITS ((struct bflb_h264_field){ 0x84, 0, 12 })
#define F_INTERLACE_MODE ((struct bflb_h264_field){ 0x88, 0, 1 })
#define F_PFRAME_MAX_QP ((struct bflb_h264_field){ 0x94, 8, 6 })
#define F_RESET_I_STATE ((struct bflb_h264_field){ 0x9c, 15, 1 })
#define F_IFRAME_MIN_QP ((struct bflb_h264_field){ 0xa0, 0, 6 })
#define F_IFRAME_MAX_QP ((struct bflb_h264_field){ 0xa0, 8, 6 })
#define F_VUI_TIME_SCALE_L ((struct bflb_h264_field){ 0xa4, 0, 16 })
#define F_VUI_TIME_SCALE_H ((struct bflb_h264_field){ 0xa8, 0, 16 })
#define F_VUI_NUM_U_TICK_L ((struct bflb_h264_field){ 0xac, 0, 16 })
#define F_VUI_NUM_U_TICK_H ((struct bflb_h264_field){ 0xb0, 0, 16 })
#define F_VUI_ASPECT_IDC ((struct bflb_h264_field){ 0xb4, 0, 8 })
#define F_VUI_ASPECT_WIDTH ((struct bflb_h264_field){ 0xb8, 0, 16 })
#define F_VUI_ASPECT_HEIGHT ((struct bflb_h264_field){ 0xbc, 0, 16 })

#endif
