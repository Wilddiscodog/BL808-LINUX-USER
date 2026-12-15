# BL808 中断架构：D0 / M0 / PLIC / m0ic 的关系

本文档说明为什么 D0（C906，跑 Linux）没有 SD 卡、GPIO 的独立 PLIC 中断号，却能直接操作这些外设并接收它们的中断，以及 D0、M0 与中断控制器之间的关系。

文中每个结论都标注了依据：
- **[源码]**：来自工程源码或设备树，可直接核对。
- **[日志]**：来自实际开机日志。
- **[推断]**：根据架构和源码推理得出，尚未用硬件手册或实测完全确认。

---

## 1. 核心结论

1. **D0 能直接操作 SD、GPIO 等外设**：BL808 的 D0 与 M0 共享同一套物理地址空间，D0 的 Linux 驱动通过 `ioremap()` 直接读写这些外设的寄存器，不需要经过 M0 转发。 [源码 `bl808_dts/hw808c.dts` 中 `sdhci0@20060000`、`pinctrl@200008c4`]
2. **D0 没有 SD/GPIO 的独立 PLIC 中断号**：D0 的 PLIC 只有 82 路，其中 MCU 域外设（SDH、GPIO 等）不占用单独的 PLIC 引脚。
3. **MCU 域的 64 路中断先汇聚到 `m0ic`（GLB `0x20000050`），再由 `m0ic` 的一根线（PLIC IRQ 81）送入 D0**。 [源码 `irq-bflb-mcu.c`、DTS `m0ic`]
4. Linux 内核把 `m0ic` 作为**二级中断控制器**挂在 PLIC IRQ 81 下，把 `pinctrl`（GPIO）作为**三级中断控制器**挂在 `m0ic` 的 IRQ 44 下，形成级联。 [源码 DTS `pinctrl` 的 `interrupt-parent = <&m0ic>`]

---

## 2. 为什么能直接操作：共享的物理地址空间

BL808 内部有一根总线矩阵（Bus Matrix），两个核都挂在上面。外设按地址段分域：

| 地址段 | 所属域 | 典型外设 | 依据 |
|---|---|---|---|
| `0x2000_0000` ~ | MCU 域 | GLB/GPIO `0x200008c4`、m0ic `0x20000050`、SDHCI `0x20060000`、EMAC `0x20070000`、PDS `0x2000e000` | [源码 DTS] |
| `0x3000_0000` ~ | MM 域 | UART3 `0x30002000`、IPC2 `0x30005000`、DPI `0x30012900` | [日志] [源码 DTS] |
| `0xe000_0000` | 中断控制器 | D0 PLIC | [源码 DTS] |
| `0x4000_0000` | 共享 XRAM | D0 与 M0 的 Wi-Fi 与控制数据通道 | [源码 `bl_xram_eth.h` 的 `BL_XRAM_ADDR`] |
| `0x5000_0000` ~ | PSRAM | Linux 主内存 (49MB)、OTA 暂存区 (`0x53200000`)、OpenSBI + E907 `ram_psram` (`0x53e00000`) | [源码 DTS] [源码 `bl808_flash.ld`] |

只要总线矩阵允许 D0 访问 `0x2000_0000` 段，D0 的 Linux 驱动就能像访问自己的寄存器一样访问 SDHCI、GPIO，这一点是普通 `ioremap` 就能完成的。

```mermaid
flowchart LR
    subgraph D0_Core["D0 (C906) 跑 Linux"]
        DRV["sdhci / pinctrl 驱动"]
    end
    BUS["总线矩阵 Bus Matrix<br/>(两核共享物理地址)"]
    subgraph MCU_Dom["MCU 域 0x2000_0000"]
        SDHCI["SDHCI 0x20060000"]
        GLB["GPIO 0x200008c4"]
        M0IC["m0ic 0x20000050"]
    end
    subgraph MM_Dom["MM 域 0x3000_0000"]
        UART3["UART3 0x30002000"]
        DPI["DPI 0x30012900"]
    end
    DRV -- "ioremap 读写寄存器" --> BUS
    BUS --> SDHCI
    BUS --> GLB
    BUS --> M0IC
    BUS --> UART3
    BUS --> DPI
```

---

## 3. 为什么没有独立中断号，却能收到中断

### 3.1 问题的本质

D0 的 PLIC 只有 82 路输入。芯片上的外设中断远不止 82 个，BL808 采用的方式是**先汇聚再送入**：

- **MM 域外设**（UART3、IPC、DPI 等）：直接连到 D0 PLIC 的独立引脚。
- **MCU 域外设**（SDH、GPIO、UART2 等）：先接到 `m0ic` 的 64 路输入，`m0ic` 把它们合并成一根线（PLIC IRQ 81）再送入 D0 PLIC。

### 3.2 m0ic 的寄存器结构 [源码 `irq-bflb-mcu.c`]

| 偏移 | 名称 | 作用 |
|---|---|---|
| `0x00 + 4n` | STATUS(n) | 中断状态，bit 为 1 表示该中断有效 |
| `0x08 + 4n` | MASK(n) | 屏蔽位，1 表示屏蔽 |
| `0x10 + 4n` | CLEAR(n) | 写 1 清除对应状态位 |

`n = 0, 1` 共两个 32 位寄存器，覆盖 64 路中断。基地址为 `0x20000050`。

驱动中的状态机说明（源码注释）：
- 当 `trigger == 1`、`mask == 0`，且上一轮 trigger 为 0 或上一轮 mask 为 1 时，status 置 1。
- 写 CLEAR 清除 status。
- 屏蔽但不 ACK 不会生效；解除屏蔽会重新触发电平中断。

### 3.3 Linux 的三级级联结构 [源码 DTS + 驱动]

```mermaid
flowchart TB
    subgraph L1["一级: D0 PLIC 0xe0000000 (82路)"]
        P2["IRQ 2: UART3"]
        P3["IRQ 3: IPC"]
        P63["IRQ 63: DPI"]
        P81["IRQ 81: m0ic 汇总线"]
    end
    subgraph L2["二级: m0ic 0x20000050 (64路)"]
        M17["bit 17: SDHCI"]
        M44["bit 44: GPIO_INT0 -> pinctrl"]
    end
    subgraph L3["三级: pinctrl GPIO (46 引脚)"]
        G11["IO11: GT911 触摸 INT"]
        G6["IO6/IO7: I2C SCL/SDA"]
    end
    P81 --> M17
    P81 --> M44
    M44 --> G11
```

依据：
- `m0ic` 的 DTS 节点：`interrupt-parent = <&PLIC>; interrupts = <81>;`  [源码 DTS]
- `sdhci0` 的 DTS：`interrupts-extended = <&m0ic 17>;`  [源码 DTS]
- `pinctrl` 的 DTS：`interrupt-parent = <&m0ic>; interrupts = <44>;`  [源码 DTS]
- GT911 的 DTS：`interrupt-parent = <&pinctrl>; interrupts = <11 2>;`  [源码 DTS]
- 驱动调用 `irq_set_chained_handler_and_data(irq, bflb_mcu_handle_irq, domain)`，即挂在 PLIC 81 上。  [源码 `irq-bflb-mcu.c`]

---

## 4. 一次完整中断的路径：触摸屏点击

以手指点击 GT911 为例：

1. 手指触碰，GT911 把 **IO11** 拉低（下降沿），即其 T-INT 信号。
2. `pinctrl`（GPIO）检测到 IO11 的下降沿，将 GPIO_INT0 置为有效。
3. GPIO_INT0 对应 `m0ic` 的 **bit 44**。`m0ic` 的 STATUS 寄存器对应位置 1，若未被 MASK，则 `m0ic` 拉高 **PLIC IRQ 81**。
4. D0 进入 Linux 中断处理：
   - 一级（PLIC）：读到 IRQ 81，调用 `bflb_mcu_handle_irq`。
   - 二级（`m0ic`）：遍历 STATUS(0)、STATUS(1)，找到 bit 44，映射到虚拟 IRQ，调用 `generic_handle_irq()`。
   - 三级（`pinctrl`）：分发到 IO11 对应的 handler，唤醒 GT911 驱动的 `goodix` 中断处理函数，通过 I2C 读取坐标，上报给输入子系统（`/dev/input/event0`）。

SD 卡走的路径更短：SDHCI（bit 17）-> m0ic -> PLIC 81 -> D0，没有第三级。

---

## 5. M0 与中断系统的关系

### 5.1 已确认的部分

- M0（E907）上电即由 Boot2 从 Flash `FW` 活跃槽直接启动 `e907_rtos_m0.bin`（XIP 执行 + `ram_psram` 位于 `0x53e00000`），并负责搬运 `D0FW` 启动 C906。 [源码 `bl808_e907_rtos/app/main.c`、`boot_cpu0.c`]
- D0 与 M0 的 Wi-Fi 及控制数据不走 `m0ic`，而是通过**共享 XRAM（`0x40000000`）+ IPC 中断**。 [源码 `bl_xram_eth.h`、`bl_xram_eth.c`]
  - IPC 中断由 D0 PLIC IRQ 3 接收（日志：`bl_ipc_init dev->irq:3`）。
  - 通信用的是 IPC 的 IPI 索引 1（`BL_D0_NET_IPI_IDX = 1`）。

### 5.2 推断，尚需硬件手册确认

- **M0 的中断控制器是 CLIC**。依据是 `bl_mcu_sdk_bl808` 的 E907 构建配置，但本文档未在源码中直接核对到 M0 侧中断控制器的寄存器映射。
- **M0 与 D0 共用 `m0ic` 的 64 路状态**。驱动注释明确说寄存器“对两个核都可见”，因此 M0 和 D0 可以访问同一组 STATUS/MASK/CLEAR 寄存器。但具体哪些位由 M0 处理、哪些由 D0 处理，需要按外设划分（见第 6 节）。

### 5.3 更正

早先说明中提到的“m0ic 有一组 D0 专用屏蔽寄存器”并不准确。源码中 `m0ic` 只有一组 STATUS/MASK/CLEAR，没有区分核。资源划分依靠的是**软件约定**：谁管哪个外设，谁就 unmask、ack 对应的位。

---

## 6. 资源划分约定

| 外设 | 中断路径 | 归属 | 注意事项 |
|---|---|---|---|
| SD 卡 SDHCI | m0ic bit 17 -> PLIC 81 | D0 Linux | M0 固件不得操作 `0x20060000` |
| EMAC eth0 | m0ic bit 24 -> PLIC 81 | D0 Linux | 基址 `0x20070000`；环在 OCRAM `emac_ocram`；见 `docs/EMAC_LINUX.md` |
| GPIO / 触摸 GT911 | m0ic bit 44 -> PLIC 81 | D0 Linux | M0 固件不得 ack bit 44 |
| UART3 | PLIC IRQ 2 | D0 Linux | 直连 PLIC，与 m0ic 无关 |
| DPI 显示 | PLIC IRQ 63 | D0 Linux | 直连 PLIC |
| IPC 核间通信 | PLIC IRQ 3 | 双方共享 | 用于 D0 与 M0 通信 |
| Wi-Fi MAC/PHY | M0 内部 | M0 固件 | D0 只通过 XRAM + IPC 访问 |

---

## 7. 相关源码与设备树位置

| 内容 | 路径 |
|---|---|
| 设备树（中断拓扑） | `bl808_dts/hw808c.dts` |
| m0ic 驱动 | `linux-5.10.4-808/drivers/irqchip/irq-bflb-mcu.c` |
| 触摸屏驱动 | `linux-5.10.4-808/drivers/input/touchscreen/`（goodix） |
| SD 驱动 | `linux-5.10.4-808/drivers/mmc/host/`（sdhci-bflb 相关） |
| xram_net 驱动 | `linux-5.10.4-808/drivers/net/xram_net/` |
| EMAC 驱动 | `linux-5.10.4-808/drivers/net/bflb_emac.c` |
| E907 RTOS 固件源码 | `bl808_e907_rtos/app/` |

---

## 8. 已知待验证事项

1. M0 侧中断控制器的具体型号和寄存器映射（CLIC 推断）。
2. 中断 MASK 位在 D0 与 M0 之间的仲裁细节，尤其是两核同时 ack 同一位时的行为。
3. `m0ic` 第 44 位（GPIO_INT0）与 GPIO 中断在硬件上的映射，目前以 DTS 为准。

建议后续参考 BL808 数据手册的 “Interrupt” 章节，或者 `bl_mcu_sdk_bl808` 中 M0 侧的中断初始化代码进行核对。
