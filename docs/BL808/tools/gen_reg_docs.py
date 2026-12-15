#!/usr/bin/env python3
"""Generate BL808 HTML register docs from SDK *_reg.h headers + portal pages."""
from __future__ import annotations

import html
import re
from collections import OrderedDict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
DOC = Path(__file__).resolve().parents[1]
REGS_DIR = (
    ROOT
    / "bl808_e907_rtos/components/platform/soc/bl808/bl808_e907_std/bl808_bsp_driver/regs"
)
OUT_REG = DOC / "registers"
OUT_USAGE = DOC / "usage"

# Map reg header stem -> (display name, bases, RM chapter relative path or None, M1s usage note)
PERIPH_META = OrderedDict(
    [
        ("glb", ("GLB 全局控制", ["GLB_BASE 0x20000000"], "content/GLB.html", "时钟/复位/GPIO 复用总控；E907 与 C906 启动均依赖。")),
        ("mm_glb", ("MM_GLB / CLKRST（多媒体时钟）", ["MM_GLB_BASE / CLKRST_CTRL_BASE 0x30007000"], "content/ResetAndClock.html", "C906 域时钟：CPUPLL 400/480M、UART/I2C mux；见 mm_clk_config().")),
        ("aon", ("AON 常开域 / DCDC", ["AON_BASE 0x2000f000"], "content/LowPower.html", "DCDC11 核压（1.10V/1.20V）；480M 前抬压写 AON_DCDC_TOP_0。")),
        ("hbn", ("HBN 休眠", ["HBN_BASE 0x2000f000"], "content/LowPower.html", "深度休眠、LDO11、唤醒源。")),
        ("pds", ("PDS 电源休眠", ["PDS_BASE 0x2000e000"], "content/LowPower.html", "PDS GPIO keep、SDH 时钟门控等。")),
        ("uart", ("UART", ["UART0 0x2000a000", "UART1 0x2000a100", "UART2 0x2000aa00", "UART3 0x30002000"], "content/UART.html", "C906 调试串口 UART3（GPIO16/17）；MCU 侧 UART0 常作 E907 log。")),
        ("i2c", ("I2C", ["I2C0 0x2000a300", "I2C1 0x2000a900", "I2C2 0x30003000", "I2C3 0x30004000"], "content/I2C.html", "摄像头/触摸（GT911）走 MM 域 I2C。")),
        ("spi", ("SPI", ["SPI0 0x2000a200", "SPI1 0x30008000"], "content/SPI.html", "通用 SPI；屏/外设视板级接线。")),
        ("timer", ("TIMER", ["TIMER0 0x2000a500", "TIMER1 0x30009000"], "content/TIMER.html", "通用定时/mtimer 相关配置见启动代码。")),
        ("pwm", ("PWM", ["PWM_BASE 0x2000a400"], "content/PWM.html", "背光/舵机等 PWM 输出。")),
        ("dma", ("DMA", ["DMA0 0x2000c000", "DMA1 0x20071000", "DMA2 0x30001000"], "content/DMA.html", "外设搬运；摄像/编码路径常用 MM DMA。")),
        ("dma2d", ("DMA2D", ["DMA2D_BASE 0x30006000"], "content/DMA2D.html", "2D 图形/块拷贝加速。")),
        ("sf_ctrl", ("SF_CTRL / Flash", ["SF_CTRL_BASE 0x2000b000"], None, "XIP Flash 控制器；Boot2 / OTA 写 Flash。")),
        ("ef_ctrl", ("EFUSE CTRL", ["EF_CTRL_BASE 0x20056000"], None, "芯片信息、PSRAM 类型、trim。")),
        ("ef_data_0", ("EFUSE DATA0", ["EF_DATA_BASE 0x20056000"], None, "Efuse 数据区 0。")),
        ("ef_data_1", ("EFUSE DATA1", ["EF_DATA_BASE 0x20056000"], None, "Efuse 数据区 1。")),
        ("sec_eng", ("SEC_ENG", ["SEC_ENG_BASE 0x20004000"], "content/SEC_ENG.html", "AES/SHA/PKA 等安全引擎。")),
        ("sec_dbg", ("SEC_DBG", ["SEC_DBG_BASE 0x20003000"], None, "安全调试。")),
        ("tzc_sec", ("TZC SEC", ["TZC_SEC_BASE 0x20005000"], None, "PSRAM/外设安全区；启动时 Release PSRAMA。")),
        ("tzc_nsec", ("TZC NSEC", ["TZC_NSEC_BASE 0x20006000"], None, "非安全 TZC。")),
        ("psram", ("PSRAM（普通）", ["PSRAM_CTRL_BASE 0x20052000"], "content/PSRAM.html", "非 UHS 控制器路径。")),
        ("psram_uhs", ("PSRAM UHS", ["PSRAM_UHS_BASE 0x3000f000"], "content/PSRAM.html", "M1s：64MB x16 @2000Mbps，映射 0x50000000；Boot2 初始化。")),
        ("usb", ("USB", ["USB_BASE 0x20072000"], "content/USB.html", "Linux FOTG210 host；IRQ21 相关补丁见内核。")),
        ("sdh", ("SDH", ["SDH_BASE 0x20060000"], "content/SDH.html", "SD 卡；E907 linux_peri_init 开 96M + GPIO0-5。")),
        ("emac", ("EMAC", ["EMAC_BASE 0x20070000"], "content/Emac.html", "有线以太网 MAC（板级可选）。")),
        ("ir", ("IR", ["IR_BASE 0x2000a600"], "content/IR.html", "红外收发。")),
        ("i2s", ("I2S", ["I2S_BASE 0x2000ab00"], "content/I2s.html", "音频数字接口。")),
        ("pdm", ("PDM", ["PDM0_BASE"], "content/PDM.html", "数字麦。")),
        ("audio", ("AUDIO", ["AUDIO_BASE 0x20055000"], "content/AUDIO.html", "音频子系统。")),
        ("lz4", ("LZ4D", ["LZ4D_BASE 0x2000ad00"], "content/Lz4d.html", "硬件 LZ4 解压。")),
        ("ipc", ("IPC", ["IPC0 0x2000a800", "IPC1 0x2000a840", "IPC2 0x30005000"], "content/IPC.html", "核间通信；XRAM/WiFi 事件相关。")),
        ("cci", ("CCI", ["CCI_BASE 0x20008000"], None, "CPU/PLL 配置相关 CCI 寄存器。")),
        ("mcu_misc", ("MCU_MISC / L1C", ["MCU_MISC_BASE / L1C_BASE 0x20009000"], None, "MCU 杂项与 L1 cache。")),
        ("mm_misc", ("MM_MISC", ["MM_MISC_BASE 0x30000000"], None, "多媒体子系统杂项（含 VRAM 等）。")),
        ("emi_misc", ("EMI_MISC", ["EMI_MISC_BASE 0x20050000"], None, "外部存储接口杂项。")),
        ("gpip", ("GPIP / ADC-DAC 通路", ["GPIP_BASE 0x20002000"], "content/ADC.html", "ADC/DAC GPIO 模拟通路。")),
        ("cam", ("CAM / DVP2AXI", ["DVP0..7 0x30012000+"], "content/Cam.html", "摄像头接收；Linux bflb_cam。")),
        ("csi", ("CSI", ["MIPI/CSI 相关"], "content/Cam.html", "MIPI-CSI（OV2685 等）。")),
        ("dsi", ("DSI", ["DSI_BASE 0x3001a100"], "content/DSI.html", "MIPI-DSI 显示。")),
        ("dbi", ("DBI", ["DBI_BASE 0x3001b000"], "content/DBI.html", "显示总线接口。")),
        ("dtsrc", ("DVP TSRC", ["DVP_TSRC0/1"], "content/DPI.html", "DPI/时序发生；LCD RGB565。")),
        ("mjpeg", ("MJPEG", ["MJPEG_BASE 0x30021000"], "content/MJPEG.html", "MJPEG 编码。")),
        ("mjpeg_q", ("MJPEG Q 表", ["MJPEG 相关"], "content/MJPEG.html", "量化表。")),
        ("mjdec", ("MJDEC / JDEC", ["MJPEG_DEC_BASE 0x30023000"], "content/JDEC.html", "JPEG 解码。")),
        ("cnn", ("CNN / NPU", ["BL_CNN_BASE 0x30024000"], "content/NPU.html", "NPU 加速。")),
        ("codec_misc", ("CODEC_MISC", ["CODEC_MISC_BASE 0x30020000"], "content/VENC.html", "编解码杂项 / H264 相关。")),
        ("dsp2_misc", ("DSP2_MISC", ["DSP2_MISC_BASE 0x30010000"], None, "ISP DSP2 杂项。")),
        ("dsp2_front", ("DSP2 Front", ["DSP2_BASE 0x30011000"], None, "ISP 前级。")),
        ("dsp2_back", ("DSP2 Back", ["DSP2"], None, "ISP 后级。")),
        ("dsp2_blback", ("DSP2 BL Back", ["DSP2"], None, "ISP BL 后级。")),
        ("dsp2_middle", ("DSP2 Middle", ["DSP2"], None, "ISP 中级。")),
        ("dsp2_middle2", ("DSP2 Middle2", ["DSP2"], None, "ISP 中级2。")),
        ("dsp2_middle3", ("DSP2 Middle3", ["DSP2"], None, "ISP 中级3。")),
        ("dsp2_middle4", ("DSP2 Middle4", ["DSP2"], None, "ISP 中级4。")),
        ("dsp2_middle5", ("DSP2 Middle5", ["DSP2"], None, "ISP 中级5。")),
        ("dsp2_gamma", ("DSP2 Gamma", ["DSP2"], None, "Gamma。")),
        ("dsp2_tg", ("DSP2 TG", ["DSP2"], None, "时序发生。")),
        ("dsp2_auto", ("DSP2 Auto", ["DSP2"], None, "自动统计。")),
        ("dsp2_blae", ("DSP2 BLAE", ["DSP2"], None, "AE。")),
        ("dsp2_blawb", ("DSP2 BLAWB", ["DSP2"], None, "AWB。")),
        ("dsp2_axi_ctrl", ("DSP2 AXI CTRL", ["AXI_CTRL_NR3D_BASE"], None, "ISP AXI。")),
        ("osd_blend", ("OSD Blend", ["OSD_A/B"], None, "OSD 混合。")),
        ("osd_draw", ("OSD Draw", ["OSD"], None, "OSD 绘制。")),
        ("osd_draw_h", ("OSD Draw High", ["OSD"], None, "OSD 高区绘制。")),
        ("osd_draw_l", ("OSD Draw Low", ["OSD"], None, "OSD 低区绘制。")),
        ("osd_pb", ("OSD PB", ["OSD"], None, "OSD PB。")),
        ("osd_probe", ("OSD Probe", ["OSD_PROBE_BASE"], None, "OSD Probe。")),
        ("can", ("CAN", ["ISO11898/CAN"], None, "与 UART2 共用 0x2000AA00。用 iso11898 驱动，见 can.html。bl808_can.c 缺少 CAN_FD 符号，不能编译。")),
        ("iso11898", ("ISO11898", ["ISO11898_BASE 0x2000aa00"], None, "PeliCAN，经典 CAN 2.0，0～8 字节。用法见 can.html。")),
    ]
)

RE_OFFSET = re.compile(r"/\*\s*(0x[0-9a-fA-F]+)\s*:\s*([^*]+?)\s*\*/")
RE_FIELD_POS = re.compile(r"#define\s+(\w+)_POS\s+\((\d+)U\)")
RE_FIELD_LEN = re.compile(r"#define\s+(\w+)_LEN\s+\((\d+)U\)")
RE_STRUCT_FIELD = re.compile(
    r"uint32_t\s+(\w+)\s*:\s*(\d+)\s*;\s*/\*\s*\[([^\]]*)\],\s*([^,]+),\s*([^*]+)\*/"
)


def parse_reg_header(path: Path):
    text = path.read_text(encoding="utf-8", errors="ignore")
    regs = OrderedDict()
    leng = {m.group(1): int(m.group(2)) for m in RE_FIELD_LEN.finditer(text)}

    # Phase 1: OFFSET comments + POS macros (macro section)
    current_off = None
    for line in text.splitlines():
        om = RE_OFFSET.search(line)
        if om:
            current_off = int(om.group(1), 16)
            name = om.group(2).strip()
            regs.setdefault(current_off, {"offset": current_off, "name": name, "fields": OrderedDict()})
            regs[current_off]["name"] = name
            continue
        if current_off is None:
            continue
        # stop associating when we hit struct definition
        if re.match(r"\s*struct\s+\w+", line):
            current_off = None
            continue
        pm = re.search(r"#define\s+(\w+)_POS\s+\((\d+)U\)", line)
        if pm:
            fname = pm.group(1)
            regs.setdefault(
                current_off,
                {"offset": current_off, "name": f"0x{current_off:X}", "fields": OrderedDict()},
            )
            regs[current_off]["fields"][fname] = {
                "name": fname,
                "pos": int(pm.group(2)),
                "len": leng.get(fname, 1),
                "access": "",
                "reset": "",
                "desc": "",
            }

    # Phase 2: walk struct — authoritative access/reset; fill gaps
    struct_off = None
    for line in text.splitlines():
        om = RE_OFFSET.search(line)
        if om and "struct" in text[max(0, text.find(line) - 200) :]:
            # only treat offset comments inside/after first struct
            pass
        if om:
            # Prefer updating when inside bitfield area (heuristic: line has '0x' comment)
            struct_off = int(om.group(1), 16)
            name = om.group(2).strip()
            regs.setdefault(struct_off, {"offset": struct_off, "name": name, "fields": OrderedDict()})
            regs[struct_off]["name"] = name
            continue
        sm = RE_STRUCT_FIELD.search(line)
        if sm and struct_off is not None:
            sname, slen, bits, access, reset = sm.groups()
            slen_i = int(slen)
            # derive pos from bit comment when possible
            bits_s = bits.strip()
            if ":" in bits_s:
                hi, lo = bits_s.split(":")
                pos_i = int(lo.strip())
            else:
                pos_i = int(re.sub(r"\s+", "", bits_s) or "0")
            # match existing macro field by pos+len, else create
            matched = None
            for fname, f in regs[struct_off]["fields"].items():
                if f["pos"] == pos_i and f["len"] == slen_i:
                    matched = fname
                    break
            if matched:
                f = regs[struct_off]["fields"][matched]
                f["access"] = access.strip()
                f["reset"] = reset.strip()
                f["desc"] = f"[{bits_s}] {sname}"
            else:
                key = sname.upper()
                regs[struct_off]["fields"][key] = {
                    "name": key,
                    "pos": pos_i,
                    "len": slen_i,
                    "access": access.strip(),
                    "reset": reset.strip(),
                    "desc": f"[{bits_s}] {sname}",
                }

    return sorted(regs.values(), key=lambda r: r["offset"])

def bit_range(pos: int, length: int) -> str:
    if length <= 1:
        return str(pos)
    return f"{pos + length - 1}:{pos}"


def render_sidebar(active: str, extra_links: list[tuple[str, str]] | None = None) -> str:
    links = [
        ("../index.html", "总览"),
        ("../usage/overview.html", "芯片与系统"),
        ("../usage/m1s_peripherals.html", "M1s 外设使用"),
        ("../usage/video.html", "CSI / H.264 / MJPEG"),
        ("../usage/bus.html", "AXI 与总线"),
        ("../usage/can.html", "CAN / PeliCAN"),
        ("index.html" if "registers" in active or active == "regindex" else "../registers/index.html", "寄存器索引"),
        ("../rm/index.html", "官方参考手册 (RM)"),
    ]
    if extra_links:
        links.extend(extra_links)
    items = []
    for href, title in links:
        cls = ' class="active"' if title == active else ""
        items.append(f'<a href="{href}"{cls}>{html.escape(title)}</a>')
    return f"""
<aside class="sidebar">
  <h1>BL808 外设文档</h1>
  <div class="sub">Sipeed M1s / BL808 · E907 + C906</div>
  <input class="search" id="navFilter" placeholder="过滤侧栏…" oninput="filterNav(this.value)">
  <nav id="sideNav">
    <div class="sec">导航</div>
    {''.join(items)}
  </nav>
</aside>
<script>
function filterNav(q){{
  q=(q||'').toLowerCase();
  document.querySelectorAll('#sideNav a').forEach(a=>{{
    a.style.display=!q||a.textContent.toLowerCase().includes(q)?'block':'none';
  }});
}}
</script>
"""


def page_shell(title: str, active: str, body: str, depth: int = 1) -> str:
    prefix = "../" * depth if depth else ""
    # fix sidebar relative: render_sidebar uses ../ already from registers/; for root index depth=0 special
    return f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{html.escape(title)} · BL808</title>
<link rel="stylesheet" href="{prefix}assets/common.css">
</head>
<body>
<div class="layout">
{render_sidebar(active)}
<main class="main">
{body}
<div class="footer">由 SDK <code>*_reg.h</code> 自动生成位域表；功能说明另见官方 RM 与本目录 usage。版权归原厂文档与本 SDK 源码注释。</div>
</main>
</div>
</body>
</html>
"""


def render_reg_page(stem: str, regs: list, meta) -> str:
    title, bases, rm, usage = meta
    rm_link = f'<a href="../rm/{rm}">打开官方 RM 章节</a>' if rm else "（RM 无独立章节，见手册目录）"
    fields_total = sum(len(r["fields"]) for r in regs)
    toc = " ".join(
        f'<a href="#r{r["offset"]:x}">{html.escape(r["name"])}</a>' for r in regs[:80]
    )
    if len(regs) > 80:
        toc += " …"
    blocks = []
    for r in regs:
        rows = []
        for f in sorted(r["fields"].values(), key=lambda x: x["pos"]):
            rows.append(
                "<tr>"
                f"<td><code>{html.escape(f['name'])}</code></td>"
                f"<td>{bit_range(f['pos'], f['len'])}</td>"
                f"<td>{f['len']}</td>"
                f"<td>{html.escape(f['access'] or '-')}</td>"
                f"<td>{html.escape(f['reset'] or '-')}</td>"
                f"<td>{html.escape(f['desc'] or '-')}</td>"
                "</tr>"
            )
        if not rows:
            rows.append("<tr><td colspan='6'>（无解析到位域宏，请对照源码头文件）</td></tr>")
        blocks.append(
            f"""
<section id="r{r['offset']:x}">
  <h4>0x{r['offset']:03X} — {html.escape(r['name'])}</h4>
  <table class="reg">
    <thead><tr><th>字段</th><th>位</th><th>宽度</th><th>访问</th><th>复位</th><th>说明</th></tr></thead>
    <tbody>{''.join(rows)}</tbody>
  </table>
</section>
"""
        )
    body = f"""
<h2>{html.escape(title)}</h2>
<div class="meta">
  <div><strong>头文件</strong>：<code>{html.escape(stem)}_reg.h</code></div>
  <div><strong>基址</strong>：{html.escape(' · '.join(bases))}</div>
  <div><strong>寄存器数</strong>：{len(regs)}　<strong>位域数</strong>：{fields_total}</div>
  <div><strong>M1s 使用</strong>：{html.escape(usage)}</div>
  <div><strong>手册</strong>：{rm_link}</div>
</div>
<p class="toc-inline">{toc}</p>
{''.join(blocks)}
"""
    # sidebar for register pages needs list of peripherals - inject after
    return body, title


def write_usage_pages():
    overview = page_shell(
        "芯片与系统概述",
        "芯片与系统",
        f"""
<h2>BL808 / M1s 系统概述</h2>
<div class="meta">
  BL808：三核（E907 M0 + E902 LP + C906 D0）。M1s Dock 上 Linux 跑在 <strong>C906</strong>，Wi‑Fi/BT/OTA 跑在 <strong>E907</strong>，共享 <strong>64MB UHS PSRAM</strong> 与 16MB Flash。
</div>
<div class="cards">
  <div class="card"><strong>C906 @ 480MHz</strong><span>CPUPLL 480 + DCDC11 1.20V（mm_clk_config）</span></div>
  <div class="card"><strong>E907</strong><span>Wi‑Fi / BT / OTA / 启动 C906</span></div>
  <div class="card"><strong>PSRAM</strong><span>UHS x16 2000Mbps，峰值 4GB/s</span></div>
  <div class="card"><strong>Flash 16MB</strong><span>FW A/B 1MB + media @0x230000</span></div>
</div>
<h3>地址空间要点</h3>
<table class="reg">
<thead><tr><th>区域</th><th>地址</th><th>说明</th></tr></thead>
<tbody>
<tr><td>MCU 外设</td><td>0x2000_0000</td><td>GLB/UART0/DMA0/PDS/HBN/USB/SDH…</td></tr>
<tr><td>MM 外设</td><td>0x3000_0000</td><td>UART3/I2C/ISP/CSI/DPI/PSRAM_UHS…</td></tr>
<tr><td>UHS PSRAM</td><td>0x5000_0000</td><td>64MB；Linux 可用约 49MB</td></tr>
<tr><td>XRAM</td><td>0x4000_0000</td><td>16KB 核间 ring。OCRAM 在 0x2202_0000，ring 不在那里</td></tr>
<tr><td>Flash XIP</td><td>0x5800_0000</td><td>XIP 映射</td></tr>
</tbody>
</table>
<h3>文档结构</h3>
<ul>
  <li><a href="video.html">MIPI CSI、H.264、MJPEG</a> — 摄像头与编码用法</li>
  <li><a href="bus.html">AXI 与总线</a> — 主设备、存储器从设备、寄存器总线</li>
  <li><a href="can.html">CAN / PeliCAN</a> — ISO11898 用法，跑在 E907</li>
  <li><a href="m1s_peripherals.html">M1s 外设使用情况</a> — 本工程实际启用路径</li>
  <li><a href="../registers/index.html">完整寄存器位域表</a> — 由全部 <code>*_reg.h</code> 生成</li>
  <li><a href="../rm/index.html">官方 BL808 参考手册 HTML</a> — 含外设原理与寄存器描述章节</li>
</ul>
""",
        depth=1,
    ).replace(
        render_sidebar("芯片与系统"),
        render_sidebar("芯片与系统").replace('href="index.html"', 'href="../registers/index.html"'),
    )
    # Fix sidebar paths for usage/ (render_sidebar assumes registers/)
    overview = overview.replace('href="../index.html"', 'href="../index.html"')
    overview = overview.replace('href="../usage/overview.html"', 'href="overview.html"')
    overview = overview.replace('href="../usage/m1s_peripherals.html"', 'href="m1s_peripherals.html"')
    overview = overview.replace('href="../usage/video.html"', 'href="video.html"')
    overview = overview.replace('href="../usage/bus.html"', 'href="bus.html"')
    overview = overview.replace('href="../usage/can.html"', 'href="can.html"')
    overview = overview.replace('href="index.html"', 'href="../registers/index.html"')
    (OUT_USAGE / "overview.html").write_text(overview, encoding="utf-8")

    # peripherals usage table from PERIPH_META
    rows = []
    for stem, (title, bases, rm, usage) in PERIPH_META.items():
        reg_href = f"../registers/{stem}.html"
        rm_href = f"../rm/{rm}" if rm else ""
        rm_cell = f'<a href="{rm_href}">RM</a>' if rm else "—"
        rows.append(
            "<tr>"
            f"<td><a href='{reg_href}'>{html.escape(title)}</a></td>"
            f"<td><code>{html.escape(stem)}</code></td>"
            f"<td>{html.escape(' / '.join(bases))}</td>"
            f"<td>{html.escape(usage)}</td>"
            f"<td>{rm_cell}</td>"
            "</tr>"
        )
    peri = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>M1s 外设使用 · BL808</title>
<link rel="stylesheet" href="../assets/common.css">
</head>
<body>
<div class="layout">
<aside class="sidebar">
  <h1>BL808 外设文档</h1>
  <div class="sub">Sipeed M1s / BL808</div>
  <nav>
    <div class="sec">导航</div>
    <a href="../index.html">总览</a>
    <a href="overview.html">芯片与系统</a>
    <a class="active" href="m1s_peripherals.html">M1s 外设使用</a>
    <a href="video.html">CSI / H.264 / MJPEG</a>
    <a href="bus.html">AXI 与总线</a>
    <a href="can.html">CAN / PeliCAN</a>
    <a href="../registers/index.html">寄存器索引</a>
    <a href="../rm/index.html">官方参考手册 (RM)</a>
  </nav>
</aside>
<main class="main">
<h2>M1s 工程中的外设使用情况</h2>
<div class="note">下表结合本 SDK 启动/驱动路径整理。寄存器细节点名称进入位域页；原理与时序读 RM。</div>
<table class="reg">
<thead><tr><th>外设</th><th>头文件 stem</th><th>基址</th><th>本工程用法</th><th>RM</th></tr></thead>
<tbody>
{''.join(rows)}
</tbody>
</table>
<h3>关键软件入口</h3>
<ul>
<li><code>bl808_e907_rtos/.../m1s_boot_d0/src/boot_cpu0.c</code> — C906 时钟/SDH/MIPIPLL/DCDC</li>
<li><code>hal_boot2_custom()</code> — UHS PSRAM 2000Mbps 初始化</li>
<li><code>linux-5.10.4-808/drivers/net/xram_net/</code> — C906↔E907 网络</li>
<li><code>apps/m1s_launcher</code> / <code>m1s_cam_stream</code> — 显示与摄像用户态</li>
<li><a href="video.html">MIPI CSI、H.264、MJPEG 详细用法</a></li>
<li><a href="bus.html">AXI 与总线</a></li>
<li><a href="can.html">CAN / PeliCAN</a></li>
</ul>
<div class="footer">自动生成 · gen_reg_docs.py</div>
</main></div>
</body></html>
"""
    (OUT_USAGE / "m1s_peripherals.html").write_text(peri, encoding="utf-8")


def main():
    OUT_REG.mkdir(parents=True, exist_ok=True)
    OUT_USAGE.mkdir(parents=True, exist_ok=True)

    headers = sorted(REGS_DIR.glob("*_reg.h"))
    index_rows = []
    side_extra = []
    total_regs = total_fields = 0

    for hdr in headers:
        stem = hdr.name.replace("_reg.h", "")
        if stem not in PERIPH_META:
            PERIPH_META[stem] = (
                stem.upper(),
                ["见 bl808.h"],
                None,
                "见驱动/头文件。",
            )
        meta = PERIPH_META[stem]
        regs = parse_reg_header(hdr)
        total_regs += len(regs)
        total_fields += sum(len(r["fields"]) for r in regs)
        body, title = render_reg_page(stem, regs, meta)
        # custom sidebar with peri list
        peri_links = []
        for s2, (t2, *_rest) in PERIPH_META.items():
            if (REGS_DIR / f"{s2}_reg.h").exists():
                cls = ' class="active"' if s2 == stem else ""
                peri_links.append(f'<a href="{s2}.html"{cls}>{html.escape(t2)}</a>')
        sidebar = f"""
<aside class="sidebar">
  <h1>BL808 寄存器</h1>
  <div class="sub">{html.escape(title)}</div>
  <input class="search" placeholder="过滤…" oninput="filterNav(this.value)">
  <nav id="sideNav">
    <div class="sec">导航</div>
    <a href="../index.html">总览</a>
    <a href="../usage/overview.html">芯片与系统</a>
    <a href="../usage/m1s_peripherals.html">M1s 外设使用</a>
    <a href="../usage/bus.html">AXI 与总线</a>
    <a href="../usage/can.html">CAN / PeliCAN</a>
    <a href="index.html">寄存器索引</a>
    <a href="../rm/index.html">官方 RM</a>
    <div class="sec">外设寄存器</div>
    {''.join(peri_links)}
  </nav>
</aside>
<script>
function filterNav(q){{q=(q||'').toLowerCase();document.querySelectorAll('#sideNav a').forEach(a=>{{a.style.display=!q||a.textContent.toLowerCase().includes(q)?'block':'none';}});}}
</script>
"""
        page = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>{html.escape(title)} 寄存器 · BL808</title>
<link rel="stylesheet" href="../assets/common.css">
</head>
<body>
<div class="layout">
{sidebar}
<main class="main">
{body}
<div class="footer">源：<code>{html.escape(hdr.name)}</code> · 生成脚本 tools/gen_reg_docs.py</div>
</main></div></body></html>
"""
        (OUT_REG / f"{stem}.html").write_text(page, encoding="utf-8")
        index_rows.append(
            f"<tr><td><a href='{stem}.html'>{html.escape(meta[0])}</a></td>"
            f"<td><code>{html.escape(stem)}_reg.h</code></td>"
            f"<td>{len(regs)}</td>"
            f"<td>{sum(len(r['fields']) for r in regs)}</td>"
            f"<td>{html.escape(meta[3])}</td></tr>"
        )
        print(f"  {stem}: {len(regs)} regs, {sum(len(r['fields']) for r in regs)} fields")

    # registers index
    idx = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>寄存器索引 · BL808</title>
<link rel="stylesheet" href="../assets/common.css">
</head>
<body>
<div class="layout">
<aside class="sidebar">
  <h1>BL808 寄存器</h1>
  <div class="sub">完整位域表索引</div>
  <nav>
    <div class="sec">导航</div>
    <a href="../index.html">总览</a>
    <a href="../usage/overview.html">芯片与系统</a>
    <a href="../usage/m1s_peripherals.html">M1s 外设使用</a>
    <a href="../usage/bus.html">AXI 与总线</a>
    <a href="../usage/can.html">CAN / PeliCAN</a>
    <a class="active" href="index.html">寄存器索引</a>
    <a href="../rm/index.html">官方 RM</a>
  </nav>
</aside>
<main class="main">
<h2>完整寄存器索引</h2>
<div class="meta">共解析 <strong>{len(headers)}</strong> 个头文件，
<strong>{total_regs}</strong> 个寄存器，
<strong>{total_fields}</strong> 个位域（来自 SDK <code>regs/*_reg.h</code>）。
字段访问属性/复位值优先取结构体注释 <code>/* [bits], r/w, reset */</code>。</div>
<table class="reg">
<thead><tr><th>外设</th><th>头文件</th><th>寄存器数</th><th>位域数</th><th>M1s 说明</th></tr></thead>
<tbody>
{''.join(index_rows)}
</tbody>
</table>
</main></div></body></html>
"""
    (OUT_REG / "index.html").write_text(idx, encoding="utf-8")

    write_usage_pages()

    # root index
    root = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>BL808 外设与寄存器文档</title>
<link rel="stylesheet" href="assets/common.css">
</head>
<body>
<div class="layout">
<aside class="sidebar">
  <h1>BL808 外设文档</h1>
  <div class="sub">Sipeed M1s Linux SDK</div>
  <nav>
    <div class="sec">导航</div>
    <a class="active" href="index.html">总览</a>
    <a href="usage/overview.html">芯片与系统</a>
    <a href="usage/m1s_peripherals.html">M1s 外设使用</a>
    <a href="usage/video.html">CSI / H.264 / MJPEG</a>
    <a href="usage/bus.html">AXI 与总线</a>
    <a href="usage/can.html">CAN / PeliCAN</a>
    <a href="registers/index.html">寄存器索引</a>
    <a href="rm/index.html">官方参考手册 (RM)</a>
  </nav>
</aside>
<main class="main">
<h2>BL808 外设使用与寄存器说明</h2>
<div class="note">
本目录面向 <strong>Sipeed M1s（BL808）</strong>：汇总本 SDK 外设用法，并提供<strong>完整寄存器位域表</strong>（由驱动头文件生成），同时链接官方《BL808 参考手册》HTML（含各外设原理与寄存器章节）。
</div>
<div class="cards">
  <div class="card"><strong><a href="usage/m1s_peripherals.html">外设使用</a></strong><span>本工程启用路径、基址、驱动入口</span></div>
  <div class="card"><strong><a href="registers/index.html">寄存器全集</a></strong><span>{len(headers)} 模块 / {total_regs} 寄存器 / {total_fields} 位域</span></div>
  <div class="card"><strong><a href="rm/index.html">官方 RM</a></strong><span>原理、时序、寄存器描述正文</span></div>
  <div class="card"><strong><a href="usage/video.html">CSI / H.264 / MJPEG</a></strong><span>摄像头、编码 ioctl 与用户态程序</span></div>
  <div class="card"><strong><a href="usage/bus.html">AXI 与总线</a></strong><span>主设备、访存从设备、核间 XRAM</span></div>
  <div class="card"><strong><a href="usage/can.html">CAN / PeliCAN</a></strong><span>ISO11898，经典 CAN 2.0，E907 驱动</span></div>
  <div class="card"><strong><a href="usage/overview.html">系统概述</a></strong><span>三核、时钟、PSRAM、地址图</span></div>
</div>
<h3>如何查阅</h3>
<ol>
<li>先看 <a href="usage/m1s_peripherals.html">M1s 外设使用</a> 确认该模块在工程中的角色；</li>
<li>打开对应 <a href="registers/index.html">寄存器页</a> 查偏移/位域/复位值；</li>
<li>需要波形、状态机、电气说明时进入 <a href="rm/index.html">官方 RM</a> 同名章节。</li>
</ol>
<div class="warn">重新生成寄存器页：<code>python3 docs/BL808/tools/gen_reg_docs.py</code></div>
</main></div>
</body></html>
"""
    (DOC / "index.html").write_text(root, encoding="utf-8")
    print(f"Done: {len(headers)} peripherals, {total_regs} regs, {total_fields} fields -> {DOC}")


if __name__ == "__main__":
    main()
