# BL808 Linux SDK 启动流程、双核协作与 Flash/PSRAM 布局

本文档基于当前工程实际源码（`bl808_e907_rtos/app/main.c`、`bl808_e907_rtos/components/sipeed/e907/m1s_boot_d0/src/boot_cpu0.c`、`bl_mcu_sdk_bl808/examples/low_load/main.c`、`out/partition_cfg_16M_ota.toml`、`bl808_dts/hw808c.dts`）整理，说明系统上电后的完整启动过程、E907 (M0) 与 C906 (D0) 的协作方式，以及 Flash、PSRAM、PMP 的内存布局。

时钟树与总线矩阵见 [`CLOCK_AND_BUS.md`](CLOCK_AND_BUS.md)。

---

## 一、整体启动流程与双核协作

当前架构中 **E907 (M0) 固件常驻运行，不再存在早期的 `low_load_bl808_m0` 与 `m0load` 热替换**：
1. 上电后由 `Boot2` 从 `FW` 活跃槽（Slot 0 `0x010000` 或 Slot 1 `0x0D8000`）直接启动 E907 RTOS 固件 `out/e907_rtos_m0.bin`；
2. E907 初始化时钟、PSRAM、Wi-Fi、lwIP、XRAM 通道及参数区 (`para`)，并自动将 `D0FW` 搬运至 PSRAM `0x53000000` 拉起 C906 (D0)；
3. C906 依次运行 `low_load_bl808_d0` -> OpenSBI -> Linux 5.10.4 -> `m1s_launcher`。

```mermaid
sequenceDiagram
    participant ROM as BootROM / Boot2
    participant M0 as M0 核 (E907 RTOS)
    participant D0 as D0 核 (C906 Linux)

    ROM->>M0: 从 FW 活跃槽 (Slot 0: 0x010000 / Slot 1: 0x110000)<br/>启动 e907_rtos_m0.bin

    Note over M0: 1. 初始化系统时钟 / UHS PSRAM (64MB) / Flash<br/>2. 读取 para 参数区 (0xFF0000 A/B 槽)，检查 OTA 状态<br/>   (若上次刷写中断则留在 Rescue HTTP 恢复模式)<br/>3. 初始化 Wi-Fi / lwIP / XRAM (0x40000000)

    M0->>D0: 4. 从 D0FW (0x210000) 拷贝 low_load_bl808_d0.bin<br/>至 PSRAM 0x53000000，清 D-Cache 后释放 C906 复位

    Note over D0: 5. low_load_bl808_d0 根据当前 XIP 偏移计算 media (0x230000):<br/>• Image.lz4 -> 0x50000000 (Linux 内核)<br/>• hw.dtb.5M -> 0x51ff8000 (设备树)<br/>• fw_jump.bin -> 0x53e00000 (OpenSBI)<br/>• ramdisk.lz4 -> 0x52000000 (根文件系统)<br/>6. 配置 8 项 PMP 内存保护，跳转 OpenSBI (0x53e00000)

    Note over D0: 7. OpenSBI v0.6 初始化 M-Mode 环境<br/>跳转到 0x50000000 启动 Linux 5.10.4 (S-Mode)

    Note over D0: 8. Linux 挂载 rootfs，加载 pinctrl / m0ic / DPI LCD / GT911 / SDHCI<br/>执行 /etc/init.d/rcS: insmod xram_net.ko -> udhcpc -> 启动 m1s_launcher

    D0<-->M0: 9. 正常运行: XRAM (0x40000000) + IPC 中断 (IRQ 3)<br/>收发 Wi-Fi 控制命令、以太网帧及 OTA 状态
```

### 双核职责对比

| 阶段 | M0 (E907, RV32) | D0 (C906, RV64) |
|---|---|---|
| **上电引导** | 运行 `e907_rtos_m0.bin`：初始化时钟/PSRAM/Wi-Fi/XRAM，检查 `para` OTA 状态，搬运 `D0FW` 到 `0x53000000` 并启动 D0 | 运行 `low_load_bl808_d0.bin`：从 `media` (`0x230000`) 解压内核/DTB/OpenSBI/rootfs 到 PSRAM，配置 PMP 后跳转 OpenSBI |
| **正常运行态** | 专职运行 **Wi-Fi 射频/协议栈 + `xram_net` 转发 + 参数存储** | 运行 Linux 5.10.4、DPI 显示、GT911 触摸、SD 卡与 `m1s_launcher` LVGL 桌面 |
| **无线 OTA 模式** | 断开 Linux 网卡转发，接管 lwIP STA 并开启 `:8080` HTTP 升级网页，直收镜像至 PSRAM `0x53200000` 并刷写 Flash（支持 C906 镜像与 E907 A/B 槽自升级） | 保持 XRAM 控制通道轮询 E907 升级进度并在屏幕显示；刷写开始时由 E907 暂停 C906，刷完后整机重启 |

---

## 二、16 MB Flash 分区布局 (`out/partition_cfg_16M_ota.toml`)

### 1. 整片 Flash 宏观布局

| 分区名 | Flash 物理偏移 | 大小 | 烧录文件 | 说明 |
|---|---|---|---|---|
| `Boot2` | `0x000000` ~ `0x00DFFF` | 56 KB | Boot2 | 二级引导程序 |
| `PT0` / `PT1` | `0x00E000` ~ `0x00FFFF` | 8 KB | 分区表 | 主/备分区表（各 4 KB） |
| `FW` (Slot 0) | `0x010000` ~ `0x10FFFF` | 1 MB | `out/e907_rtos_m0.bin` | E907 RTOS 固件 A 槽 |
| `FW` (Slot 1) | `0x110000` ~ `0x20FFFF` | 1 MB | `out/e907_rtos_m0.bin` | E907 RTOS 固件 B 槽（A/B 双槽自升级） |
| `D0FW` | `0x210000` ~ `0x22FFFF` | 128 KB | `out/low_load_bl808_d0.bin` | C906 引导程序 |
| `media` | `0x230000` ~ `0xFDFFFF` | ≈13.56 MB (`0xDB0000`) | `out/whole_img_d0.bin` | Linux 打包镜像，C906 OTA 目标区 |
| `factory` | `0xFE0000` ~ `0xFEFFFF` | 64 KB | 出厂校准数据 | OTA 禁止擦写 |
| `para` | `0xFF0000` ~ `0xFFFFFF` | 64 KB | 系统参数 | Wi-Fi 配置与 OTA 状态机（A/B 双扇区），OTA 禁止擦写 |

### 2. `whole_img_d0.bin` 内部布局（烧录基址 `0x230000`）

| 镜像内偏移 | Flash 物理地址 | 预留槽位 | 实际内容 |
|---|---|---|---|
| `0x000000` | `0x230000` | 64 KB | `pre_build_bin/spl_bl808_d0.bin`（历史保留头） |
| `0x010000` | `0x240000` | 64 KB | `hw.dtb.5M`（设备树 DTB） |
| `0x020000` | `0x250000` | 64 KB | `fw_jump.bin`（OpenSBI v0.6） |
| `0x02FFF8` | `0x25FFF8` | 8 B | 内核压缩标记 + 4 字节小端长度头 |
| `0x030000` | `0x260000` | 4.8 MB | `Image.lz4`（LZ4 压缩的 Linux 5.10.4 内核） |
| `0x4FFFF8` | `0x72FFF8` | 8 B | rootfs 压缩标记 + 4 字节小端长度头 |
| `0x500000` | `0x730000` | 剩余空间 | `ramdisk.lz4`（LZ4 压缩的 ext2 rootfs） |

> 注：`low_load_bl808_d0` 通过 `SF_Ctrl_Get_Flash_Image_Offset()` 动态计算 `media` (`0x230000`) 对应的 XIP 地址，因此无论 E907 从 `FW` Slot 0 还是 Slot 1 启动，C906 都能正确加载 Linux。

---

## 三、运行时 64 MB PSRAM 内存布局（`0x50000000 ~ 0x53FFFFFF`）

| PSRAM 地址区间 | 大小 | 用途 |
|---|---|---|
| `0x50000000` ~ `0x530FFFFF` | 49 MB | Linux 主内存（DTS `memory@0`；启动期 `0x53000000~0x5301FFFF` 暂作 `low_load_bl808_d0` 运行区，启动后归还 Linux） |
| `0x53100000` ~ `0x531FFFFF` | 1 MB | 保留隔离带 |
| `0x53100000` ~ `0x5311FFFF` | 128 KB | **OpenSBI**（`FW_TEXT_START`） |
| `0x53120000` ~ `0x531FFFFF` | 896 KB | **XRAM-net 以太网载荷池**（见 `bl_net_psram.h`） |
| `0x53200000` ~ `0x53DFFFFF` | 12 MB | **OTA 镜像暂存区**（`M1S_OTA_PSRAM_BASE`，E907 直收 HTTP 写入） |
| `0x53E00000` ~ `0x53FFFFFF` | 2 MB | **OpenSBI (`0x53E00000`) + E907 `ram_psram`**（Linux 严禁访问） |

---

## 四、C906 PMP 权限窗口（`low_load/main.c`）

D0 跳转 OpenSBI 前配置的 8 条 PMP 决定了 Linux（S-Mode）可访问的物理地址范围：

| 条目 | 起始地址 | 大小 | 权限 | 用途 |
|---|---|---|---|---|
| `[0]` | `0x20000000` | 1 MB | RW | MCU 域外设（GLB、GPIO、PDS、`m0ic`、SDHCI、IPC0 等） |
| `[1]` | `0x30000000` | 1 MB | RW | MM 域外设（UART3、DPI 显示、IPC2 等） |
| `[2]` | `0x22020000` | 16 KB | RW | OCRAM 窗口。源码注释仍写 XRAM，当前 ring 不在这里 |
| `[3]` | `0x40000000` | 16 KB | RWX | **XRAM 核间共享内存**（`xram_net.ko` / `XRAM_RING_ADDRESS`） |
| `[4]` | `0x50000000` | 64 MB | RWX | **64 MB PSRAM** |
| `[5]` | `0x58000000` | 64 MB | RW | Flash XIP 映射区 |
| `[6]` | `0xE0000000` | 128 MB | RW | PLIC / CLINT 中断控制器 |
| `[7]` | `0xFFFFFFFFFF` (TOR) | 兜底 | 无权限 | 拦截其余所有未授权物理地址访问 |

---

## 五、相关构建与配置文件索引

| 作用 | 文件路径 |
|---|---|
| 一键编译脚本 | `build.sh` |
| 16 MB Flash 分区表 | `out/partition_cfg_16M_ota.toml` |
| E907 RTOS 应用与 OTA | `bl808_e907_rtos/app/` |
| E907 拉起 C906 引导代码 | `bl808_e907_rtos/components/sipeed/e907/m1s_boot_d0/src/boot_cpu0.c` |
| C906 引导源码 (`D0FW`) | `bl_mcu_sdk_bl808/examples/low_load/main.c` |
| OpenSBI 链接地址配置 | `opensbi-0.6-808/platform/thead/c910/config.mk` |
| 设备树（内存/外设/中断） | `bl808_dts/hw808c.dts` |
| 镜像合并脚本 | `out/merge_7_5Mbin.py` |
| 开机自启脚本 | `pre_build_bin/rootfs/etc/init.d/rcS` |
| LVGL 多模块桌面与升级工具 | `apps/m1s_launcher/` |
