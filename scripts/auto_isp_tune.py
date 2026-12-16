#!/usr/bin/env python3
"""OTA m1s_cam_stream, run DSP2 ISP auto-tune on board, verify A/V.

Usage:
  python3 scripts/auto_isp_tune.py [--board 192.168.1.240]
Exit 0 on ISP_TUNE_OK + RTSP H264/PCMU.
"""
from __future__ import annotations

import argparse
import http.server
import os
import select
import socket
import socketserver
import subprocess
import sys
import threading
import time


class Telnet:
    def __init__(self, host: str, port: int = 23):
        self.s = socket.create_connection((host, port), 5)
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
        self._recv(4)

    def run(self, cmd: str, stop: bytes = b"DONE_MARK", timeout: float = 180.0) -> str:
        self.s.sendall((cmd.rstrip() + "\necho DONE_MARK\n").encode())
        buf = b""
        end = time.time() + timeout
        while time.time() < end:
            buf += self._recv(1)
            if stop in buf:
                break
        return buf.decode("utf-8", "replace")


def local_ip() -> str:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    finally:
        s.close()


def rtsp_describe(host: str, port: int, path: str = "/cam", timeout: float = 5.0) -> str:
    s = socket.create_connection((host, port), timeout)
    s.settimeout(timeout)
    req = (
        f"DESCRIBE rtsp://{host}:{port}{path} RTSP/1.0\r\n"
        f"CSeq: 1\r\n"
        f"Accept: application/sdp\r\n"
        f"\r\n"
    )
    s.sendall(req.encode())
    data = b""
    end = time.time() + timeout
    while time.time() < end:
        try:
            chunk = s.recv(4096)
        except socket.timeout:
            break
        if not chunk:
            break
        data += chunk
        if b"m=" in data and len(data) > 300:
            break
    s.close()
    return data.decode("utf-8", "replace")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="192.168.1.240")
    ap.add_argument("--rtsp-port", type=int, default=8554)
    ap.add_argument("--sdk", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ap.add_argument("--skip-build", action="store_true")
    args = ap.parse_args()

    app_dir = os.path.join(args.sdk, "apps/m1s_cam_stream")
    bin_path = os.path.join(app_dir, "m1s_cam_stream")
    if not args.skip_build:
        print("=== BUILD ===", flush=True)
        subprocess.check_call(["make", "-C", app_dir, "install"])

    httpd = socketserver.TCPServer(("0.0.0.0", 0), http.server.SimpleHTTPRequestHandler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    lip = local_ip()
    os.chdir(app_dir)

    print("=== OTA + ISP TUNE ===", flush=True)
    tn = Telnet(args.board)
    try:
        tn.login()
        out = tn.run(
            "rm -f /tmp/* 2>/dev/null; "
            "killall m1s_cam_stream 2>/dev/null; sleep 2; "
            f"wget -q -O /usr/bin/m1s_cam_stream http://{lip}:{port}/m1s_cam_stream && "
            "chmod +x /usr/bin/m1s_cam_stream; "
            "m1s_cam_stream -t; echo TUNE_RC:$?; "
            "cat /etc/m1s_isp.conf; "
            "m1s_cam_stream >/dev/null 2>&1 & sleep 3; "
            "ps | grep m1s_cam_stream | grep -v grep | head -1",
            timeout=240,
        )
        print(out)
    finally:
        tn.close()
        httpd.shutdown()

    if "ISP_TUNE_OK" not in out:
        print("FAIL: ISP tune", flush=True)
        return 1
    print("PASS: ISP tune", flush=True)

    print("=== RTSP SDP ===", flush=True)
    time.sleep(1)
    try:
        sdp = rtsp_describe(args.board, args.rtsp_port)
    except OSError as e:
        print("FAIL: RTSP", e, flush=True)
        return 1
    print(sdp[:800])
    fail = 0
    if "H264" not in sdp:
        print("FAIL: no H264", flush=True)
        fail = 1
    else:
        print("PASS: H264", flush=True)
    if "PCMU" not in sdp:
        print("FAIL: no PCMU", flush=True)
        fail = 1
    else:
        print("PASS: PCMU", flush=True)

    if fail:
        print("RESULT: FAIL", flush=True)
        return 1
    print("RESULT: PASS", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
