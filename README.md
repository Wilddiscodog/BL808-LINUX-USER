# M1s BL808 Linux SDK

Sipeed M1s Dock（BL808）双核 Linux SDK：E907 (M0) 跑 Wi‑Fi / RTOS，C906 (D0) 跑 Linux 5.10.4。

```text
.
├── bl808_dts/            # 设备树源码与编译产物
├── bl808_e907_rtos/      # E907 Wi‑Fi + XRAM-net + OTA 固件
├── bl_mcu_sdk_bl808/     # D0 low_load 引导
├── linux-5.10.4-808/     # Linux 内核（含 xram_net / 显示 / 摄像头等）
├── opensbi-0.6-808/      # OpenSBI
├── pre_build_bin/        # rootfs、预置二进制
├── scripts/              # 网速测试等辅助脚本
├── docs/                 # 工程文档（布局 / 启动 / 外设 HTML）
├── out/                  # 编译输出
├── toolchain/            # 工具链（需自行下载）
├── build.sh
└── README.md
```

## 环境

Ubuntu 20.04+：

```bash
sudo apt install flex bison libncurses-dev device-tree-compiler lz4
```

工具链：

```bash
mkdir -p toolchain/cmake toolchain/elf_newlib_toolchain toolchain/linux_toolchain
curl https://cmake.org/files/v3.19/cmake-3.19.3-Linux-x86_64.tar.gz | tar xz -C toolchain/cmake/ --strip-components=1
curl https://occ-oss-prod.oss-cn-hangzhou.aliyuncs.com/resource//1663142243961/Xuantie-900-gcc-elf-newlib-x86_64-V2.6.1-20220906.tar.gz | tar xz -C toolchain/elf_newlib_toolchain/ --strip-components=1
curl https://occ-oss-prod.oss-cn-hangzhou.aliyuncs.com/resource//1663142514282/Xuantie-900-gcc-linux-5.10.4-glibc-x86_64-V2.6.1-20220906.tar.gz | tar xz -C toolchain/linux_toolchain/ --strip-components=1
```

## 编译

```bash
./build.sh --help
./build.sh opensbi
./build.sh kernel_config
./build.sh kernel
./build.sh dtb
./build.sh low_load
./build.sh whole_bin
# 或一次性：
./build.sh all
```

E907 RTOS（Wi‑Fi / XRAM-net）在 `bl808_e907_rtos` 内单独编译，产物一般为 `out/e907_rtos_m0.bin`。

主要输出（`out/`）：

| 文件 | 用途 |
|------|------|
| `e907_rtos_m0.bin` | M0 Group0：E907 固件 |
| `low_load_bl808_d0.bin` | 写入 Flash `D0FW`，由 E907 拉起 C906 |
| `whole_img_d0.bin` | Linux 整合镜像（内核 / DTB / OpenSBI / rootfs） |
| `fw_jump.bin` / `Image.lz4` / `hw.dtb.5M` | 打包用中间件 |

## 烧录

1. 下载 [DevCube](http://dev.bouffalolab.com/download)，USB 连接板子并进入下载模式（BOOT + RESET）。
2. **MCU 页**，波特率 `2000000`：
   - M0 Group0 @ `0x58000000` → `out/e907_rtos_m0.bin`
   - D0 Group1 @ `0x58000000` → `out/low_load_bl808_d0.bin`（若分区里已有可用 D0FW，可只更 M0 / media）
3. **IOT 页**，Single Download，地址 `0x230000` → `out/whole_img_d0.bin`（media 区；体积须 **&lt; 12 MB**，受 PSRAM OTA 暂存限制）。

复位后：E907 日志 IO14(TX)/IO15(RX)；C906 控制台以当前引脚配置为准（本工程常用 UART3：GPIO40/41）。

## 运行与连网

### Wi‑Fi（bleth0）

开机后 `xram_net.ko` 注册 `bleth0`（STA）/ `bleth1`（AP）：

```sh
blctl wifi_scan
blctl wifi_scan_results
blctl connect_ap <SSID> [PASSWORD]
udhcpc -i bleth0
```

核间网络：**XRAM 传描述符 + PSRAM 传以太网载荷**（池 `0x53120000`，896 KB，magic `NPS3`）。详见 `docs/MEMORY_AND_FLASH_LAYOUT.md`。

### 有线 EMAC（eth0）

OpenCores EMAC + RMII，驱动 `bflb_emac.c`，环缓冲在 OCRAM `0x22024000`（48 KB）。与 `bleth0` 独立。布线良好时 TCP 约 **35↓ / 25↑ Mbps**，UDP 下行约 **53 Mbps**。详见 [`docs/EMAC_LINUX.md`](docs/EMAC_LINUX.md)。

```sh
ip link set eth0 up
ip addr add 192.168.1.241/24 dev eth0   # 按实际网段修改
```

### 网速测试

PC：

```bash
python3 scripts/net_speed_test_host.py
```

板子（rootfs 已含同名脚本）：

```sh
net_speed_test.sh <PC_IP> 16
```

参考实测：`bleth0`（Wi‑Fi，16 MB TCP）下载约 **11 Mbps**、上传约 **8–9 Mbps**；`eth0` 见上（OCRAM + 驱动 v3）。

## 文档（`docs/`）

原 `doc/` 与 `docs/` 已合并为统一目录 `docs/`：

| 路径 | 内容 |
|------|------|
| [`docs/MEMORY_AND_FLASH_LAYOUT.md`](docs/MEMORY_AND_FLASH_LAYOUT.md) | Flash / SRAM / 64MB PSRAM 布局 |
| [`docs/boot_flow_and_flash_layout.md`](docs/boot_flow_and_flash_layout.md) | 启动流程与双核协作 |
| [`docs/CLOCK_AND_BUS.md`](docs/CLOCK_AND_BUS.md) | 时钟树与总线矩阵图（含本工程默认配置） |
| [`docs/D0_M0_interrupt_architecture.md`](docs/D0_M0_interrupt_architecture.md) | D0/M0 中断架构 |
| [`docs/EMAC_LINUX.md`](docs/EMAC_LINUX.md) | Linux eth0 EMAC（OCRAM / 布线 / 测速） |
| [`docs/BL808/index.html`](docs/BL808/index.html) | 外设与寄存器 HTML 文档入口 |

重新生成寄存器页：

```bash
python3 docs/BL808/tools/gen_reg_docs.py
```

## PSRAM 简图（64 MB）

```text
0x50000000  Linux 主内存 (49 MB)
0x53100000  OpenSBI (128 KB)
0x53120000  XRAM-net 载荷池 (896 KB)
0x53200000  OTA 暂存 (12 MB)
0x53E00000  E907 ram_psram (2 MB)
0x54000000
```

完整分区表与注意事项见 `docs/MEMORY_AND_FLASH_LAYOUT.md`。
