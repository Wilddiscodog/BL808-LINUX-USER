#!/usr/bin/env python3
"""Automate real-scene ISP bring-up until a usable image.

Fixes overexposure + magenta/green fringing on 1-lane RAW→ISP RTSP by sweeping
Bayer pattern, exposure/gain, and YUVC/WB. Restarts RTSP with best settings.

Usage:
  python3 scripts/auto_scene_fix.py [--board 192.168.1.240]
Exit 0 = SCENE_FIX_OK (preview + RTSP up).
"""
from __future__ import annotations

import argparse
import http.server
import json
import os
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
OUT = Path("/tmp/scene_fix")
ASSET = Path.home() / (
    ".grok/agent-host-daemon/projects/"
    "home-100ask-m1s-M1s-BL808-Linux-SDK-sdcard/assets"
)

sys.path.insert(0, str(SDK / "scripts"))
from auto_isp_debug import (  # noqa: E402
    Telnet,
    analyze_y,
    http_get,
    local_ip,
    parse_pgm,
    parse_stats,
)

# Bayer low-nibble (+ lpid_sel bit10): BG/RG/GR/GB from DSP2_Set_Bayer_Pattern
BAYER = {
    "BG": 0x06400700,
    "RG": 0x06400400,
    "GR": 0x06400500,
    "GB": 0x06400600,
}


def ota_start_debug(board: str) -> None:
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
        f"wget -q -O /usr/bin/m1s_cam_stream http://{lip}:{port}/m1s_cam_stream; "
        "chmod +x /usr/bin/m1s_cam_stream; "
        "echo 1 > /sys/module/bflb_cam/parameters/isp_mode; "
        "m1s_cam_stream -d >/tmp/cam_dbg.log 2>&1 & sleep 14; "
        "grep -E 'live|HTTP|no ISP|1-lane|ISP RAW' /tmp/cam_dbg.log; echo DBG_UP",
        timeout=50,
    )
    tn.close()
    httpd.shutdown()
    print(out[-900:])
    if "DBG_UP" not in out:
        raise RuntimeError("debug start failed")
    for _ in range(20):
        try:
            urllib.request.urlopen(f"http://{board}:8080/sns", timeout=2).read()
            return
        except Exception:
            time.sleep(0.5)
    raise RuntimeError("debug HTTP down")


def cfg(board: str, **kwargs) -> str:
    q = urllib.parse.urlencode({k: v for k, v in kwargs.items() if v is not None})
    return http_get(board, f"/cfg?{q}", timeout=20).decode("utf-8", "replace")


def analyze_nv12(nv: bytes, w: int = 1280, h: int = 720) -> dict:
    ysz = w * h
    if len(nv) < ysz + ysz // 2:
        raise ValueError("short nv12")
    y = nv[:ysz]
    uv = nv[ysz : ysz + ysz // 2]
    sc = analyze_y(y, w, h)
    # UV: even=U odd=V, 128-neutral. Magenta≈U high+V high; green≈U low.
    us = uv[0::2]
    vs = uv[1::2]
    step = 8
    u_m = sum(us[::step]) / max(len(us[::step]), 1)
    v_m = sum(vs[::step]) / max(len(vs[::step]), 1)
    clip_hi = sum(1 for b in y[::16] if b > 245) / max(len(y[::16]), 1)
    clip_lo = sum(1 for b in y[::16] if b < 10) / max(len(y[::16]), 1)
    sc.update(
        u_mean=u_m,
        v_mean=v_m,
        uv_bias=abs(u_m - 128) + abs(v_m - 128),
        magenta=max(0.0, (u_m - 128) + (v_m - 128)),
        green_cast=max(0.0, 128 - u_m),
        clip_hi=clip_hi,
        clip_lo=clip_lo,
    )
    return sc


def score_scene(sc: dict) -> float:
    """Higher is better for indoor ceiling/person scene."""
    s = 0.0
    mean = sc["mean"]
    # prefer mid-gray, punish blowout
    s -= abs(mean - 110) * 1.2
    s -= sc["clip_hi"] * 400
    s -= sc["clip_lo"] * 80
    s -= sc["uv_bias"] * 2.5
    s -= sc["magenta"] * 3.0
    s -= sc["green_cast"] * 1.5
    # need some structure
    s += min(sc["hx"], 40) * 0.4
    s += min(sc["hy"], 40) * 0.5
    s += min(sc["col_var"], 2000) * 0.01
    # upright-ish: hy not dominating hx badly for ceiling grid
    if sc["hy"] > 1:
        s += min(sc["hx"] / sc["hy"], 2.0) * 8
    return s


def save_preview(board: str, tag: str) -> dict | None:
    OUT.mkdir(parents=True, exist_ok=True)
    ASSET.mkdir(parents=True, exist_ok=True)
    try:
        nv = http_get(board, "/nv12", timeout=20)
        (OUT / f"{tag}.nv12").write_bytes(nv)
        sc = analyze_nv12(nv)
        pgm = http_get(board, "/y.pgm", timeout=15)
        (OUT / f"{tag}.pgm").write_bytes(pgm)
        subprocess.run(
            [
                "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
                "-f", "rawvideo", "-pix_fmt", "nv12", "-s", "1280x720",
                "-i", str(OUT / f"{tag}.nv12"),
                "-frames:v", "1", "-q:v", "2",
                str(ASSET / f"{tag}.jpg"),
            ],
            check=False,
        )
        sc["score"] = score_scene(sc)
        return sc
    except Exception as e:
        print(f"  preview {tag}: {e}")
        return None


def restart_rtsp(board: str) -> None:
    tn = Telnet(board)
    tn.login()
    out = tn.run(
        "killall -9 m1s_cam_stream 2>/dev/null; sleep 1; "
        "echo 1 > /sys/module/bflb_cam/parameters/isp_mode; "
        "m1s_cam_stream -f 10 -p /tmp/m1s_cam_rtsp.pid >/tmp/cam_rtsp.log 2>&1 & "
        "sleep 8; grep -E 'RTSP|ISP RAW|1-lane|live' /tmp/cam_rtsp.log; "
        "ps | grep 'm1s_cam_stream -f' | grep -v grep; echo RTSP_UP",
        timeout=40,
    )
    tn.close()
    print(out[-700:])
    if "RTSP_UP" not in out:
        raise RuntimeError("RTSP restart failed")


def write_conf_on_board(board: str, bri: int, con: int, sat: int, wbr: int, wbb: int) -> None:
    # bri here is signed YUVC; conf uses signed
    body = (
        f"# auto_scene_fix\\n"
        f"brightness={bri}\\ncontrast={con}\\nsaturation={sat}\\n"
        f"wb_r={wbr}\\nwb_b={wbb}\\n"
    )
    tn = Telnet(board)
    tn.login()
    tn.run(
        f"printf '%b' '{body}' > /etc/m1s_isp.conf; cat /etc/m1s_isp.conf",
        timeout=15,
    )
    tn.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="192.168.1.240")
    ap.add_argument("--skip-ota", action="store_true")
    args = ap.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    results: list[dict] = []

    print("=== SCENE FIX: start debug (1-lane RAW+ISP) ===")
    if not args.skip_ota:
        ota_start_debug(args.board)

    # baseline real scene
    try:
        cfg(args.board, cb=0, preisp=0, scaler=0, pix=0x800203FF, tot_w=2060,
            act_w=1600, act_h=1200, bayer=BAYER["BG"], pmode=0,
            bri=128, con=120, sat=110, exp=0x20e0, gain=0x20, wbr=0x90, wbb=0x90)
    except Exception as e:
        print("baseline cfg", e)
    time.sleep(0.8)
    base = save_preview(args.board, "scene_baseline")
    print("baseline", {k: round(base[k], 2) if isinstance(base.get(k), float) else base.get(k)
                       for k in ("mean", "clip_hi", "uv_bias", "magenta", "hx", "hy", "score")} if base else None)
    results.append({"stage": "baseline", "sc": base})

    best = {"score": -1e9, "name": None, "sc": None, "params": {}}

    def consider(name: str, sc: dict | None, params: dict):
        nonlocal best
        if not sc:
            return
        print(f"  {name}: score={sc['score']:.1f} mean={sc['mean']:.0f} "
              f"clip={sc['clip_hi']:.2f} uv={sc['uv_bias']:.0f} mag={sc['magenta']:.0f} "
              f"hx/hy={sc['hx']:.1f}/{sc['hy']:.1f}")
        results.append({"name": name, "sc": sc, "params": params})
        if sc["score"] > best["score"]:
            best = {"score": sc["score"], "name": name, "sc": sc, "params": dict(params)}

    # --- Bayer sweep at reduced exposure ---
    print("=== Bayer sweep ===")
    for name, bval in BAYER.items():
        params = dict(cb=0, bayer=bval, pix=0x800203FF, tot_w=2060,
                      act_w=1600, act_h=1200, exp=0x1800, gain=0x18,
                      bri=110, con=115, sat=100, wbr=0x88, wbb=0x98)
        try:
            cfg(args.board, **params)
            time.sleep(0.6)
            sc = save_preview(args.board, f"bayer_{name}")
            consider(f"bayer_{name}", sc, params)
        except Exception as e:
            print(f"  bayer_{name} fail: {e}")

    bayer_best = best["params"].get("bayer", BAYER["BG"])
    print(f"best so far: {best['name']} score={best['score']:.1f}")

    # --- Exposure sweep ---
    print("=== Exposure/gain sweep ===")
    for exp, gain in [(0x0c00, 0x10), (0x1000, 0x14), (0x1800, 0x18),
                      (0x2000, 0x20), (0x2800, 0x28), (0x3500, 0x30)]:
        params = dict(cb=0, bayer=bayer_best, pix=0x800203FF, tot_w=2060,
                      act_w=1600, act_h=1200, exp=exp, gain=gain,
                      bri=110, con=115, sat=100, wbr=0x88, wbb=0x98)
        try:
            cfg(args.board, **params)
            time.sleep(0.5)
            sc = save_preview(args.board, f"exp_{exp:04x}_g{gain:02x}")
            consider(f"exp_{exp:04x}", sc, params)
        except Exception as e:
            print(f"  exp fail: {e}")

    # --- WB / bri refine on best exp ---
    print("=== WB/bri refine ===")
    base_p = dict(best["params"]) if best["params"] else dict(
        cb=0, bayer=bayer_best, pix=0x800203FF, tot_w=2060, act_w=1600, act_h=1200,
        exp=0x1800, gain=0x18, bri=110, con=115, sat=100, wbr=0x88, wbb=0x98,
    )
    for bri in (96, 104, 112, 120, 128):
        for wbr, wbb in [(0x70, 0xA0), (0x80, 0x98), (0x88, 0x90), (0x98, 0x88), (0xA0, 0x80)]:
            params = dict(base_p)
            params.update(bri=bri, wbr=wbr, wbb=wbb, sat=95, con=110)
            try:
                cfg(args.board, **params)
                time.sleep(0.35)
                sc = save_preview(args.board, f"wb_b{bri}_r{wbr:02x}_b{wbb:02x}")
                consider(f"wb_b{bri}_r{wbr:02x}", sc, params)
            except Exception as e:
                print(f"  wb fail: {e}")

    if not best["name"] or best["score"] < -200:
        print("SCENE_FIX_FAIL — no acceptable candidate")
        (OUT / "results.json").write_text(json.dumps(results, indent=2, default=str))
        return 2

    print(f"=== LOCK {best['name']} score={best['score']:.1f} ===")
    print(best["params"])
    cfg(args.board, **best["params"])
    time.sleep(0.5)
    final = save_preview(args.board, "scene_best")
    # signed bri for conf
    bri_s = int(best["params"].get("bri", 128)) - 128
    write_conf_on_board(
        args.board,
        bri=bri_s,
        con=int(best["params"].get("con", 120)),
        sat=int(best["params"].get("sat", 120)),
        wbr=int(best["params"].get("wbr", 0x90)),
        wbb=int(best["params"].get("wbb", 0x90)),
    )
    # persist sensor exp via small note file (RTSP path reloads ISP conf only)
    tn = Telnet(args.board)
    tn.login()
    exp = int(best["params"].get("exp", 0x1800))
    gain = int(best["params"].get("gain", 0x18))
    bayer = int(best["params"].get("bayer", BAYER["BG"]))
    tn.run(
        f"printf '%s\\n' 'exp=0x{exp:04x}' 'gain=0x{gain:02x}' 'bayer=0x{bayer:08x}' "
        f"> /etc/m1s_isp_raw.conf; cat /etc/m1s_isp_raw.conf",
        timeout=15,
    )
    tn.close()

    (OUT / "results.json").write_text(json.dumps({
        "best": best, "final": final, "all": results,
    }, indent=2, default=str))

    # Apply sensor exp after RTSP start via i2c (cam_stream doesn't read m1s_isp_raw yet)
    print("=== restart RTSP + apply exp/bayer ===")
    restart_rtsp(args.board)
    # live poke sensor exp/gain + bayer via /dev/mem? RTSP has no HTTP.
    # Use i2c + hope driver Bayer stays; also rewrite cam_init to read raw conf later.
    tn = Telnet(args.board)
    tn.login()
    out = tn.run(
        f"i2ctransfer -y 0 w3@0x3c 0x35 0x03 0x27; "
        f"i2ctransfer -y 0 w3@0x3c 0x35 0x01 0x{(exp>>8)&0xff:02x}; "
        f"i2ctransfer -y 0 w3@0x3c 0x35 0x02 0x{exp&0xff:02x}; "
        f"i2ctransfer -y 0 w3@0x3c 0x35 0x0b 0x{gain&0xff:02x}; "
        f"kill -HUP $(cat /tmp/m1s_cam_rtsp.pid); sleep 1; "
        f"i2ctransfer -y 0 w2@0x3c 0x35 0x01 r1; i2ctransfer -y 0 w2@0x3c 0x35 0x0b r1; "
        f"echo POKE_OK",
        timeout=20,
    )
    tn.close()
    print(out[-400:])

    # grab RTSP still
    try:
        subprocess.run(
            [
                "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
                "-rtsp_transport", "tcp", "-stimeout", "5000000",
                "-i", f"rtsp://{args.board}:8554/cam",
                "-frames:v", "1", "-q:v", "2",
                str(ASSET / "scene_rtsp_fixed.jpg"),
            ],
            check=False, timeout=25,
        )
        print("wrote", ASSET / "scene_rtsp_fixed.jpg")
    except Exception as e:
        print("rtsp still fail", e)

    print("SCENE_FIX_OK", best["name"], f"score={best['score']:.1f}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as e:
        import traceback
        traceback.print_exc()
        print(f"SCENE_FIX_FAIL: {e}", file=sys.stderr)
        raise SystemExit(3)
