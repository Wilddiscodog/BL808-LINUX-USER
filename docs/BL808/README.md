# BL808 外设与寄存器 HTML 文档

路径：`docs/BL808/`

## 打开方式

用浏览器打开：

- `docs/BL808/index.html` — 总览入口
- `usage/m1s_peripherals.html` — 本 SDK / M1s 外设使用情况
- `usage/video.html` — MIPI CSI、H.264、MJPEG 用法
- `usage/bus.html` — AXI 主设备、访存从设备、核间 XRAM
- `usage/can.html` — PeliCAN / ISO11898 用法
- `usage/emac.html` — EMAC / eth0（OCRAM 环、测速）
- `registers/index.html` — 完整寄存器位域表（69 模块）
- `rm/index.html` — 官方《BL808 参考手册》HTML（符号链接）

工程级 Markdown（与 HTML 并列）：

- [`docs/CLOCK_AND_BUS.md`](../CLOCK_AND_BUS.md) — 时钟树与总线矩阵
- [`docs/MEMORY_AND_FLASH_LAYOUT.md`](../MEMORY_AND_FLASH_LAYOUT.md) — Flash / PSRAM 布局
- [`docs/EMAC_LINUX.md`](../EMAC_LINUX.md) — Linux eth0 EMAC
- [`docs/boot_flow_and_flash_layout.md`](../boot_flow_and_flash_layout.md) — 启动与双核协作

## 重新生成寄存器页

```bash
python3 docs/BL808/tools/gen_reg_docs.py
```

数据源：`bl808_e907_rtos/.../bl808_bsp_driver/regs/*_reg.h`
