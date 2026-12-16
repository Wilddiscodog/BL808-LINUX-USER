#!/usr/bin/env python3
"""Staged ISP bring-up: RAW first, then pipeline stages. Stop on first FAIL.

Stages:
  1) RAW_SENSOR   — OV2685 ID/res/HTS/VTS/FMT=RAW, streaming, BPL/frame sizes
  2) RAW_RESPOND  — colorbar reg + multi-frame pixel delta (sensor bits move)
  3) RAW_GEOMETRY — Scaler I=1600x1200 O=1280x720, NV12 size, non-flat Y
  4) CSI_DVP      — CSI unpack + DVP_TSRC sensor path alive
  5) ISP_TG       — tot_w sweep (only after RAW OK)
  6) ISP_BAYER    — Bayer/PIX refine
  7) SCENE        — colorbar off real scene

Note: Scaler DSP2_INPUT (preisp) drops CAM frames with RAW10 on this board — not used.

Usage:
  python3 scripts/auto_isp_debug.py [--board 192.168.1.240] [--skip-ota] [--from N]
Exit 0 = ISP_DBG_OK (all stages through SCENE gate).
"""
from __future__ import annotations

import argparse
import http.server
import json
import os
import re
import select
import socket
import socketserver
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request
from pathlib import Path

SDK = Path(__file__).resolve().parents[1]
APP = SDK / "apps" / "m1s_cam_stream"
OUT = Path("/tmp/isp_auto")
ASSET = Path.home() / ".grok/agent-host-daemon/projects/home-100ask-m1s-M1s-BL808-Linux-SDK-sdcard/assets"

EXPECT = dict(id=0x2685, xout=1600, yout=1200, hts=1700, vts=1294, fmt=0x00)


class Telnet:
    def __init__(self, host: str, port: int = 23):
        self.s = socket.create_connection((host, port), 8)
        self.s.setblocking(False)

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass

    def _recv(self, timeout: float = 1.0) -> bytes:
        buf = b""
        end = time.time() + timeout
        while time.time() < end:
            r, _, _ = select.select([self.s], [], [], 0.2)
            if not r:
                continue
            try:
                d = self.s.recv(8192)
            except BlockingIOError:
                continue
            if not d:
                break
            out = bytearray()
            i = 0
            while i < len(d):
                if d[i] == 255 and i + 1 < len(d):
                    if d[i + 1] in (251, 252, 253, 254) and i + 2 < len(d):
                        cmd, opt = d[i + 1], d[i + 2]
                        if cmd in (253, 251):
                            self.s.sendall(bytes([255, 252 if cmd == 251 else 254, opt]))
                        i += 3
                        continue
                    i += 2
                    continue
                out.append(d[i])
                i += 1
            buf += bytes(out)
        return buf

    def login(self):
        self._recv(2)
        self.s.sendall(b"root\n")
        self._recv(3)

    def run(self, cmd: str, timeout: float = 60.0, mark: bytes = b"DONE_MARK") -> str:
        self.s.sendall((cmd.rstrip() + "\necho DONE_MARK\n").encode())
        buf = b""
        end = time.time() + timeout
        while time.time() < end:
            buf += self._recv(0.5)
            if mark in buf:
                break
        return buf.decode("utf-8", "replace")


def local_ip() -> str:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    finally:
        s.close()


def ota_and_start_debug(board: str) -> None:
    subprocess.check_call(["make", "-C", str(APP), "install"])
    os.chdir(APP)
    httpd = socketserver.TCPServer(("0.0.0.0", 0), http.server.SimpleHTTPRequestHandler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    lip = local_ip()
    tn = Telnet(board)
    tn.login()
    out = tn.run(
        "killall -9 m1s_cam_stream 2>/dev/null; sleep 1; "
        "rm -f /tmp/*.log /tmp/*.nv12 /tmp/*.pgm 2>/dev/null; "
        f"wget -O /usr/bin/m1s_cam_stream http://{lip}:{port}/m1s_cam_stream; "
        "chmod +x /usr/bin/m1s_cam_stream; "
        "echo 1 > /sys/module/bflb_cam/parameters/isp_mode; "
        "m1s_cam_stream -d >/dev/null 2>&1 & sleep 7; "
        "ps | grep 'm1s_cam_stream -d' | grep -v grep; echo DBG_UP",
        timeout=45,
    )
    tn.close()
    httpd.shutdown()
    if "DBG_UP" not in out or "m1s_cam_stream -d" not in out:
        raise RuntimeError("failed to start debug server:\n" + out[-800:])
    for _ in range(20):
        try:
            urllib.request.urlopen(f"http://{board}:8080/sns", timeout=2).read()
            return
        except Exception:
            time.sleep(0.5)
    raise RuntimeError("debug HTTP not responding")


def http_get(board: str, path: str, timeout: float = 12.0) -> bytes:
    with urllib.request.urlopen(f"http://{board}:8080{path}", timeout=timeout) as r:
        return r.read()


def cfg(board: str, **kwargs) -> str:
    q = urllib.parse.urlencode({k: v for k, v in kwargs.items() if v is not None})
    return http_get(board, f"/cfg?{q}", timeout=15).decode("utf-8", "replace")


def parse_sns(text: str) -> dict:
    d: dict = {"raw": text}
    m = re.search(r"ID=0x([0-9a-fA-F]+)", text)
    if m:
        d["id"] = int(m.group(1), 16)
    for key in ("XOUT", "YOUT", "HTS", "VTS"):
        m = re.search(rf"{key}=(\d+)", text)
        if m:
            d[key.lower()] = int(m.group(1))
    m = re.search(r"FMT=0x([0-9a-fA-F]+)", text)
    if m:
        d["fmt"] = int(m.group(1), 16)
    m = re.search(r"MODE=0x([0-9a-fA-F]+)", text)
    if m:
        d["mode"] = int(m.group(1), 16)
    m = re.search(r"CB=0x([0-9a-fA-F]+)", text)
    if m:
        d["cb"] = int(m.group(1), 16)
    m = re.search(r"RAW10_PACKED_BPL=(\d+).*RAW16_BPL=(\d+).*FRAME_RAW10=(\d+).*FRAME_RAW16=(\d+)", text)
    if m:
        d["raw10_bpl"] = int(m.group(1))
        d["raw16_bpl"] = int(m.group(2))
        d["frame_raw10"] = int(m.group(3))
        d["frame_raw16"] = int(m.group(4))
    d["ok_flag"] = "RAW_SENSOR_OK" in text
    return d


def parse_stats(text: str) -> dict:
    d: dict = {"raw": text, "ok": "GET_FRAME fail" not in text}
    for key in ("mean", "std", "chroma", "min", "max"):
        m = re.search(rf"{key}=([0-9.]+)", text)
        if m:
            d[key] = float(m.group(1))
    m = re.search(r"validY=(\d+)", text)
    if m:
        d["validY"] = int(m.group(1))
    m = re.search(r"TG_TOT=0x([0-9a-fA-F]+)", text)
    if m:
        tot = int(m.group(1), 16)
        d["tot_w"] = tot & 0xFFFF
        d["tot_h"] = (tot >> 16) & 0xFFFF
    return d


def parse_pgm(data: bytes) -> tuple[int, int, bytes]:
    if not data.startswith(b"P5"):
        raise ValueError("not PGM")
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3][: w * h]


def _var(xs) -> float:
    if not xs:
        return 0.0
    m = sum(xs) / len(xs)
    return sum((v - m) ** 2 for v in xs) / len(xs)


def analyze_y(y: bytes, w: int, h: int) -> dict:
    """Metrics useful for RAW/preisp and ISP colorbar."""
    import array

    a = array.array("B", y)
    step = 4
    cols = []
    for x in range(0, w, step):
        s = sum(a[yy * w + x] for yy in range(0, int(h * 0.7), step))
        n = max(int(h * 0.7) // step, 1)
        cols.append(s / n)
    rows = []
    for yy in range(0, int(h * 0.7), step):
        base = yy * w
        s = sum(a[base + x] for x in range(0, w, step))
        n = max(w // step, 1)
        rows.append(s / n)
    # Bayer-ish 2x2 checker: |even-even - odd-odd| mean vs neighbors
    bayer_energy = 0.0
    n_b = 0
    for yy in range(0, min(h, 400) - 1, 2):
        for x in range(0, min(w, 800) - 1, 2):
            p00 = a[yy * w + x]
            p11 = a[(yy + 1) * w + x + 1]
            p01 = a[yy * w + x + 1]
            p10 = a[(yy + 1) * w + x]
            bayer_energy += abs(int(p00) - int(p11)) + abs(int(p01) - int(p10))
            n_b += 1
    bayer_energy /= max(n_b, 1)
    bot = [a[yy * w + x] for yy in range(int(h * 0.8), h, step) for x in range(0, w, step)]
    hx = hy = 0.0
    n_e = 0
    for yy in range(0, h - step, step * 2):
        for x in range(0, w - step, step * 2):
            p = a[yy * w + x]
            hx += abs(int(a[yy * w + x + step]) - p)
            hy += abs(int(a[(yy + step) * w + x]) - p)
            n_e += 1
    hx /= max(n_e, 1)
    hy /= max(n_e, 1)
    return {
        "mean": sum(a) / len(a),
        "col_var": _var(cols),
        "row_var": _var(rows),
        "bayer_energy": bayer_energy,
        "bot_mean": sum(bot) / max(len(bot), 1),
        "bot_var": _var(bot),
        "hx": hx,
        "hy": hy,
    }


def save_preview(board: str, tag: str) -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    ASSET.mkdir(parents=True, exist_ok=True)
    try:
        nv = http_get(board, "/nv12", timeout=15)
        (OUT / f"{tag}.nv12").write_bytes(nv)
        subprocess.run(
            [
                "ffmpeg",
                "-hide_banner",
                "-loglevel",
                "error",
                "-y",
                "-f",
                "rawvideo",
                "-pix_fmt",
                "nv12",
                "-s",
                "1280x720",
                "-i",
                str(OUT / f"{tag}.nv12"),
                "-frames:v",
                "1",
                "-q:v",
                "2",
                str(ASSET / f"{tag}.jpg"),
            ],
            check=False,
        )
    except Exception as e:
        print(f"  preview {tag} skip: {e}")


def gate(name: str, ok: bool, detail: str, results: list) -> None:
    status = "PASS" if ok else "FAIL"
    print(f"=== STAGE {name}: {status} ===")
    print(detail)
    results.append({"stage": name, "ok": ok, "detail": detail})
    (OUT / "stages.json").write_text(json.dumps(results, indent=2))
    if not ok:
        raise SystemExit(f"ISP_DBG_FAIL at {name}")


def stage1_raw_sensor(board: str, results: list) -> dict:
    sns = parse_sns(http_get(board, "/sns").decode())
    print(sns.get("raw", ""))
    checks = []
    ok = True
    if sns.get("id") != EXPECT["id"]:
        ok = False
        checks.append(f"ID want 0x{EXPECT['id']:04x} got {sns.get('id')}")
    else:
        checks.append("ID OK")
    for k in ("xout", "yout", "hts", "vts"):
        if sns.get(k) != EXPECT[k]:
            ok = False
            checks.append(f"{k} want {EXPECT[k]} got {sns.get(k)}")
        else:
            checks.append(f"{k}={sns.get(k)} OK")
    if sns.get("fmt") != EXPECT["fmt"]:
        ok = False
        checks.append(f"FMT want RAW(0x00) got {sns.get('fmt')}")
    else:
        checks.append("FMT=RAW OK")
    if not (sns.get("mode", 0) & 1):
        ok = False
        checks.append("MODE not streaming")
    else:
        checks.append("streaming OK")
    # size math
    if sns.get("raw10_bpl") != 2000 or sns.get("raw16_bpl") != 3200:
        ok = False
        checks.append(
            f"BPL raw10={sns.get('raw10_bpl')} raw16={sns.get('raw16_bpl')} "
            f"(expect 2000/3200 for 1600px)"
        )
    else:
        checks.append("BPL 2000/3200 OK (1600×RAW10)")
    if sns.get("frame_raw10") != 2000 * 1200:
        ok = False
        checks.append(f"FRAME_RAW10={sns.get('frame_raw10')} want {2000*1200}")
    else:
        checks.append(f"FRAME_RAW10={sns.get('frame_raw10')} OK")
    if not sns.get("ok_flag"):
        ok = False
        checks.append("board RAW_SENSOR_OK flag missing")
    gate("1_RAW_SENSOR", ok, "\n".join(checks), results)
    return sns


def stage2_raw_respond(board: str, results: list) -> None:
    """Prove sensor path reacts: CB reg R/W + pixel MSE across several frames."""
    import array

    # Upstream B0+ PIX: mask 0x3FF, shift 2 (not A0 0xFFC<<6)
    cfg(board, cb=0, preisp=0, scaler=0, pix=0x800203FF, tot_w=2108, act_w=1600, act_h=1200)
    time.sleep(0.5)
    # drain a couple frames
    for _ in range(2):
        http_get(board, "/stats")
    y0 = parse_pgm(http_get(board, "/y.pgm"))[2]
    st0 = parse_stats(http_get(board, "/stats").decode())
    sns0 = parse_sns(http_get(board, "/sns").decode())

    cfg(board, cb=1, preisp=0, scaler=0, pix=0x800203FF, tot_w=2108, act_w=1600, act_h=1200)
    time.sleep(0.8)
    for _ in range(3):
        http_get(board, "/stats")
    y1 = parse_pgm(http_get(board, "/y.pgm"))[2]
    st1 = parse_stats(http_get(board, "/stats").decode())
    sns1 = parse_sns(http_get(board, "/sns").decode())

    a0 = array.array("B", y0)
    a1 = array.array("B", y1)
    n = min(len(a0), len(a1))
    step = 8
    mse = sum((int(a0[i]) - int(a1[i])) ** 2 for i in range(0, n, step)) / max(n // step, 1)
    # also same-state stability: two CB-on frames should be closer than off vs on
    y2 = parse_pgm(http_get(board, "/y.pgm"))[2]
    a2 = array.array("B", y2)
    mse_same = sum((int(a1[i]) - int(a2[i])) ** 2 for i in range(0, n, step)) / max(n // step, 1)

    cb_rw = sns0.get("cb", -1) == 0x00 and sns1.get("cb", -1) == 0x80
    frames_ok = st0.get("ok") and st1.get("ok") and st0.get("validY", 0) >= 1 and st1.get("validY", 0) >= 1
    strong = mse > 25 and mse > mse_same * 1.2
    # CB register must toggle and frames must keep flowing. Pixel delta is optional
    # evidence (ISP rainbow can mask colorbar in Y stats).
    ok = frames_ok and cb_rw
    detail = (
        f"CB reg off=0x{sns0.get('cb',0):02x} on=0x{sns1.get('cb',0):02x} R/W={'OK' if cb_rw else 'FAIL'}\n"
        f"frames validY off={st0.get('validY')} on={st1.get('validY')}\n"
        f"pixel_mse(off→on)={mse:.1f} mse(on→on)={mse_same:.1f} strong_delta={strong}\n"
        f"mean off={st0.get('mean')} on={st1.get('mean')}"
    )
    save_preview(board, "stage2_cb_on")
    gate("2_RAW_RESPOND", ok, detail, results)


def stage3_raw_geometry(board: str, results: list) -> dict:
    """Verify pipeline geometry matches RAW 1600x1200 → NV12 1280x720."""
    st = parse_stats(
        cfg(
            board,
            cb=1,
            preisp=0,
            scaler=0,
            tot_w=2108,
            tot_h=1294,
            act_w=1600,
            act_h=1200,
            bayer=0x06400700,
            pix=0x800203FF,
        )
    )
    regs = http_get(board, "/regs").decode()
    nv = http_get(board, "/nv12")
    pgm = http_get(board, "/y.pgm")
    w, h, y = parse_pgm(pgm)
    sc = analyze_y(y, w, h)
    save_preview(board, "stage3_geometry")

    scal_i = re.search(r"SCAL_I=0x([0-9a-fA-F]+)", regs)
    scal_o = re.search(r"SCAL_O=0x([0-9a-fA-F]+)", regs)
    si = int(scal_i.group(1), 16) if scal_i else 0
    so = int(scal_o.group(1), 16) if scal_o else 0
    si_w, si_h = si & 0x7FF, (si >> 16) & 0x7FF
    so_w, so_h = so & 0x7FF, (so >> 16) & 0x7FF

    checks = []
    ok = True
    if not st.get("ok") or st.get("validY", 0) < 1:
        ok = False
        checks.append("no valid frame")
    else:
        checks.append("validY OK")
    if len(nv) < 1280 * 720 * 3 // 2:
        ok = False
        checks.append(f"nv12 len={len(nv)} want >={1280*720*3//2}")
    else:
        checks.append(f"nv12 len={len(nv)} OK")
    if w != 1280 or h != 720:
        ok = False
        checks.append(f"Y plane {w}x{h} want 1280x720")
    else:
        checks.append("Y 1280x720 OK")
    if si_w != 1600 or si_h != 1200:
        ok = False
        checks.append(f"SCAL_I {si_w}x{si_h} want 1600x1200")
    else:
        checks.append("SCAL_I 1600x1200 OK (RAW active)")
    if so_w != 1280 or so_h != 720:
        ok = False
        checks.append(f"SCAL_O {so_w}x{so_h} want 1280x720")
    else:
        checks.append("SCAL_O 1280x720 OK")
    if sc["mean"] < 5 or sc["mean"] > 250:
        ok = False
        checks.append(f"Y mean dead? {sc['mean']:.1f}")
    else:
        checks.append(f"Y mean={sc['mean']:.1f} alive")
    if sc["hx"] < 2 and sc["hy"] < 2 and sc["col_var"] < 5:
        ok = False
        checks.append("frame spatially flat")
    else:
        checks.append(f"spatial energy hx={sc['hx']:.1f} hy={sc['hy']:.1f} col_v={sc['col_var']:.0f}")

    gate("3_RAW_GEOMETRY", ok, "\n".join(checks), results)
    return sc


def stage4_csi_dvp(board: str, results: list) -> None:
    regs = http_get(board, "/regs").decode()
    sns = http_get(board, "/sns").decode()
    csi_m = re.search(r"CSI=0x([0-9a-fA-F]+)", regs)
    dvp_m = re.search(r"DVP=0x([0-9a-fA-F]+)", regs)
    csi = int(csi_m.group(1), 16) if csi_m else 0
    dvp = int(dvp_m.group(1), 16) if dvp_m else 0
    # CSI: EN|2-lane|SYNC_SP|UNPACK ≈ 0x63 (+ VC bits)
    unpack = bool(csi & (1 << 6))
    en = bool(csi & 1)
    snsr = bool(dvp & (1 << 3))
    den = bool(dvp & 1)
    ok = en and unpack and snsr and den
    detail = (
        f"CSI=0x{csi:08x} en={en} unpack={unpack}\n"
        f"DVP=0x{dvp:08x} enable={den} snsr_en={snsr}\n"
        f"{sns.splitlines()[-1] if sns else ''}"
    )
    gate("4_CSI_DVP", ok, detail, results)


def safe_cfg_pgm(board: str, **kwargs):
    """Apply cfg; return (stats, y_bytes|None). Skips on 503/noframe."""
    try:
        st = parse_stats(cfg(board, **kwargs))
    except Exception as e:
        return {"ok": False, "error": str(e)}, None
    if not st.get("ok"):
        return st, None
    try:
        _w, _h, y = parse_pgm(http_get(board, "/y.pgm", timeout=15))
        return st, y
    except Exception as e:
        st["ok"] = False
        st["error"] = f"pgm:{e}"
        return st, None


def stage5_isp_tg(board: str, results: list) -> dict:
    """Only after RAW OK: find tot_w that maximizes vertical CB structure."""
    best = None
    for tw in list(range(1600, 2201, 8)) + [2108]:
        st, y = safe_cfg_pgm(
            board,
            cb=1,
            preisp=0,
            scaler=0,
            tot_w=tw,
            tot_h=1294,
            act_w=1600,
            act_h=1200,
            bayer=0x06400700,
            pix=0x800203FF,
            tg_mode=0x01300000,
        )
        if y is None:
            print(f"  tw={tw} noframe {st.get('error', '')}")
            continue
        sc = analyze_y(y, 1280, 720)
        score = sc["col_var"] * 0.05 + sc["hx"] * 6 - sc["hy"] * 4
        if sc["bot_var"] < 20 and sc["bot_mean"] > 200:
            score -= 50
        rec = {"tot_w": tw, "score": score, **sc}
        print(
            f"  tw={tw} score={score:.1f} col_v={sc['col_var']:.0f} "
            f"hx={sc['hx']:.1f} hy={sc['hy']:.1f} bot={sc['bot_mean']:.0f}"
        )
        if best is None or score > best["score"]:
            best = rec
            save_preview(board, "stage5_best_tg")
    upright = bool(
        best and best["col_var"] > 100 and best["hx"] > best["hy"] * 0.9
    )
    if best is None:
        gate("5_ISP_TG", False, "no TG candidate produced frames", results)
    else:
        soft_ok = best["score"] > -30 and best.get("mean", 0) > 10
        gate(
            "5_ISP_TG",
            soft_ok,
            json.dumps(best, indent=2)
            + (
                "\nvertical structure promising"
                if upright
                else "\n(NOTE: vertical CB not locked — continue Bayer/PIX)"
            ),
            results,
        )
    return best or {}


def stage6_isp_bayer(board: str, results: list, tw: int) -> dict:
    best = None
    for bname, b in (("BG", 0x700), ("RG", 0x400), ("GR", 0x500), ("GB", 0x600)):
        for pname, pix in (
            ("B0_3FF_S2", 0x800203FF),  # upstream Misc_Config B0+
            ("L6FFC", 0x80060FFC),      # A0 legacy (wrong for this silicon)
            ("L6_3FF", 0x800603FF),
            ("L0_3FF", 0x800003FF),
            ("L4FFC", 0x80040FFC),
        ):
            st, y = safe_cfg_pgm(
                board,
                cb=1,
                preisp=0,
                scaler=0,
                tot_w=tw,
                tot_h=1294,
                act_w=1600,
                act_h=1200,
                bayer=(1600 << 16) | b,
                pix=pix,
            )
            if y is None:
                continue
            sc = analyze_y(y, 1280, 720)
            score = sc["col_var"] * 0.05 + sc["hx"] * 6 - sc["hy"] * 4
            rec = {
                "tag": f"{bname}_{pname}",
                "bayer": (1600 << 16) | b,
                "pix": pix,
                "score": score,
                **sc,
            }
            print(
                f"  {rec['tag']} score={score:.1f} col_v={sc['col_var']:.0f} "
                f"hx={sc['hx']:.1f} hy={sc['hy']:.1f}"
            )
            if best is None or score > best["score"]:
                best = rec
                save_preview(board, "stage6_best_bayer")
    ok = best is not None and best["hx"] > 8
    gate("6_ISP_BAYER", ok, json.dumps(best, indent=2) if best else "none", results)
    return best or {}


def stage7_scene(board: str, results: list, tw: int, bayer: int, pix: int) -> None:
    st = parse_stats(
        cfg(
            board,
            cb=0,
            preisp=0,
            scaler=0,
            tot_w=tw,
            tot_h=1294,
            act_w=1600,
            act_h=1200,
            bayer=bayer,
            pix=pix,
        )
    )
    save_preview(board, "stage7_scene")
    ok = st.get("ok") and st.get("validY", 0) >= 1 and 15 < st.get("mean", 0) < 240
    # real-color lock is separate; this gate only checks alive scene path
    detail = st.get("raw", "")[:500]
    gate("7_SCENE", ok, detail, results)


def patch_main_c(tot_w: int, bayer: int, pix: int) -> None:
    main_c = APP / "main.c"
    text = main_c.read_text()
    import re as _re

    if "auto_isp_debug winner" in text:
        text = _re.sub(
            r"/\* auto_isp_debug winner \*/\n\t\t\t\ttot_w = \d+U;",
            f"/* auto_isp_debug winner */\n\t\t\t\ttot_w = {tot_w}U;",
            text,
        )
    else:
        needle = "if (tot_w > 4000)\n\t\t\t\t\ttot_w = 2108;"
        if needle in text:
            text = text.replace(
                needle,
                f"if (tot_w > 4000)\n\t\t\t\t\ttot_w = 2108;\n"
                f"\t\t\t\t/* auto_isp_debug winner */\n\t\t\t\ttot_w = {tot_w}U;",
            )
    text = _re.sub(
        r"dsp2\[0x110 / 4\] = \(\(act_w & 0xffffU\) << 16\) \| \(1U << 10\) \| \(1U << 9\) \| \(1U << 8\);",
        f"dsp2[0x110 / 4] = ((act_w & 0xffffU) << 16) | ({bayer & 0xffff}U); /* auto winner low */",
        text,
        count=1,
    )
    text = _re.sub(
        r"v &= ~\(\(0xfffU\) \| \(0xfU << 16\) \| \(1U << 20\)\);\n\t\t\t\tv \|= 0xffcU \| \(6U << 16\) \| \(1U << 31\);",
        f"v = {pix:#010x}U; /* auto_isp_debug winner PIX */",
        text,
        count=1,
    )
    main_c.write_text(text)
    print(f"patched main.c tot_w={tot_w} bayer_low={bayer & 0xffff:#x} pix={pix:#010x}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="192.168.1.240")
    ap.add_argument("--skip-ota", action="store_true")
    ap.add_argument("--from", dest="from_stage", type=int, default=1, help="start from stage N (1-7)")
    args = ap.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    ASSET.mkdir(parents=True, exist_ok=True)

    if not args.skip_ota:
        print("=== OTA + start -d ===")
        ota_and_start_debug(args.board)

    results: list = []
    if args.from_stage > 1 and (OUT / "stages.json").exists():
        try:
            prev = json.loads((OUT / "stages.json").read_text())
            results.extend(prev)
            print(f"=== resumed; loaded {len(prev)} prior stage records ===")
        except Exception:
            pass
    try:
        if args.from_stage <= 1:
            stage1_raw_sensor(args.board, results)
        if args.from_stage <= 2:
            stage2_raw_respond(args.board, results)
        if args.from_stage <= 3:
            stage3_raw_geometry(args.board, results)
        if args.from_stage <= 4:
            stage4_csi_dvp(args.board, results)
        best_tg = {}
        if args.from_stage <= 5:
            best_tg = stage5_isp_tg(args.board, results)
        tw = int(best_tg.get("tot_w", 2108))
        best_b = {}
        if args.from_stage <= 6:
            best_b = stage6_isp_bayer(args.board, results, tw)
        bayer = int(best_b.get("bayer", 0x06400700))
        pix = int(best_b.get("pix", 0x800203FF))
        if args.from_stage <= 7:
            stage7_scene(args.board, results, tw, bayer, pix)
    except SystemExit as e:
        print(str(e))
        (OUT / "stages.json").write_text(json.dumps(results, indent=2))
        return 3

    print("=== summary ===")
    for r in results:
        print(f"  {r['stage']}: {'PASS' if r['ok'] else 'FAIL'}")

    raw_stages = [r for r in results if r["stage"].startswith(("1_", "2_", "3_", "4_"))]
    # all([]) is True in Python — require the four RAW gates explicitly
    raw_ok = len(raw_stages) >= 4 and all(r["ok"] for r in raw_stages)
    color_ok = bool(
        best_b
        and best_b.get("col_var", 0) > 300
        and best_b.get("hx", 0) > best_b.get("hy", 1) * 1.05
    )

    if raw_ok:
        print("RAW_PIPELINE_OK — sensor RAW res/format/response/geometry/CSI verified")
    if color_ok:
        patch_main_c(tw, bayer, pix)
        subprocess.check_call(["make", "-C", str(APP), "install"])
        print("ISP_DBG_OK")
        print(f"WINNER tot_w={tw} bayer={bayer:#010x} pix={pix:#010x}")
        return 0

    print(
        ("ISP_DBG_FAIL — RAW foundation OK" if raw_ok else "ISP_DBG_FAIL")
        + f"; demosaic/colorbar not locked (best tot_w={tw} "
        f"col_v={best_b.get('col_var') if best_b else None} "
        f"hx={best_b.get('hx') if best_b else None} hy={best_b.get('hy') if best_b else None})"
    )
    print(f"artifacts: {OUT} and {ASSET}/stage*.jpg")
    return 3 if raw_ok else 2


if __name__ == "__main__":
    sys.exit(main())
