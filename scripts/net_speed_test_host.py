#!/usr/bin/env python3
"""
PC-side peer for M1s XRAM-net throughput test.

  Download (board pulls):  GET  /down/<MB>m   -> streams MB megabytes of zeros
  Upload   (board pushes): TCP  listen UP_PORT -> sink, print Mbps

Usage:
  python3 net_speed_test_host.py                 # HTTP :9876 + upload :9877
  python3 net_speed_test_host.py --http 9876 --upload 9877

Then on the board:
  net_speed_test.sh <this_pc_ip>
"""

from __future__ import annotations

import argparse
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


CHUNK = 64 * 1024


class DownHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        print("[HTTP] " + (fmt % args))

    def do_GET(self):
        # /down/8m  or /down/8
        path = self.path.split("?", 1)[0].rstrip("/")
        parts = path.split("/")
        if len(parts) < 3 or parts[1] != "down":
            self.send_error(404, "use /down/<N>m")
            return
        token = parts[2].lower().rstrip("m")
        try:
            mb = int(token)
        except ValueError:
            self.send_error(400, "bad size")
            return
        if mb < 1 or mb > 512:
            self.send_error(400, "size 1..512 MB")
            return

        total = mb * 1024 * 1024
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(total))
        self.send_header("Connection", "close")
        self.end_headers()

        t0 = time.perf_counter()
        sent = 0
        zero = b"\0" * CHUNK
        while sent < total:
            n = min(CHUNK, total - sent)
            try:
                self.wfile.write(zero if n == CHUNK else zero[:n])
            except BrokenPipeError:
                break
            sent += n
        dt = max(time.perf_counter() - t0, 1e-6)
        mbps = (sent * 8.0) / dt / 1e6
        print(f"[DOWN] served {sent} bytes in {dt:.3f}s -> {mbps:.2f} Mbps (board download)")


def upload_sink(port: int, bind: str):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((bind, port))
    srv.listen(4)
    print(f"[UP]   listening on {bind}:{port} (board upload sink)")
    while True:
        conn, addr = srv.accept()
        threading.Thread(target=_handle_upload, args=(conn, addr), daemon=True).start()


def _handle_upload(conn: socket.socket, addr):
    print(f"[UP]   connection from {addr}")
    conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    t0 = time.perf_counter()
    got = 0
    try:
        while True:
            data = conn.recv(CHUNK)
            if not data:
                break
            got += len(data)
    finally:
        conn.close()
    dt = max(time.perf_counter() - t0, 1e-6)
    mbps = (got * 8.0) / dt / 1e6
    print(f"[UP]   received {got} bytes in {dt:.3f}s -> {mbps:.2f} Mbps (board upload)")


def main():
    ap = argparse.ArgumentParser(description="M1s net speed test host peer")
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--http", type=int, default=9876, help="HTTP port for board download")
    ap.add_argument("--upload", type=int, default=9877, help="TCP port for board upload")
    args = ap.parse_args()

    threading.Thread(target=upload_sink, args=(args.upload, args.bind), daemon=True).start()

    httpd = ThreadingHTTPServer((args.bind, args.http), DownHandler)
    print(f"[HTTP] listening on {args.bind}:{args.http}")
    print("Board example:")
    print(f"  net_speed_test.sh <PC_IP> 8 {args.http} {args.upload}")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nbye")


if __name__ == "__main__":
    main()
