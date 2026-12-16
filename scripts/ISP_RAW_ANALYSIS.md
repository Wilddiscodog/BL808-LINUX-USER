# BL808 RAW10 + DSP2 ISP — 硬件梳理与故障判定

> 当前闭环/模块开闭清单见 **[ISP_CAPABILITY.md](ISP_CAPABILITY.md)**（AE/AWB/NR/3DNR/WDR/LSC 等）。

## 结论（2026-12-16 实测）

| 判定项 | 结果 |
|--------|------|
| 摄像头初始化是否失败？ | **否（基础 OK）**。Chip ID `0x2685`，`0x4300=RAW(0x00)`，开流后 CAM `validY/U≥1`，OSD 时间戳可读，H.264/RTSP 正常。 |
| ISP 是否有问题？ | **是（主因）**。Sensor color bar（`0x5080=0x80`）仍呈彩虹横纹 + 下半灰/白，说明 demosaic/TG 未把 Bayer 解成正确图像；不是“没帧/暗场”。 |
| 旁证 | 历史 YUV422 + `isp_mode=0` 可出真实场景 → CSI / Scaler / YUV420 / CAM / H.264 / RTSP 后端 OK。 |

**根因归类：ISP 前端（TG / PIX 对齐 / Bayer 输入），不是 sensor 掉线。**

### 已排除 / 已验证

1. **音频**：`m1s_cam_stream` 已去掉 MIC/PCMU/RTSP 音频，仅 H.264。
2. **`tot_w = DSP2_Calc_Total_Width(fps=15) ≈ 4168`**：板上实测 **CAM valid=0（丢帧）**。不可用。
3. **可用 `tot_w` 区间**：约 **1300–4000** 有帧；推荐 Bouffalo 注释公式  
   `tot_w = (HTS * DSP2_clk / pix_clk + 48) & ~1`（HTS=1700，clk=80M，pix≈66M → **2108**），或直接 **1700**。
4. **1280×720 自制 crop RAW 表**：不可靠。已改为主线 **1600×1200 SBGGR10**（保留本板 2-lane + 已验证 PLL/`0x4837`）。
5. **`pattern_mode[31:16]=ACT_HSIZE`**：必须写成 active width（1600），否则 demosaic 行宽为 0。
6. **PIX 多种 shift/mask**（L6/FFC、L0/3FF、右移等）：均仍彩虹 → 不止单一 shift 位问题，或 CSI→DSP2 数据本身未按 Bayer 行对齐进 ISP。

### 当前寄存器快照（1600×1200 + tot_w=2108，有帧）

| 项 | 值 |
|----|-----|
| TG tot | `0x050E083C` → 2108 × 1294 |
| ACT | 1600 × 1200 |
| BAYER | `0x06400700`（ACT_HSIZE=1600 + BG inv） |
| PIX | `0x80060FFC` |
| Scaler I | 1600 × 1200，SEL=DSP2_OUTPUT |
| Sensor FMT | `0x4300=0x00` |

## 硬件数据通路

```
OV2685 MIPI CSI-2 RAW10 (2-lane) 1600x1200 SBGGR10
    → CSI0 (unpack)
    → DVP_TSRC0
    → DSP2 ISP (Bayer demosaic + AWB/YUVC …)
    → Scaler A (input = DSP2_OUTPUT) 1600x1200 → 1280x720
    → OSD A → YUV Adjust A → YUV420_0
    → CAM0(Y) + CAM1(UV)  → NV12 mmap → H.264 → RTSP /cam
```

旁路（`isp_mode=0`）：Scaler=`DSP2_INPUT`，给传感器 YUV 用。

### 关键基址

| 模块 | 基址 | 要点 |
|------|------|------|
| DSP2_MISC | `0x30010000` | `PIX_DATA_CTRL@+0x4`；Scaler/OSD/CAM mux |
| DSP2 | `0x30011000` | TG `@+0x08..0x1C`；Bayer `@+0x110`（含 ACT_HSIZE） |
| CSI0 | `0x3001a000` | 2-lane、unpack、sync short pkt |
| DVP_TSRC0 | `0x30012800` | FIFO threshold（建议按 `(80M-66M)*W/80M+10`） |
| CAM0/1 | `0x30012000/100` | NV12 DMA；`STATUS@+0x0c` 的 `[21:16]=valid` |

## 隔离实验含义

1. YUV + `isp_mode=0` → 正常画面 → 后端 OK。  
2. RAW + `isp_mode=1` → **有帧但花屏**（含 color bar）→ 问题在 ISP 解 Bayer，不是 sensor 无输出。  
3. `tot_w=4168` → **无帧** → TG 过大直接饿死 pipeline。

## 代码修改点

- `apps/m1s_cam_stream`：去音频；RAW 改为 1600×1200；ENABLE 后 poke TG/`ACT_HSIZE`/PIX（tot_w≈2108）。  
- `bflb_cam.c`：同公式 tot_w；Bayer 写 ACT_HSIZE；DVP FIFO 按 pix_clk 估算（**需重编内核并烧录才持久**）。  
- 板上内核若仍是旧版，靠 userspace poke 即可验证。

## 下一步（仍未出真彩）

1. 对照 Bouffalo 完整 `img_proc`：补 BLC clamp、确认 CSI unpack 后位域与 `Bayer_Shift` 文档一致。  
2. 用主线 1-lane + 官方 PLL 对比（本板 YUV 已证明 2-lane 可用，优先级较低）。  
3. 抓 NV12 前几行做软件 demosaic，判断 CSI 数据是否已是合理 Bayer。  
4. 内核烧录含 TG/ACT_HSIZE/FIFO 修复的 `bflb_cam.ko`。
