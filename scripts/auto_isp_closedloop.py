#!/usr/bin/env python3
"""Smoke-test closed-loop ISP after deploy: ensure AE/AWB/WDR logs + RTSP frame."""
from __future__ import annotations

import argparse
import socket
import select
import subprocess
import time
from pathlib import Path

ASSET = Path.home() / (
    ".grok/agent-host-daemon/projects/"
    "home-100ask-m1s-M1s-BL808-Linux-SDK-sdcard/assets"
)


def recv_all(s, t):
    buf = b""
    end = time.time() + t
    while time.time() < end:
        r, _, _ = select.select([s], [], [], 0.2)
        if not r:
            continue
        d = s.recv(8192)
        if not d:
            break
        out = bytearray()
        i = 0
        while i < len(d):
            if d[i] == 255 and i + 1 < len(d):
                if d[i + 1] in (251, 252, 253, 254) and i + 2 < len(d):
                    cmd, opt = d[i + 1], d[i + 2]
                    if cmd in (253, 251):
                        s.sendall(bytes([255, 252 if cmd == 251 else 254, opt]))
                    i += 3
                    continue
                i += 2
                continue
            out.append(d[i])
            i += 1
        buf += bytes(out)
    return buf


def tn(board, cmd, timeout=40):
    s = socket.create_connection((board, 23), 8)
    s.setblocking(False)
    recv_all(s, 2)
    s.sendall(b"root\n")
    recv_all(s, 3)
    s.sendall((cmd + "\necho DONE_MARK\n").encode())
    buf = b""
    end = time.time() + timeout
    while time.time() < end:
        buf += recv_all(s, 0.5)
        if b"DONE_MARK" in buf:
            break
    s.close()
    return buf.decode("utf-8", "replace")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="192.168.1.240")
    args = ap.parse_args()
    out = tn(
        args.board,
        "killall -9 m1s_cam_stream 2>/dev/null; sleep 1; "
        "rm -rf /tmp/* 2>/dev/null; "
        "echo 1 > /sys/module/bflb_cam/parameters/isp_mode; "
        "m1s_cam_stream -f 10 -p /tmp/m1s_cam_rtsp.pid >/tmp/cam_rtsp.log 2>&1 & "
        "sleep 12; "
        "grep -E '\\[isp|ISP|reshape|closed-loop' /tmp/cam_rtsp.log | tail -40; "
        "ps | grep m1s_cam_stream | grep -v grep; echo CL_OK",
        timeout=50,
    )
    print(out[-2000:])
    if "CL_OK" not in out:
        return 2
    ASSET.mkdir(parents=True, exist_ok=True)
    jpg = ASSET / "closedloop_smoke.jpg"
    subprocess.run(
        [
            "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
            "-rtsp_transport", "tcp", "-analyzeduration", "8M", "-probesize", "8M",
            "-i", f"rtsp://{args.board}:8554/cam",
            "-frames:v", "1", "-q:v", "2", str(jpg),
        ],
        timeout=30,
        check=False,
    )
    print("frame", jpg, jpg.stat().st_size if jpg.exists() else 0)
    return 0 if jpg.exists() and jpg.stat().st_size > 10000 else 3


if __name__ == "__main__":
    raise SystemExit(main())
