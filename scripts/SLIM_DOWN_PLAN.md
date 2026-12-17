# M1s BL808 Linux 内存 / Flash 瘦身方案

> 基线实测（2026-12-16）：System RAM **≈35.8 MB**（PSRAM 映射），运行 RTSP+屏 MJPEG+Launcher 后 **MemAvailable ≈4 MB**；Flash **16 MB**；`whole_img_d0.bin ≈9.8 MB`；initrd rootfs **≈7.9 MB**（用 90%）。

## 0. 占用画像（先搞清钱花在哪）

### Flash（OTA media / initrd）

| 组件 | 约占用 | 说明 |
|------|--------|------|
| Kernel `Image` | 13 MB → lz4 **4.6 MB** | 压缩进 `whole_img` |
| Rootfs（ext2） | **6.9 MB** → lz4 **4.8 MB** | `initrd=0x52000000,8MB` |
| E907 FW / Boot2 / D0FW | ~0.8–1 MB | 分区表固定 |
| **whole_img 合计** | **≈9.8 MB** | media 区约 13.7 MB 上限 |

Rootfs 内大户：

| 路径 | 大小 | 可否砍 |
|------|------|--------|
| `/usr/bin` 压测/工具 | **~2.8 MB** | **优先砍**（lmbench/coremark/exfat 套件等） |
| `busybox` | 1.6 MB | 可裁 applet / 重编 |
| `libc.so.6` | 1.1 MB | 长期可换 musl |
| `m1s_launcher` | 364 KB | 无 UI 产品可去 |
| `lib/firmware/bl808-m0-fh.bin` | 492 KB | 若 M0 已独立烧录可评估去掉 |
| 测试二进制 | ~80 KB+ | `m1s_cam_test` / `h264_test` / `ov2685_probe` / `screen_httpd` |

### RAM（运行时）

| 类别 | 约占用 | 说明 |
|------|--------|------|
| 内核 + 驱动 + 页表 | 大头 | Image 解压到 PSRAM；logbuf/调试选项偏大 |
| CAM NV12 DMA 环 | ~数 MB | `bflb_cam` Y/UV coherent |
| H.264 ref/usr DMA | ~数 MB | `bflb_h264` 按最大分辨率预分配 |
| 3DNR 参考帧 | **3.84 MB** | PSRAM `0x53200000`（不占 buddy，但占物理 PSRAM） |
| 用户态 RSS | ~4 MB | launcher≈1.9 / cam≈1.2 / screen≈1.1 MB |
| `/tmp` tmpfs | 最大 3 MB | `rc.local` 已挂 |

**结论**：Flash 瘦身主战场是 **rootfs 删测试包 + 内核裁剪**；RAM 瘦身主战场是 **DMA 缓冲策略 + 少开并发服务 + 内核调试选项**，单砍用户态 RSS 收益有限。

---

## 1. Flash 瘦身（立刻可做 → 中期）

### P0 — Rootfs 删冗余（预计省 **2.5–3.0 MB** 未压 / **~1.5–2 MB** lz4）

从 `pre_build_bin/rootfs/usr/bin` 删除（产品镜像不要）：

```
lat_mem_rd  bw_mem  coremark.exe  hello_v
fsck.exfat  exfat2img  mkfs.exfat  tune.exfat
rz  udp-echo  ldd
m1s_cam_test  m1s_h264_test  m1s_ov2685_probe
m1s_screen_httpd   # 与 m1s_screen_stream 功能重叠
m0load             # 现已 Flash 直启 M0 时可去
net_speed_test.sh  # 调试用
```

保留最小集建议：

- 产品必选：`m1s_cam_stream`、`m1s_ota`、busybox、`xram_net.ko`
- 带屏：`m1s_launcher`、`m1s_screen_stream`（二选一按场景）
- Wi-Fi 控制：`m1s_ctl` / `blctl`（按实际依赖保留其一）

在 `pre_build_bin/mk_rootfs.sh` 或独立 `scripts/slim_rootfs.sh` 做白名单拷贝，避免下次打包又带回来。

### P1 — BusyBox 裁剪（预计省 **0.3–0.8 MB**）

- 关掉不用 applet：NFS、SELinux、多余压缩、大型编辑器等
- `-Os` + strip；尽量静态进 `/bin/busybox`，减少动态依赖面
- 目标：busybox **&lt; 800 KB**

### P2 — 内核体积（预计 lz4 再省 **0.5–1.5 MB**）

针对 `linux-5.10.4-808/c906.config` 产品配置：

| 建议关闭 / 下调 | 原因 |
|-----------------|------|
| `CONFIG_IKCONFIG` / `IKCONFIG_PROC` | 省体积与一点 RAM |
| `CONFIG_CGROUPS*` / `NAMESPACES*` / `CHECKPOINT_RESTORE` | 嵌入式无容器需求 |
| `CONFIG_NFS_FS` / `NFSD` | 现有 `nfsiod` 线程；产品可不挂 NFS |
| `CONFIG_IPV6*` | 不用 IPv6 可关 |
| `CONFIG_USB*`（无 U 盘需求时） | 省驱动 |
| `CONFIG_PERF_EVENTS` / `KPROBES` / `DEBUG_FS` / `SLUB_DEBUG` | 调试态 |
| `CONFIG_LOG_BUF_SHIFT=17` → **14/15** | 日志缓冲过大 |
| 多余压缩算法（只留 LZ4） | `RD_*` 多项可砍 |

保留：CSI/CAM、H264、MJPEG（若屏推流需要）、FB/DPI、SDH、xram_net、必要网卡。

### P3 — C 库（中长期，省 **0.5–0.8 MB** Flash + 一点 RAM）

- 现状：glibc `libc.so.6` **1.1 MB**
- 方案：toolchain 切 **musl** 或 uClibc-ng，全用户态重编
- 风险：第三方预编译库（若有）需重编；工作量大，排在 rootfs/kernel 之后

### P4 — 分区 / 打包策略

- `initrd` 现固定 **8 MB** 上限；rootfs 瘦身后可把 cmdline `initrd=...,0x800000` 降到 **6 MB**，给 Linux 堆多留 PSRAM
- OTA 镜像只打 **产品 profile**（`whole_img` 目标 **&lt; 7 MB**）
- 调试工具放到 **SD 卡**（`/mnt/sd`），不进 Flash rootfs

---

## 2. RAM 瘦身（立刻可做 → 结构性）

### P0 — 运行策略（不改驱动也能缓解）

| 策略 | 说明 |
|------|------|
| **互斥服务** | 摄像 RTSP 与屏 MJPEG/Launcher **不要长期三开**；预览场景只开其一 |
| 启动顺序 | 已：先 `m1s_cam_stream` 再 UI；保持「大 DMA 先占」 |
| 关无用守护 | 无调试时不启 `telnetd` 可省极少；主要省攻击面 |
| `/tmp` | 维持小 tmpfs；禁止往 rootfs 写日志 |

推荐产品模式二选一：

1. **摄像头机**：只跑 `m1s_cam_stream`（+ 可选极简 ctl）  
2. **人机界面机**：`m1s_launcher` + 按需 `m1s_screen_stream`，摄像按键再启

### P1 — DMA / 驱动缓冲（收益最大）

| 项 | 建议 |
|----|------|
| CAM `buf_count` | 默认 2 → 评估 **1**（延迟↑，省 ~1 帧 NV12） |
| 输出分辨率 | 720p 已较省；勿再开更高 FACT |
| H.264 | 按实际 1280×720 分配，避免按 `MAX_WIDTH` 预留双 ref |
| 3DNR | 低照才开；或降到与输出同尺寸策略需验证；关 3DNR 可释放 **3.84 MB** PSRAM |
| OSD | 无水印需求可关 datetime OSD DMA |
| MJPEG | 仅在打开 `:8081` 时 `open` 设备（现已接近 on-demand） |

### P2 — 内核 RAM

- 降 `LOG_BUF_SHIFT`
- 关 `SLUB_DEBUG` / 多余 `DEBUG_*`
- 关 NFS/IPv6/USB 减少代码与数据结构常驻
- 评估 `vm.min_free_kbytes` / 启动参数，避免过早 OOM

### P3 — 用户态

- `m1s_launcher`：LVGL 资源/字体裁剪、少图层；无屏产品去掉
- `m1s_cam_stream`：静态链接或减依赖；isp_loop 线程栈默认可调小
- 避免再引入 Python/脚本解释器进板端

---

## 3. 分阶段落地（建议执行顺序）

```mermaid
flowchart TD
  A[P0 删 rootfs 测试包] --> B[P0 产品启动互斥]
  B --> C[P1 BusyBox + 内核关调试/NFS/IPv6]
  C --> D[P1 DMA: cam buf / H264 / 3DNR 策略]
  D --> E[P2 initrd 缩小 + musl 评估]
```

| 阶段 | 动作 | 预期收益 |
|------|------|----------|
| **一周内** | 删 2.8 MB 测试二进制；rc.local 产品模式互斥；可选关 3DNR | Flash −1.5~2 MB；Available RAM +2~4 MB |
| **两周** | 内核裁剪 + logbuf；BusyBox 重编；H264/CAM 缓冲按需 | Flash 再 −0.5~1.5 MB；RAM 更稳 |
| **月级** | musl；initrd 6 MB；SD 调试工具分区 | 长期可维护的最小系统 |

### 验收指标（建议写进 CI/打包脚本）

- `ramdisk` 未压 **&lt; 4.5 MB**，lz4 **&lt; 3.2 MB**
- `Image.lz4` **&lt; 4.0 MB**
- `whole_img_d0.bin` **&lt; 7.5 MB**
- 仅 cam RTSP：`MemAvailable` **≥ 8 MB**
- cam + 3DNR：不 OOM；屏流与摄像不同时默认启动

### 打包勾子示例

```bash
# scripts/slim_rootfs.sh（概念）
ROOT=pre_build_bin/rootfs
rm -f "$ROOT"/usr/bin/{lat_mem_rd,bw_mem,coremark.exe,hello_v}
rm -f "$ROOT"/usr/bin/{fsck,mkfs,tune,exfat2img}.exfat
rm -f "$ROOT"/usr/bin/{rz,udp-echo,ldd,m1s_cam_test,m1s_h264_test,m1s_ov2685_probe,m1s_screen_httpd,m0load,net_speed_test.sh}
# 再 mk_rootfs / merge
```

---

## 4. 不要做的事

- 不要为了 Flash 去砍 CSI/H264 驱动却仍跑 720p 编码（会更不稳定）
- 不要在未验证前把 3DNR 缓冲区塞进 System RAM buddy（会直接 OOM）
- 不要把调试包又拷回 `pre_build_bin/rootfs` 后直接 OTA
- 不要期望只 strip `m1s_cam_stream` 就解决 MemAvailable（DMA 才是大头）

---

## 5. 与本仓库文件的对应关系

| 项 | 路径 |
|----|------|
| Rootfs | `pre_build_bin/rootfs/`、`pre_build_bin/mk_rootfs.sh` |
| 启动并发 | `pre_build_bin/rootfs/etc/init.d/rc.local` |
| 内核配置 | `linux-5.10.4-808/c906.config` |
| 分区 | `out/partition_cfg_16M_ota.toml` |
| CAM/3DNR DMA | `linux-5.10.4-808/drivers/misc/bflb_cam.c` |
| H264 DMA | `linux-5.10.4-808/drivers/misc/bflb_h264.c` |
| ISP 能力说明 | `scripts/ISP_CAPABILITY.md` |

---

**一句话**：Flash 先删 **~2.8 MB 测试 junk** 并裁内核调试/NFS；RAM 靠 **服务互斥 + 减 DMA（CAM/H264/3DNR）**，而不是只盯进程 RSS。
