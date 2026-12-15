# M1s / BL808 时钟树与总线图

本文档基于 BL808 参考手册时钟架构，并结合本 SDK 实际配置（`boot_cpu0.c` / `mm_clk_config()`、`bl_psram_init()`、`linux_peri_init()`）整理。  
粗体路径表示 **当前工程默认运行配置**。

依据：官方 RM/DS 系统时钟图；源码 `bl808_e907_rtos/.../m1s_boot_d0/src/boot_cpu0.c`、`bl_psram.c`、`hal_clock.c`。

---

## 1. 本工程关键时钟一览

| 模块 | 本工程配置 | 配置入口 |
| :--- | :--- | :--- |
| 晶振 XTAL | **40 MHz** | 板级 / `GLB_XTAL_40M` |
| DCDC11 | **1.20 V**（上 C906 480M 前抬压） | `AON_DCDC_TOP_0` in `mm_clk_config()` |
| E907 (M0) 系统时钟 | 通常 **WiFi PLL 320 MHz** 路径（`hal_clock` 可选 240/320） | `GLB_Set_MCU_System_CLK` |
| C906 (D0) CPU | **CPUPLL 480 MHz**（经 `MUXPLL_400M` tap） | `cpuPllCfg_480M` + `bl_mm_cpu_clk_config` |
| MM BCLK1x | **MUXPLL 160 MHz** | `bl_mm_bclk_config(BCLK_MUXPLL_160M)` |
| MM XCLK | **XTAL 40 MHz** | `bl_mm_xclk_config(XCLK_XTAL)` |
| UART3 / I2C（MM） | 选自 **XCLK（XTAL）** | `bl_mm_uart/i2c_clk_config` |
| UHS PSRAM | **UHSPLL 2000 Mbps** 级 | `GLB_Config_UHS_PLL(..., uhsPllCfg_2000M)` |
| MIPI / DPI LCD | **MIPIPLL ~1500 MHz** → disp | `GLB_Config_MIPI_PLL(..., mipiPllCfg_1500M)` |
| SDH（Linux） | **WiFi PLL 96 MHz** | `GLB_Set_SDH_CLK(..., WIFIPLL_96M)` |

---

## 2. 系统时钟树（总览）

```mermaid
flowchart TB
  subgraph OSC["振荡源"]
    XTAL["XTAL 40 MHz<br/>本板"]
    RC32M["RC32M"]
    XTAL32K["XTAL32K / RC32K"]
  end

  subgraph PLLS["片上 PLL"]
    WIFIPLL["WiFi PLL<br/>480/320/240/192/160/96/80…"]
    CPUPLL["CPU PLL<br/>本工程 VCO=480M<br/>抽头 400/240/160/80…"]
    AUPLL["Audio PLL<br/>~442 MHz → audio/eth 分频"]
    MIPIPLL["MIPI PLL<br/>~1500 MHz → disp"]
    UHSPLL["UHS PLL<br/>本工程 2000M 级"]
  end

  XTAL --> WIFIPLL
  XTAL --> CPUPLL
  XTAL --> AUPLL
  XTAL --> MIPIPLL
  XTAL --> UHSPLL
  XTAL --> XCLK["xclk 选择<br/>XTAL / RC32M"]
  RC32M --> XCLK

  WIFIPLL --> WP320["wifipll_320M"]
  WIFIPLL --> WP240["wifipll_240M"]
  WIFIPLL --> WP160["wifipll_160M"]
  WIFIPLL --> WP96["wifipll_96M"]
  CPUPLL --> CP400["cpupll_400M tap<br/>=480M@本工程"]
  CPUPLL --> CP160["cpupll_160M"]
  MIPIPLL --> DISP["disp_pll<br/>27/54/74.25…"]
  UHSPLL --> UHSCLK["UHS PSRAM PHY"]
  AUPLL --> AUD["audio_pll / eth_ref"]

  subgraph MCU["MCU 域 · E907 M0"]
    MCU_ROOT["MCU root / HCLK<br/>常选 WiFiPLL 320M"]
    MCU_PB["pbclk / 外设总线"]
    WIFI_MAC["Wi‑Fi MAC / RF"]
  end

  subgraph MM["MM 域 · C906 D0"]
    MM_CPU["mm_cpu_clk<br/>CPUPLL→480M"]
    MM_B1["mm_bclk1x<br/>MUXPLL 160M"]
    MM_B2["mm_bclk2x"]
    MM_UART["UART3 / I2C ← XCLK"]
  end

  WP320 --> MCU_ROOT
  MCU_ROOT --> MCU_PB
  WIFIPLL --> WIFI_MAC
  CP400 --> MM_CPU
  WP160 --> MUX160["muxpll_160M"]
  CP160 --> MUX160
  MUX160 --> MM_B1
  MM_B1 --> MM_B2
  XCLK --> MM_UART
  WP96 --> SDH["SDH 96M"]
  DISP --> DPI["DPI / DSI LCD"]
  UHSCLK --> PSRAM["64MB UHS PSRAM"]
```

---

## 3. 本工程 MM（C906）时钟路径（细节）

对应 `mm_clk_config()` 调用顺序：

```mermaid
flowchart LR
  DCDC["AON DCDC11<br/>→ 1.20V"] --> CPUPLL_CFG["GLB_Config_CPU_PLL<br/>cpuPllCfg_480M"]
  XTAL40["XTAL 40M"] --> CPUPLL_CFG
  CPUPLL_CFG --> ROOT["cpu_root = PLL"]
  ROOT --> SEL["cpu_clk = MUXPLL_400M tap<br/>实际 480 MHz"]
  XTAL40 --> XCLK["mm_xclk = XTAL"]
  MUX160["bclk = MUXPLL_160M"] --> BCLK["mm_bclk1x ≈ 160 MHz"]
  XCLK --> UART["UART3 clk"]
  XCLK --> I2C["I2C clk"]
  SEL --> DSP_SYS["GLB_Set_DSP_System_CLK<br/>CPUPLL_400M"]
```

说明：寄存器位名仍写 `MUXPLL_400M`，但当 CPUPLL 配成 480M 时，该抽头频率为 **480 MHz**（工程注释已说明）。

---

## 4. 总线与地址域（Bus Matrix）

BL808 通过总线矩阵让 E907 / C906 / DMA 共享统一物理地址。双核均可 `ioremap` 或直接访问对方域外设（权限受 TZC 约束）。AXI 主设备、访存从设备和寄存器总线的完整名单见 [`docs/BL808/usage/bus.html`](BL808/usage/bus.html)。核间 ring 在 XRAM `0x40000000`，不在 OCRAM `0x22020000`。

```mermaid
flowchart TB
  subgraph MASTERS["总线主设备 Masters"]
    E907["E907 M0<br/>Wi‑Fi / RTOS"]
    C906["C906 D0<br/>Linux"]
    DMA0["DMA0 MCU"]
    DMA2D["DMA2D / ISP DMA"]
  end

  BM["总线矩阵 Bus Matrix"]

  subgraph SLAVES["从设备 / 地址域"]
    MCU_BUS["MCU 外设总线<br/>0x2000_0000<br/>GLB GPIO UART DMA<br/>SDH USB PDS HBN SF"]
    MM_BUS["MM 外设总线<br/>0x3000_0000<br/>UART3 IPC DPI CSI<br/>ISP H264 MJPEG<br/>PSRAM_UHS MM_GLB"]
    XRAM["XRAM 16KB<br/>0x4000_0000<br/>核间 ring"]
    OCRAM["OCRAM 64KB<br/>0x2202_0000<br/>ring 不在这里"]
    WRAM["WRAM<br/>0x2203_0000"]
    MMSRAM["MM SRAM 512KB<br/>0x3EF8_0000"]
    PSRAM["UHS PSRAM 64MB<br/>0x5000_0000"]
    FLASH["Flash XIP<br/>0x5800_0000"]
    PLIC["D0 PLIC<br/>0xE000_0000"]
  end

  E907 --> BM
  C906 --> BM
  DMA0 --> BM
  DMA2D --> BM
  BM --> MCU_BUS
  BM --> MM_BUS
  BM --> XRAM
  BM --> OCRAM
  BM --> WRAM
  BM --> MMSRAM
  BM --> PSRAM
  BM --> FLASH
  BM --> PLIC
```

### 4.1 双核协作相关总线路径

```mermaid
flowchart LR
  subgraph RF["无线"]
    WIFI["Wi‑Fi MAC/PHY"]
  end
  E907["E907"] -->|驱动/协议栈| WIFI
  E907 -->|以太网帧载荷| PSRAM["PSRAM 池<br/>0x53120000"]
  E907 -->|描述符/控制| XRAM["XRAM rings"]
  XRAM <-->|IPC IRQ| C906["C906 Linux<br/>bleth0"]
  C906 -->|读/写载荷| PSRAM
  C906 -->|DPI 帧缓冲| PSRAM
  C906 -->|SDH| SD["SDH ← WiFiPLL 96M"]
```

---

## 5. 时钟域 ↔ 典型外设对照

| 时钟 / 总线域 | 典型消费者（本 SDK） |
| :--- | :--- |
| MCU HCLK / pbclk | E907 内核、UART（调试）、DMA0、SF_CTRL Flash、GPIO |
| WiFi PLL 分频 | Wi‑Fi 子系统、SDH 96M、部分 muxpll_160/80 |
| MM CPUCLK 480M | C906 Linux、OpenSBI |
| MM BCLK 160M | MM 外设总线、部分多媒体模块 |
| MM XCLK 40M | UART3 控制台、I2C（GT911 等） |
| MIPIPLL / disp | DPI RGB LCD |
| UHSPLL | 64MB PSRAM 控制器与 PHY |
| XRAM + IPC | `xram_net` / `blwnet`（IRQ `blwnet`） |

---

## 6. 相关源码与寄存器

| 主题 | 位置 |
| :--- | :--- |
| C906 时钟 / MIPI / SDH | `bl808_e907_rtos/.../m1s_boot_d0/src/boot_cpu0.c` |
| UHS PSRAM PLL | `bl808_e907_rtos/.../bl_psram.c` → `uhsPllCfg_2000M` |
| MCU 根时钟切换 | `.../hal_clock.c` → `GLB_Set_MCU_System_CLK` |
| MM 时钟寄存器 | `docs/BL808/registers/mm_glb.html` |
| 全局 / 核压 | `docs/BL808/registers/glb.html`、`aon.html` |
| 中断汇聚与总线访问 | `docs/D0_M0_interrupt_architecture.md` |
| 官方时钟总图 | `docs/BL808/rm/` → ResetAndClock / 参考手册 |

---

## 7. 变更注意

1. **升 C906 到 480M 必须先抬 DCDC11 到 1.20V**，否则不稳定。  
2. **MIPIPLL** 需在拉起 DPI 前配置；本工程在 `linux_peri_init()` 中保证。  
3. **UHS PSRAM** 与 Linux 主存、OTA 暂存、E907 `ram_psram`、XRAM-net 载荷池共用 `0x50000000` 空间，改 PLL/时序时勿破坏布局（见 `MEMORY_AND_FLASH_LAYOUT.md`）。  
4. 图中未展开的 Audio PLL / EMAC eth_ref 在本 Linux 镜像默认路径中优先级较低，按需查阅 RM。
