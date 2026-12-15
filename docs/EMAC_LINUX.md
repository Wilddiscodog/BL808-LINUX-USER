# BL808 Linux EMAC（eth0）有线网卡

本工程在 C906 Linux 上启用 OpenCores EMAC + 外接 RMII PHY，网卡名 **`eth0`**。与 Wi‑Fi 桥接口 **`bleth0`**（XRAM-net）独立。

## 硬件与地址

| 项目 | 值 |
|------|-----|
| 控制器 | OpenCores ethmac，基址 `0x20070000` |
| PHY 接口 | RMII，50 MHz REFCLK（外供或板级） |
| MDIO | 无（链路/速率由 PHY 固定或 strap，驱动不扫 PHY） |
| PHY 复位 | GPIO21（`PHYRSTB`） |
| 中断 | MCU 域 → `m0ic` bit **24** → PLIC 81 |
| 描述符+缓冲 | OCRAM `emac_ocram`：`0x22024000`，48 KB（16 TX + 16 RX × 1536） |

设备树：`bl808_dts/hw808c.dts` 中 `emac@20070000` + `memory-region = <&emac_ocram>`。  
驱动：`linux-5.10.4-808/drivers/net/bflb_emac.c`（Kconfig `BFLB_EMAC`）。

E907 链接脚本 `bl808_flash.ld` 的 `ram_memory` 仅占 OCRAM 低 **16 KB**（`0x22020000`），不得侵占 `0x22024000` 起的 EMAC 池。

## 为何用 OCRAM

早期把 TX/RX 环放在 PSRAM 时，下行约 11 Mbps、上行亚兆，且 RX 错误高。  
OpenCores MAC 经 AHB 直接访问 OCRAM（`0x2202xxxx` 非 cache 别名）后，环缓冲延迟与一致性问题消失，错误率可降到接近 0。

## 驱动要点（opt v3）

探针日志关键字：`opt v3 (napi-tx+rxmiss+coal1)`。

- **TX NAPI**：发送完成走 NAPI，减轻硬中断路径。
- **RX Miss 非致命**：`RXB`/`BUSY` 类 miss 只统计，不整口复位。
- **IRQ 合并**：`coal1` 风格屏蔽/重开，减少风暴。
- **IFG**：保持默认帧间隙（过小会伤稳定性）。

v4（进一步砍 IFG）曾因 printk 参数不匹配导致卡死，已放弃；当前量产路径为 **v3**。

## 布线（杜邦线实测结论）

15 cm 杜邦在 REFCLK/RX/TX 不稳时会出现大量 CRC/miss；改进后错误≈0，吞吐明显上升。建议：

- **REFCLK、RXD[1:0]、CRS_DV、TXD[1:0]、TX_EN** 各自与 **GND** 双绞或紧贴地线回线。
- 电源与地多点共地；时钟线最短、少跨排。

## 实测吞吐（板 ↔ PC，同网段）

环境：板 `eth0` `192.168.1.241`，对照 Wi‑Fi `bleth0` `192.168.1.240`；PC `192.168.1.163`。工具：`scripts/net_speed_test_host.py` / 板端 `net_speed_test.sh`。

| 阶段 | TCP ↓ | TCP ↑ | 备注 |
|------|-------|-------|------|
| PSRAM 环 | ~11.6 | ~0.8 | RX 错多 |
| OCRAM + 早期驱动 | ~20 | ~11 | |
| OCRAM + v3 | ~22 | ~11 | 布线未优化 |
| OCRAM + v3 + 布线 | **~35–36** | **~24–25** | 错包≈0 |
| UDP ↓（同布线） | **~53** | TX 仍 ~24 | 说明下行仍有协议栈/ACK 头 |

结论：有线百兆物理层未跑满；TCP 受栈与中断路径限制，UDP 下行更高。Wi‑Fi `bleth0` 仍约 11/8–9 Mbps（PSRAM 载荷 + IPC），与 `eth0` 不可比。

## 使用

```sh
# 板端（静态或 DHCP，按网络改）
ip link set eth0 up
ip addr add 192.168.1.241/24 dev eth0   # 示例
ip route add default via 192.168.1.1

# 测速（PC 先起 host 脚本）
net_speed_test.sh <PC_IP> 16
```

OTA：大镜像勿经 `m1s_ota` HTTP 暂存（易 OOM）；优先 E907 直推 OTA（`:8080/ota`）或 Flash 工具。

## 相关文档

- [`MEMORY_AND_FLASH_LAYOUT.md`](MEMORY_AND_FLASH_LAYOUT.md) — OCRAM / `emac_ocram` 划分  
- [`D0_M0_interrupt_architecture.md`](D0_M0_interrupt_architecture.md) — m0ic bit 24  
- [`docs/BL808/usage/emac.html`](BL808/usage/emac.html) — HTML 摘要  
- [`CLOCK_AND_BUS.md`](CLOCK_AND_BUS.md) — 总线与访存  
