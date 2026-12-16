#!/usr/bin/env python3
"""1-lane MIPI + low-res RAW bring-up automation.

Goal: OV2685 1-lane (0x3018=0x44) @ 800x600, dump frames, score CSI shear
(hx vs hy on sensor colorbar). ISP path is the capture vehicle; optional
preisp=1 tried for RAW-ish Scaler DSP2_INPUT (may drop frames on this board).

Usage:
  python3 scripts/auto_raw_1lane.py [--board 192.168.1.240] [--skip-ota] [--keep]
Exit 0 = RAW_1LANE_OK (frames + upright-ish CB: hx >= hy*1.05 and hx>=6).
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
OUT = Path("/tmp/raw_1lane")
ASSET = Path.home() / (
    ".grok/agent-host-daemon/projects/"
    "home-100ask-m1s-M1s-BL808-Linux-SDK-sdcard/assets"
)

# Reuse analysis helpers from auto_isp_debug
sys.path.insert(0, str(SDK / "scripts"))
from auto_isp_debug import (  # noqa: E402
    Telnet,
    analyze_y,
    http_get,
    local_ip,
    parse_pgm,
    parse_sns,
    parse_stats,
)


def ota_and_start(board: str, lanes: int, sns: str) -> None:
    subprocess.check_call(["make", "-C", str(APP), "install"])
    os.chdir(APP)
    httpd = socketserver.TCPServer(("0.0.0.0", 0), http.server.SimpleHTTPRequestHandler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    lip = local_ip()
    flags = "-d"
    if lanes == 1:
        flags += " -L"
        # Only pass -S when not full-res (app defaults to 1600x1200).
        if sns and sns.lower() not in ("1600x1200", "1600X1200"):
            flags += f" -S {sns}"
    tn = Telnet(board)
    tn.login()
    out = tn.run(
        "killall -9 m1s_cam_stream 2>/dev/null; sleep 1; "
        "rm -f /tmp/*.log /tmp/*.nv12 /tmp/*.pgm 2>/dev/null; "
        f"wget -O /usr/bin/m1s_cam_stream http://{lip}:{port}/m1s_cam_stream; "
        "chmod +x /usr/bin/m1s_cam_stream; "
        "echo 1 > /sys/module/bflb_cam/parameters/isp_mode; "
        f"m1s_cam_stream {flags} >/tmp/cam_1lane.log 2>&1 & sleep 12; "
        "ps | grep m1s_cam_stream | grep -v grep; "
        "head -n 50 /tmp/cam_1lane.log; echo DBG_UP",
        timeout=60,
    )
    tn.close()
    httpd.shutdown()
    print(out[-1200:])
    if "DBG_UP" not in out or "m1s_cam_stream" not in out:
        raise RuntimeError("failed to start 1-lane debug:\n" + out[-800:])
    for _ in range(25):
        try:
            urllib.request.urlopen(f"http://{board}:8080/sns", timeout=2).read()
            return
        except Exception:
            time.sleep(0.5)
    raise RuntimeError("debug HTTP not responding after 1-lane start")


def cfg(board: str, **kwargs) -> str:
    q = urllib.parse.urlencode({k: v for k, v in kwargs.items() if v is not None})
    return http_get(board, f"/cfg?{q}", timeout=20).decode("utf-8", "replace")


def save_frame(board: str, tag: str, size: str = "1280x720") -> dict | None:
    OUT.mkdir(parents=True, exist_ok=True)
    ASSET.mkdir(parents=True, exist_ok=True)
    try:
        pgm = http_get(board, "/y.pgm", timeout=20)
        (OUT / f"{tag}.pgm").write_bytes(pgm)
        w, h, y = parse_pgm(pgm)
        sc = analyze_y(y, w, h)
        nv = http_get(board, "/nv12", timeout=20)
        (OUT / f"{tag}.nv12").write_bytes(nv)
        subprocess.run(
            [
                "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
                "-f", "rawvideo", "-pix_fmt", "nv12", "-s", size,
                "-i", str(OUT / f"{tag}.nv12"),
                "-frames:v", "1", "-q:v", "2",
                str(ASSET / f"{tag}.jpg"),
            ],
            check=False,
        )
        sc["w"], sc["h"] = w, h
        return sc
    except Exception as e:
        print(f"  save_frame {tag}: {e}")
        return None


def restore_2lane(board: str) -> None:
    """Leave board on known-good 2-lane debug so interactive work continues."""
    tn = Telnet(board)
    tn.login()
    tn.run(
        "killall -9 m1s_cam_stream 2>/dev/null; sleep 1; "
        "m1s_cam_stream -d >/dev/null 2>&1 & sleep 5; "
        "ps | grep 'm1s_cam_stream' | grep -v grep; echo RESTORED",
        timeout=30,
    )
    tn.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="192.168.1.240")
    ap.add_argument("--skip-ota", action="store_true")
    ap.add_argument("--keep", action="store_true", help="do not restore 2-lane")
    ap.add_argument(
        "--sns",
        default="1600x1200",
        help="sensor size with -L (800x600 binning still no CAM frames; use 1600x1200)",
    )
    args = ap.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    results: list[dict] = []

    want_w, want_h = map(int, args.sns.lower().split("x"))

    print(f"=== RAW 1-lane test board={args.board} sns={args.sns} ===")
    if not args.skip_ota:
        ota_and_start(args.board, lanes=1, sns=args.sns)
    else:
        # assume already running; just probe
        http_get(args.board, "/sns", timeout=5)

    # --- Gate 1: sensor + lane programming ---
    sns = parse_sns(http_get(args.board, "/sns").decode())
    print(sns.get("raw", "")[:900])
    lane_hex = None
    m3018 = re.search(r"LANES?=0x([0-9a-fA-F]+)", sns.get("raw", ""), re.I)
    if m3018:
        lane_hex = int(m3018.group(1), 16)

    g1_ok = (
        sns.get("id") == 0x2685
        and sns.get("xout") == want_w
        and sns.get("yout") == want_h
        and sns.get("fmt") == 0x00
        and (lane_hex is None or lane_hex == 0x44)
    )
    detail = (
        f"id={sns.get('id')} xout={sns.get('xout')} yout={sns.get('yout')} "
        f"fmt={sns.get('fmt')} lane3018={lane_hex}"
    )
    results.append({"stage": "1_SENSOR_1LANE", "ok": g1_ok, "detail": detail})
    print(f"=== STAGE 1_SENSOR_1LANE: {'PASS' if g1_ok else 'FAIL'} ===\n{detail}")
    if not g1_ok:
        (OUT / "stages.json").write_text(json.dumps(results, indent=2))
        if not args.keep:
            restore_2lane(args.board)
        print("RAW_1LANE_FAIL at 1_SENSOR_1LANE")
        return 2

    # --- Gate 2: ISP frames with sensor colorbar (RAW path diagnostic) ---
    tot_w = 2060
    if want_w == 800:
        # keep HTS-derived tot_w; act matches crop
        pass
    text = ""
    st = {"ok": False}
    sc = None
    for attempt in range(5):
        try:
            text = cfg(
                args.board,
                cb=1,
                preisp=0,
                scaler=0,
                pix=0x800203FF,
                tot_w=tot_w,
                act_w=want_w,
                act_h=want_h,
                pmode=0,
            )
            print(text[:600])
            time.sleep(1.0)
            st = parse_stats(http_get(args.board, "/stats").decode())
            sc = save_frame(args.board, "1lane_cb_isp")
            if st.get("ok") and sc is not None and sc["mean"] > 5:
                break
        except Exception as e:
            print(f"  frame attempt {attempt}: {e}")
            time.sleep(2.0)
    g2_ok = bool(st.get("ok") and sc is not None and sc["mean"] > 5)
    detail2 = (
        f"stats_ok={st.get('ok')} mean={st.get('mean')} "
        f"hx={sc['hx']:.2f} hy={sc['hy']:.2f} col_v={sc['col_var']:.0f}"
        if sc
        else f"stats_ok={st.get('ok')} no_frame"
    )
    results.append({"stage": "2_FRAME_ISP_CB", "ok": g2_ok, "detail": detail2, "score": sc})
    print(f"=== STAGE 2_FRAME_ISP_CB: {'PASS' if g2_ok else 'FAIL'} ===\n{detail2}")
    if not g2_ok:
        (OUT / "stages.json").write_text(json.dumps(results, indent=2))
        if not args.keep:
            restore_2lane(args.board)
        print("RAW_1LANE_FAIL at 2_FRAME_ISP_CB")
        return 2

    # --- Gate 3: shear / upright colorbar ---
    ratio = sc["hx"] / max(sc["hy"], 0.01)
    upright = sc["hx"] >= 6.0 and ratio >= 1.05
    detail3 = f"hx={sc['hx']:.2f} hy={sc['hy']:.2f} ratio={ratio:.3f} upright={upright}"
    results.append({"stage": "3_SHEAR", "ok": upright, "detail": detail3, "score": sc})
    print(f"=== STAGE 3_SHEAR: {'PASS' if upright else 'FAIL'} ===\n{detail3}")

    # --- Gate 4: optional RAW/preisp (informational; do not fail whole run if drop) ---
    pre_ok = False
    pre_sc = None
    try:
        t4 = cfg(
            args.board,
            cb=1,
            preisp=1,
            scaler=1,
            pix=0x800203FF,
            tot_w=tot_w,
            act_w=want_w,
            act_h=want_h,
        )
        print(t4[:400])
        time.sleep(1.0)
        st4 = parse_stats(http_get(args.board, "/stats").decode())
        pre_sc = save_frame(args.board, "1lane_cb_preisp")
        pre_ok = bool(st4.get("ok") and pre_sc and pre_sc["mean"] > 5)
        detail4 = (
            f"preisp_frames={pre_ok} mean={pre_sc['mean'] if pre_sc else None} "
            f"hx={pre_sc['hx']:.2f} hy={pre_sc['hy']:.2f}" if pre_sc else "no_frame"
        )
    except Exception as e:
        detail4 = f"preisp skip: {e}"
    results.append({"stage": "4_PREISP_RAW", "ok": pre_ok, "detail": detail4, "score": pre_sc})
    print(f"=== STAGE 4_PREISP_RAW: {'PASS' if pre_ok else 'INFO_FAIL'} ===\n{detail4}")

    # restore ISP path for any leftover
    try:
        cfg(args.board, cb=0, preisp=0, scaler=0, pix=0x800203FF, tot_w=tot_w,
            act_w=want_w, act_h=want_h)
    except Exception:
        pass

    (OUT / "stages.json").write_text(json.dumps(results, indent=2, default=str))

    if not args.keep:
        print("=== restoring 2-lane debug ===")
        restore_2lane(args.board)

    if upright:
        print("RAW_1LANE_OK")
        return 0
    print(
        "RAW_1LANE_PARTIAL — frames OK but shear remains "
        f"(hx={sc['hx']:.1f} hy={sc['hy']:.1f}); see {OUT}"
    )
    return 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except SystemExit:
        raise
    except Exception as e:
        import traceback

        traceback.print_exc()
        print(f"RAW_1LANE_FAIL: {e}", file=sys.stderr)
        raise SystemExit(3)
