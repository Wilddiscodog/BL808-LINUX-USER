# M1s DSP2 ISP 能力使用清单

> 日期：2026-12-16  
> 依据：板端 `/etc/m1s_isp.conf`、`apps/m1s_cam_stream/isp_loop.c`、`linux-5.10.4-808/drivers/misc/bflb_cam.c`  
> 相关：前端/TG 排障见 [ISP_RAW_ANALYSIS.md](ISP_RAW_ANALYSIS.md)

## 数据通路（当前）

```
OV2685 RAW10 1-lane 1600x1200
  → CSI → DVP_TSRC → DSP2 (TG/Bayer/AWB/DNR/YUVC + soft WDR enh)
  → Scaler A 1280x720 → OSD A → YUV Adjust A → NV12 → H.264 → RTSP
```

```mermaid
flowchart LR
  Sensor[OV2685 RAW10] --> CSI --> TSRC[DVP_TSRC] --> DSP2
  subgraph dsp2core [DSP2 core]
    TG --> Bayer --> Mid[AWB_gain / DNR / YUVC]
    Mid --> SoftWDR[WDR enhance only]
  end
  DSP2 --> Scaler --> OSD --> Adjust[YUV Adjust] --> NV12
```

### 当前 conf 快照（`/etc/m1s_isp.conf`）

| 项 | 值 |
|----|-----|
| brightness / contrast / saturation | 6 / 112 / 115 |
| ae_enable / ae_target | 1 / 112 |
| awb_enable | 1 |
| wdr_enable / wdr_strength | 1 / 55（实际仅 soft enhance） |
| bnr_enable | 0 |
| nr2d_enable / nr3d_enable | 1 / 1（3DNR 真 AXI） |
| ee_enable / cs_enable | 1 / 0 |
| blc / dpc / lsc / ccm / gamma | 全 0 |

---

## 一、正在使用（真开 / 闭环生效）

| 能力 | 实现方式 | 说明 |
|------|----------|------|
| CSI + DVP_TSRC 入路 | 驱动 `hw_start` | 1-lane RAW10 |
| DSP2 TG / FACT | 驱动 `cam_isp_hw_init` | 1600×1200，tot_w≈2060 |
| Bayer 模式 | FRONT_PATTERN BG | 含 reshape / PIX 10bit |
| Scaler A | DSP2_OUTPUT → 1280×720 | 固定缩放 |
| OSD_A 时间戳 | 驱动 OSD blend | 硬件叠加 |
| YUV Adjust A | `BFLB_CAM_IOC_SET_ISP` | brightness/contrast/sat |
| DSP2 YUVC | 与 Adjust 同步 | 亮度/对比/饱和 |
| AE 闭环 | 传感器 I2C exp/gain | `ae_enable=1`，NV12 统计驱动 |
| AWB 闭环 | DSP2 AWB 增益寄存器 | `awb_enable=1`，从寄存器 seed |
| 2DNR | `DNR_A` filt_2d | `nr2d_enable=1`，随 gain 调度 |
| 3DNR（真 AXI） | `AXI_CTRL_NR3D` + PSRAM 帧存 | `nr3d_enable=1`，1600×1200×2 @ `0x53200000`（与 OTA staging 互斥） |
| EE（锐化） | `BLEE_0` EE_EB | `ee_enable=1`，随 gain 开关 |
| Soft WDR / 后增强 | `WDR_ENH_1/2`（**不开 WDR_EN**） | conf `wdr_enable=1` 实际只开增强 |
| Digital / AWB gain 选择 | `AWB_SETTING` bit2/3 | 驱动 init 打开 |

### 3DNR AXI 状态（已验证）

- ioctl：`BFLB_CAM_IOC_NR3D`
- phys=`0x53200000`，size=`3840000`，burst=INCR64
- 控制基址：`AXI_CTRL_NR3D` @ `0x30012a00`
- `DNR_A` 中 `NR_HSIZE`=1600

---

## 二、配置开了但未用硬件真路径（替代/降级）

| 能力 | conf | 实际 |
|------|------|------|
| **硬件 WDR** | `wdr_enable=1` | **`WDR_EN=0`**；无 AXI hist/fb 会黑屏，现用 soft enhance |
| **BNR** | `bnr_enable=0`（曾试过=1） | 代码强制跳过；`BNR_EN` 会黑帧 |

---

## 三、有开关/代码但当前关闭（未使用）

来自 conf（全为 0）+ `isp_loop_apply_static_modules`：

| 能力 | conf | 原因 |
|------|------|------|
| BLC（黑电平钳位） | `blc_enable=0` | cal 仅占位 `blc=0`；主动清零 CLAMP |
| DPC（坏点） | `dpc_enable=0` | 无校准表；仅有弱占位实现 |
| LSC（镜头阴影） | `lsc_enable=0` | **无 mesh**；强开会黑屏；四角发黑主因 |
| CCM（色彩矩阵） | `ccm_enable=0` | 无真实矩阵；仅有 identity 占位 |
| Gamma | `gamma_enable=0` | 无标定曲线；仅有 mild 占位 |
| Chroma Suppress | `cs_enable=0` | 代码可开，conf 关 |
| BNR | `bnr_enable=0` | 不安全，跳过 |

`/etc/m1s_isp_cal.conf` 目前几乎空，不能支撑 LSC/CCM/Gamma 真开。

---

## 四、芯片有、本工程基本未接（硬件能力闲置）

对照上游 `bl_dsp2_cfg_init` / DSP2 模块，Linux 路径尚未系统使用：

- **真 WDR**：曲线表 + AXI hist/帧存 + `WDR_EN`
- **BNR** 全套阈值（上游也标 “not ready”，本板验证会黑）
- **LSC mesh** 加载与使能
- **DPC** 正式状态机 / 表
- **CCM / Gamma** 标定表加载（非 identity / mild）
- **AWB2 / AWB3 硬件统计**（现靠 NV12 软件色度）
- **AE 硬件统计（BLAE）**：现靠 NV12 mean/clip，未读 DSP2 AE hist
- **Digital gain** 独立闭环（仅打开 sel；增益走 sensor）
- **Day/Night / IR-cut 模式**
- **PatternGen 测试图**（调试有，产品路径不用）
- **多路 dump / HDMI out / 多 Scaler 通道**
- **YUV 全范围转换模式等细节**

---

## 五、效果现象 ↔ 模块状态

| 现象 | 相关模块状态 |
|------|----------------|
| 四角暗 | LSC **未开** |
| 灯管死白 | 真 WDR **未开**；仅 soft enhance + AE |
| 略品红 | AWB **已开**但未精细标定；CCM **未开** |
| 噪声 | 2DNR + 真 3DNR **已开** |
| 边缘尚可 | EE **已开** |

**已用核心闭环**：AE、AWB、2DNR、真 3DNR、EE、Soft-WDR、YUV 画质调节 + 驱动管线。

**未用且影响观感最大**：LSC、真 WDR、CCM/Gamma、BLC/DPC、BNR、CS。
