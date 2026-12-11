# M1s BL808 Flash / SRAM / PSRAM 内存与存储布局

本文档整理当前 `M1s_BL808_Linux_SDK-sdcard` 工程的 **16 MB SPI Flash**、**片内 SRAM** 与 **64 MB UHS PSRAM** 地址空间划分，所有地址均与当前工程代码及配置文件一致。

---

## 一、16 MB SPI Flash 分区布局 (`0x000000 ~ 0xFFFFFF`)

配置来源：`out/partition_cfg_16M_ota.toml`、`bl808_e907_rtos/app/m1s_para.h`、`bl808_e907_rtos/app/m1s_ota.h`

| 分区名 | 起始地址 | 结束地址 | 大小 | Header | 用途与说明 |
| :--- | :--- | :--- | :--- | :---: | :--- |
| `Boot2` | `0x000000` | `0x00DFFF` | 56 KB | 1 | 二级引导程序 |
| `PT0` | `0x00E000` | `0x00EFFF` | 4 KB | - | 主分区表 |
| `PT1` | `0x00F000` | `0x00FFFF` | 4 KB | - | 备份分区表 |
| `FW` (Slot 0) | `0x010000` | `0x0D7FFF` | 800 KB (`0xC8000`) | 1 | E907 (M0) RTOS 固件 A 槽 `out/e907_rtos_m0.bin`（当前约 457 KB，含 Wi-Fi / lwIP / xram_net / 直收 OTA / Rescue） |
| `FW` (Slot 1) | `0x0D8000` | `0x19FFFF` | 800 KB (`0xC8000`) | 1 | E907 (M0) RTOS 固件 B 槽（A/B 双槽自升级用，支持升级与降级） |
| `D0FW` | `0x1A0000` | `0x1BFFFF` | 128 KB (`0x20000`) | 1 | C906 (D0) 引导程序 `out/low_load_bl808_d0.bin`（启动时由 E907 搬运至 PSRAM `0x53000000` 运行，与 XIP 偏移解耦） |
| `media` | `0x1C0000` | `0xFDFFFF` | 14,464 KB (14.125 MB) | 0 | Linux 整合镜像 `out/whole_img_d0.bin`（OpenSBI + DTB + Kernel + initramfs，当前约 10.12 MB）；同时为 **C906 OTA 刷写目标区** |
| `factory` | `0xFE0000` | `0xFEFFFF` | 64 KB | 0 | 射频校准/出厂数据（**OTA 禁止擦写**） |
| `para` | `0xFF0000` | `0xFFFFFF` | 64 KB | 0 | 系统参数区（**OTA 禁止擦写**），采用双 4 KB 扇区 A/B 乒乓写入防止掉电损坏 |

### `para` 分区内部结构 (`0xFF0000 ~ 0xFFFFFF`)
- **Slot A**：`0xFF0000 ~ 0xFF0FFF`（4 KB）
- **Slot B**：`0xFF1000 ~ 0xFF1FFF`（4 KB）
- **保存内容**（`m1s_para_t`，Magic `"M1SP"` + 递增 `seq` + CRC32 校验）：
  - Wi-Fi SSID / 密码 / 自动重连标志
  - OTA 状态机（`IDLE` / `PENDING` / `WRITING` / `FAIL_RESCUE`）、镜像长度、CRC32 与目标地址

---

## 二、片内 SRAM 布局 (`0x22020000 ~ 0x22057FFF`)

配置来源：`bl808_e907_rtos/components/platform/soc/bl808/startup_bl808/evb/ld/bl808_flash.ld`、`linux-5.10.4-808/drivers/net/xram_net/bl_xram_eth.h`

| 区域名 | 起始地址 | 结束地址 | 大小 | 使用核心 | 用途与说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `xram_memory` | `0x22020000` | `0x22023FFF` | 16 KB | E907 + C906 | **双核共享内存（XRAM）**，`xram_net` 核间网络与控制通道（RX Ring `@+0x0348` 4088 B、TX Ring `@+0x1348` 4088 B 及读写指针） |
| `ram_memory` | `0x22024000` | `0x2202FFFF` | 48 KB | E907 (M0) | E907 系统 RAM（`.data`、`.bss`、任务栈与堆） |
| `ram_wifi` | `0x22030000` | `0x22047FFF` | 96 KB | E907 (M0) | Wi-Fi MAC / PHY 专用 RAM |
| `Boot2 Info` | `0x22057C00` | `0x22057FFF` | 1 KB | Boot2 -> M0 | `BOOT2_PT_ADDR` (`0x22057C00`)、`BOOT2_FLASHCFG_ADDR` (`0x22057C18`) |

### MM 域（C906 / 多媒体域）片内 SRAM (`0x3EF80000 ~ 0x3F007FFF`)

配置来源：`bl808.h`、`bl_mcu_sdk_bl808/examples/low_load/bl808_flash_d0.ld`、`bl808_e907_rtos/components/sipeed/e907/m1s_boot_d0/src/l2_sram.c`

| 区域名 | 起始地址 | 结束地址 | 大小 | 使用核心 / 阶段 | 用途与说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `MM SRAM (DRAM)` | `0x3EF80000` | `0x3EFFFFFF` | 512 KB | C906 引导阶段 | 其中前 32 KB (`0x3EF80000 ~ 0x3EF87FFF`) 被 `low_load_bl808_d0` 用作启动期 `.data/.bss/stack`；Linux 启动后未纳入 `memory@0`，当前空闲未分配 |
| `MM VRAM` | `0x3F000000` | `0x3F007FFF` | 32 KB | 多媒体 / 保留 | 硬件为多媒体/ISP/视频模块专用 VRAM（也可作 D0 DTCM），当前 Linux 工程未使用，处于空闲状态 |

---

## 三、64 MB UHS PSRAM 布局 (`0x50000000 ~ 0x53FFFFFF`)

配置来源：`bl808_dts/hw808c.dts`、`bl808_e907_rtos/app/m1s_para.h`、`bl808_flash.ld`

```text
0x50000000 +--------------------------------------------------+
           |                                                  |
           |   Linux 主内存 (49 MB, 0x03100000)                |
           |   - Linux Kernel / initramfs rootfs              |
           |   - 用户态应用 (m1s_launcher 等)                  |
           |   - DPI Framebuffer DMA 显存 (800x480x2 ≈ 750KB) |
           |                                                  |
0x53100000 +--------------------------------------------------+
           |   保留隔离间隙 (1 MB, 0x00100000)                 |
0x53200000 +--------------------------------------------------+
           |                                                  |
           |   OTA 镜像暂存区 (12 MB, 0x00C00000)              |
           |   - E907 直收 HTTP 服务器写入新镜像               |
           |   - C906 镜像校验 CRC32 后刷写至 Flash 0x1C0000   |
           |   - E907 镜像刷写至非活跃 FW 槽 (0x010000/0x0D8000)|
           |                                                  |
0x53E00000 +--------------------------------------------------+
           |   E907 ram_psram + OpenSBI (2 MB, 0x00200000)    |
           |   - E907 lwIP / Wi-Fi / FreeRTOS 代码与数据       |
           |   - Linux 严禁访问                                |
0x54000000 +--------------------------------------------------+
```

| 区域 | 起始地址 | 结束地址 | 大小 | 使用核心 | 说明 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| Linux Main RAM | `0x50000000` | `0x530FFFFF` | 49 MB | C906 (D0) | 设备树 `memory@0` 声明的可用内存（其中 `0x53000000 ~ 0x5301FFFF` 在 Linux 启动前暂作 `low_load_bl808_d0` 运行区） |
| Guard Gap | `0x53100000` | `0x531FFFFF` | 1 MB | 保留 | Linux 与 OTA 缓冲区之间的安全隔离带 |
| OTA Staging | `0x53200000` | `0x53DFFFFF` | 12 MB | E907 写 / 读 | `M1S_OTA_PSRAM_BASE`，最大支持 12 MB 的 `whole_img_d0.bin` 或 800 KB 的 `e907_rtos_m0.bin` |
| E907 + OpenSBI | `0x53E00000` | `0x53FFFFFF` | 2 MB | E907 (M0) / OpenSBI | `bl808_flash.ld` 中的 `ram_psram`，存放 Wi-Fi / lwIP / FreeRTOS 运行段 |

---

## 四、关键安全边界与注意事项

1. **OTA 刷写上限**：`media` 分区为 14.125 MB，但 PSRAM OTA 暂存区为 **12 MB**，因此 `out/whole_img_d0.bin` 体积须控制在 **12 MB 以内**（当前约 10.12 MB，余量约 1.88 MB）；E907 固件须控制在 **800 KB 以内**（当前约 457 KB）。
2. **保护区隔离**：C906 OTA 逻辑硬性限制写入范围为 `0x1C0000 ~ 0xFE0000`；E907 A/B 自升级仅写入非活跃 `FW` 槽（`0x010000` 或 `0x0D8000`）并在校验通过后切换分区表，绝不触碰 `Boot2`、`D0FW`、`factory` 和 `para`。
3. **双核内存边界**：Linux 设备树 `memory@0` 止于 `0x53100000`，确保不会覆盖 `0x53200000` 的 OTA 暂存区和 `0x53E00000` 的 E907 运行区。
