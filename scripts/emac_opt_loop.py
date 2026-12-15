#!/usr/bin/env python3
"""EMAC optimize loop: build kernel → pack whole_img → OTA via m1s_ota http → bench eth0.

Usage:
  python3 scripts/emac_opt_loop.py                  # build+ota+bench once
  python3 scripts/emac_opt_loop.py --bench-only     # only speed test
  python3 scripts/emac_opt_loop.py --ota-only       # assume out/whole_img ready
  python3 scripts/emac_opt_loop.py --tag v1
"""

from __future__ import annotations

import argparse
import http.server
import json
import os
import re
import select
import socket
import subprocess
import sys
import threading
import time
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out"
LINUX = ROOT / "linux-5.10.4-808"
CROSS = ROOT / "toolchain/linux_toolchain/bin/riscv64-unknown-linux-gnu-"
LOG_DIR = ROOT / "out/emac_opt_logs"

BOARD_WIFI_IP = "192.168.1.240"
BOARD_ETH_IP = "192.168.1.241"
PC_IP = "192.168.1.163"
TELNET_PORT = 23
HTTP_IMG_PORT = 8899
SPEED_HTTP = 9876
SPEED_UP = 9877
SIZE_MB = 16


class Telnet:
    def __init__(self, host: str, port: int = 23, timeout: float = 10.0):
        self.s = socket.create_connection((host, port), timeout=timeout)

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass

    def _negotiate(self, data: bytes) -> bytes:
        i = 0
        clean = bytearray()
        while i < len(data):
            if data[i] == 255 and i + 2 < len(data):
                cmd, opt = data[i + 1], data[i + 2]
                if cmd in (251, 252, 253, 254):
                    reply = bytes([255, 254 if cmd in (251, 252) else 252, opt])
                    try:
                        self.s.sendall(reply)
                    except OSError:
                        pass
                i += 3
            else:
                clean.append(data[i])
                i += 1
        return bytes(clean)

    def recv_until(self, timeout: float, stop: tuple[bytes, ...] = (),
                   extend_on: tuple[bytes, ...] = ()) -> str:
        self.s.setblocking(False)
        end = time.time() + timeout
        out = b""
        while time.time() < end:
            r, _, _ = select.select([self.s], [], [], 0.4)
            if not r:
                if out and stop and any(m in out for m in stop):
                    break
                continue
            try:
                data = self.s.recv(65536)
            except BlockingIOError:
                continue
            if not data:
                break
            chunk = self._negotiate(data)
            out += chunk
            sys.stdout.write(chunk.decode("utf-8", "replace"))
            sys.stdout.flush()
            if stop and any(m in out for m in stop):
                time.sleep(0.3)
                break
            if extend_on and any(m in out for m in extend_on):
                end = max(end, time.time() + 45)
        return out.decode("utf-8", "replace")

    def login(self):
        self.recv_until(3)
        self.s.setblocking(True)
        self.s.sendall(b"root\n")
        self.recv_until(4)

    def run(self, cmd: str, timeout: float = 60.0,
            stop: tuple[bytes, ...] = (b"DONE_MARK",),
            extend_on: tuple[bytes, ...] = ()) -> str:
        payload = (cmd.rstrip() + "\necho DONE_MARK\n").encode()
        self.s.setblocking(True)
        self.s.sendall(payload)
        return self.recv_until(timeout, stop=stop, extend_on=extend_on)


def wait_telnet(host: str, timeout: float = 180.0) -> bool:
    end = time.time() + timeout
    while time.time() < end:
        try:
            s = socket.create_connection((host, TELNET_PORT), timeout=2)
            s.close()
            return True
        except OSError:
            time.sleep(3)
            print(time.strftime("%H:%M:%S"), "waiting telnet", host)
    return False


def local_ipv4() -> str:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    finally:
        s.close()


def ensure_speed_host():
    try:
        s = socket.create_connection(("127.0.0.1", SPEED_HTTP), timeout=1)
        s.close()
        return
    except OSError:
        pass
    subprocess.Popen(
        [sys.executable, str(ROOT / "scripts/net_speed_test_host.py"),
         "--bind", "0.0.0.0", "--http", str(SPEED_HTTP), "--upload", str(SPEED_UP)],
        cwd=str(ROOT),
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    time.sleep(1)


def build_kernel(tag: str) -> None:
    env = os.environ.copy()
    cc = str(CROSS)
    print("=== BUILD Image ===", flush=True)
    subprocess.check_call(
        ["make", f"ARCH=riscv", f"CROSS_COMPILE={cc}", "Image", f"-j{os.cpu_count() or 4}"],
        cwd=str(LINUX),
        env=env,
    )
    img = LINUX / "arch/riscv/boot/Image"
    lz4 = LINUX / "arch/riscv/boot/Image.lz4"
    subprocess.check_call(["lz4", "-9", "-f", str(img), str(lz4)])
    OUT.mkdir(parents=True, exist_ok=True)
    subprocess.check_call(["cp", "-f", str(lz4), str(OUT / "Image.lz4")])
    dtb_src = ROOT / "bl808_dts/hw.dtb.5M"
    if dtb_src.exists():
        subprocess.check_call(["cp", "-f", str(dtb_src), str(OUT / "hw.dtb.5M")])
    print("=== PACK whole_img_d0.bin ===", flush=True)
    subprocess.check_call([sys.executable, "merge_7_5Mbin.py"], cwd=str(OUT))
    size = (OUT / "whole_img_d0.bin").stat().st_size
    if size > 12 * 1024 * 1024:
        raise SystemExit(f"whole_img too large: {size}")
    print(f"whole_img size={size}", flush=True)
    (OUT / "emac_opt_last_tag.txt").write_text(tag + "\n")


def serve_out_once(port: int) -> http.server.ThreadingHTTPServer:
    os.chdir(str(OUT))

    class H(http.server.SimpleHTTPRequestHandler):
        def log_message(self, fmt, *args):
            print("[http]", fmt % args, flush=True)

    httpd = http.server.ThreadingHTTPServer(("0.0.0.0", port), H)
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd


def ota_direct(tag: str, board_ip: str) -> None:
    """E907 direct OTA: Linux RAM is too small for m1s_ota http staging (~10MB)."""
    img = OUT / "whole_img_d0.bin"
    if not img.exists():
        raise SystemExit("missing out/whole_img_d0.bin")
    print(f"=== OTA {tag} via E907 direct :8080 ({img.stat().st_size} bytes) ===", flush=True)
    if not wait_telnet(board_ip, 60):
        raise SystemExit("board telnet down before OTA")
    tn = Telnet(board_ip)
    try:
        tn.login()
        # Free RAM; start direct without writing /tmp (rootfs is tiny).
        tn.run(
            "killall m1s_launcher m1s_cam_stream m1s_screen_stream "
            "m1s_screen_httpd m1s_ota 2>/dev/null\n"
            "ifconfig eth0 down 2>/dev/null\n"
            "m1s_ota direct &\n"
            "sleep 2\n"
            "echo DIRECT_STARTED",
            timeout=30,
            stop=(b"DIRECT_STARTED", b"ERROR", b"Open http"),
            extend_on=(b"NETWAIT", b"DIRECT", b"8080"),
        )
    except OSError:
        # Wi-Fi handoff often resets the telnet TCP session; that is expected.
        print("telnet dropped after direct enter (expected)", flush=True)
    finally:
        try:
            tn.close()
        except OSError:
            pass

    end = time.time() + 120
    while time.time() < end:
        try:
            s = socket.create_connection((board_ip, 8080), timeout=2)
            s.close()
            break
        except OSError:
            print(time.strftime("%H:%M:%S"), "wait :8080", flush=True)
            time.sleep(2)
    else:
        raise SystemExit("E907 :8080 not up — reset board and retry, or enter OTA from UI")

    print("=== curl POST whole_img ===", flush=True)
    r = subprocess.run(
        ["curl", "-sS", "--connect-timeout", "10", "--max-time", "600",
         "-o", "/tmp/ota_resp.txt", "-w", "%{http_code}",
         "-X", "POST", "--data-binary", f"@{img}",
         f"http://{board_ip}:8080/ota"],
        capture_output=True, text=True,
    )
    body = Path("/tmp/ota_resp.txt").read_text(errors="replace") if Path("/tmp/ota_resp.txt").exists() else ""
    print("http", r.stdout, "body", body[:200], flush=True)
    if r.stdout.strip() != "200" or "Flashing" not in body:
        raise SystemExit("OTA upload failed")

    print("=== waiting reboot ===", flush=True)
    time.sleep(12)
    if not wait_telnet(board_ip, 300):
        raise SystemExit("board did not come back after OTA — please power-cycle / reset")


def bench(tag: str, board_wifi: str, board_eth: str, pc_ip: str) -> dict:
    ensure_speed_host()
    if not wait_telnet(board_wifi, 60):
        raise SystemExit("no telnet for bench")
    tn = Telnet(board_wifi)
    try:
        tn.login()
        cmd = f"""
dmesg | grep -i 'bflb-emac' | tail -3
ifconfig eth0 {board_eth} netmask 255.255.255.0 up
sleep 1
route del -host {pc_ip} 2>/dev/null
route add -host {pc_ip} eth0
ip route get {pc_ip}
ping -c 3 -W 1 {pc_ip}
# warm ARP/TCP once before timed run
wget -q -O /dev/null http://{pc_ip}:{SPEED_HTTP}/down/1m || true
RXE0=$(cat /sys/class/net/eth0/statistics/rx_errors)
TXE0=$(cat /sys/class/net/eth0/statistics/tx_errors)
RFF0=$(cat /sys/class/net/eth0/statistics/rx_fifo_errors)
echo ERR_BEFORE rx=$RXE0 tx=$TXE0 fifo=$RFF0
echo ===SPEED===
IFACE=eth0 /usr/bin/net_speed_test.sh {pc_ip} {SIZE_MB}
RXE1=$(cat /sys/class/net/eth0/statistics/rx_errors)
TXE1=$(cat /sys/class/net/eth0/statistics/tx_errors)
RFF1=$(cat /sys/class/net/eth0/statistics/rx_fifo_errors)
echo ERR_DELTA rx=$((RXE1-RXE0)) tx=$((TXE1-TXE0)) fifo=$((RFF1-RFF0))
ifconfig eth0 | sed -n '1,8p'
"""
        out = tn.run(
            cmd,
            timeout=360,
            extend_on=(b"DOWNLOAD", b"UPLOAD", b"goodput", b"Mbps", b"wget"),
        )
    finally:
        tn.close()

    def grab(pat: str, text: str, default=None):
        m = re.search(pat, text)
        return float(m.group(1)) if m else default

    down = None
    up = None
    # First goodput is download, second is upload
    goods = re.findall(r"goodput\s*:\s*([0-9.]+)\s*Mbps", out)
    if len(goods) >= 1:
        down = float(goods[0])
    if len(goods) >= 2:
        up = float(goods[1])
    err = re.search(r"ERR_DELTA rx=(\d+) tx=(\d+) fifo=(\d+)", out)
    result = {
        "tag": tag,
        "ts": datetime.now().isoformat(timespec="seconds"),
        "down_mbps": down,
        "up_mbps": up,
        "rx_err_delta": int(err.group(1)) if err else None,
        "tx_err_delta": int(err.group(2)) if err else None,
        "fifo_err_delta": int(err.group(3)) if err else None,
        "score": (down or 0) + (up or 0),
    }
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    path = LOG_DIR / f"{tag}_{datetime.now().strftime('%Y%m%d_%H%M%S')}.json"
    path.write_text(json.dumps(result, indent=2) + "\n")
    hist = LOG_DIR / "history.jsonl"
    with hist.open("a") as f:
        f.write(json.dumps(result) + "\n")
    print("=== RESULT ===", json.dumps(result), flush=True)
    return result


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", default="v1")
    ap.add_argument("--board-wifi", default=BOARD_WIFI_IP)
    ap.add_argument("--board-eth", default=BOARD_ETH_IP)
    ap.add_argument("--pc-ip", default=None)
    ap.add_argument("--bench-only", action="store_true")
    ap.add_argument("--ota-only", action="store_true")
    ap.add_argument("--build-only", action="store_true")
    args = ap.parse_args()
    pc = args.pc_ip or local_ipv4()
    print("PC_IP=", pc, "BOARD=", args.board_wifi, flush=True)

    if args.bench_only:
        bench(args.tag, args.board_wifi, args.board_eth, pc)
        return
    if args.build_only:
        build_kernel(args.tag)
        return
    if args.ota_only:
        ota_direct(args.tag, args.board_wifi)
        bench(args.tag, args.board_wifi, args.board_eth, pc)
        return

    build_kernel(args.tag)
    ota_direct(args.tag, args.board_wifi)
    bench(args.tag, args.board_wifi, args.board_eth, pc)


if __name__ == "__main__":
    main()
