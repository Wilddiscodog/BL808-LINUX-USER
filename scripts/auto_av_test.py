#!/usr/bin/env python3
"""Fully automatic A/V validation for M1s board.

Checks:
  1) AUADC FIFO energy (non-zero PCM)
  2) RTSP /cam TCP SDP contains H264 + PCMU (+ sprop when warm)
  3) RTSP PLAY delivers video (ch0) + audio (ch2) interleaved RTP

ISP auto-tune (separate):
  python3 scripts/auto_isp_tune.py [--board 192.168.1.240]

Usage:
  python3 scripts/auto_av_test.py [--board 192.168.1.240] [--rtsp-port 8554]
Exit 0 on pass, 1 on fail.
"""
from __future__ import annotations

import argparse
import os
import select
import socket
import subprocess
import sys
import tempfile
import threading
import time
import http.server
import socketserver

MIC_CHK_C = r"""
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
int main(void){
  int fd=open("/dev/mem",O_RDWR|O_SYNC);
  if(fd<0){perror("mem");return 2;}
  volatile uint32_t *a=mmap(NULL,0x1000,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0x20055000UL);
  if(a==(void*)-1){perror("mmap");return 2;}
  uint32_t v=a[0x8/4]; v=(v&~(0x3fu<<3))|(20u<<3); a[0x8/4]=v;
  a[0x4/4]|=1u|(1u<<30);
  a[0x408/4]&=~(1u<<31);
  usleep(100000);
  int n=0,nz=0; int16_t mn=32767,mx=-32768; int64_t ss=0,abs=0;
  while(n<800){
    uint32_t c=(a[0x84/4]>>16)&0x7f; if(!c){usleep(2000);c=(a[0x84/4]>>16)&0x7f; if(!c) break;}
    while(c--&&n<800){int16_t s=(int16_t)(a[0x88/4]&0xffff); if(s)nz++; if(s<mn)mn=s; if(s>mx)mx=s; ss+=(int64_t)s*s; abs+=s<0?-s:s; n++;}
  }
  unsigned scal=(a[0x8/4]>>3)&0x3f;
  printf("AUDIO_OK n=%d nz=%d min=%d max=%d rms2=%lld meanabs=%lld scal=%u\n",
         n,nz,mn,mx,(long long)(n?ss/n:0),(long long)(n?abs/n:0),scal);
  if(n<100) return 3;
  if(nz<50) return 4;
  if((mx-mn)<20 && (abs/n)<5) return 5;
  return 0;
}
"""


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

    def run(self, cmd: str, stop: bytes = b"DONE_MARK", timeout: float = 60.0) -> str:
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


def build_mic_chk(cross: str, out: str) -> None:
    src = out + ".c"
    with open(src, "w") as f:
        f.write(MIC_CHK_C)
    subprocess.check_call([cross + "gcc", "-O2", "-o", out, src])
    subprocess.check_call([cross + "strip", out])


def rtsp_play_stats(host: str, port: int, path: str = "/cam", seconds: float = 4.0) -> tuple[int, int, int]:
    """Return (video_pkts, audio_pkts, video_max_size) over interleaved TCP PLAY."""
    import re
    import struct

    s = socket.create_connection((host, port), 5)
    s.settimeout(5)

    def req(cmd: str, cseq: int, extra: str = "", url: str | None = None) -> bytes:
        if url is None:
            url = f"rtsp://{host}:{port}{path}"
        msg = f"{cmd} {url} RTSP/1.0\r\nCSeq: {cseq}\r\n{extra}\r\n"
        s.sendall(msg.encode())
        data = b""
        end = time.time() + 5
        while time.time() < end:
            try:
                chunk = s.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                break
            data += chunk
            if b"\r\n\r\n" in data and not data.startswith(b"$"):
                break
        return data

    req("DESCRIBE", 1, "Accept: application/sdp\r\n")
    d = req(
        "SETUP",
        2,
        "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n",
        url=f"rtsp://{host}:{port}{path}/track0",
    )
    m = re.search(br"Session:\s*([^\r\n;]+)", d)
    sess = m.group(1).decode().strip() if m else "0"
    req(
        "SETUP",
        3,
        f"Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\nSession: {sess}\r\n",
        url=f"rtsp://{host}:{port}{path}/track1",
    )
    req("PLAY", 4, f"Session: {sess}\r\nRange: npt=0.000-\r\n")
    s.settimeout(0.3)
    end = time.time() + seconds
    v_n = a_n = 0
    v_max = 0
    while time.time() < end:
        try:
            chunk = s.recv(65536)
        except socket.timeout:
            continue
        if not chunk:
            break
        i = 0
        while i + 4 <= len(chunk):
            if chunk[i] != 0x24:
                i += 1
                continue
            ch = chunk[i + 1]
            ln = struct.unpack("!H", chunk[i + 2 : i + 4])[0]
            if i + 4 + ln > len(chunk):
                break
            if ch == 0:
                v_n += 1
                if ln > v_max:
                    v_max = ln
            elif ch == 2:
                a_n += 1
            i += 4 + ln
    s.close()
    return v_n, a_n, v_max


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
        if b"\r\n\r\n" in data and (b"Content-Length:" not in data or len(data) > 200):
            # crude: stop after header+some body
            if data.count(b"m=") >= 1 and len(data) > 300:
                break
    s.close()
    return data.decode("utf-8", "replace")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", default="192.168.1.240")
    ap.add_argument("--rtsp-port", type=int, default=8554)
    ap.add_argument("--sdk", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    args = ap.parse_args()

    cross = os.path.join(args.sdk, "toolchain/linux_toolchain/bin/riscv64-unknown-linux-gnu-")
    fail = 0

    with tempfile.TemporaryDirectory() as td:
        mic = os.path.join(td, "mic_chk")
        build_mic_chk(cross, mic)
        os.chdir(td)
        httpd = socketserver.TCPServer(("0.0.0.0", 0), http.server.SimpleHTTPRequestHandler)
        port = httpd.server_address[1]
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        lip = local_ip()

        print("=== AUDIO FIFO ===", flush=True)
        tn = Telnet(args.board)
        try:
            tn.login()
            out = tn.run(
                "killall m1s_cam_stream 2>/dev/null; "
                "rm -f /tmp/mp; "
                f"wget -q -O /tmp/mp http://{lip}:{port}/mic_chk && chmod +x /tmp/mp && /tmp/mp; "
                "echo AUDIO_RC:$?; "
                "m1s_cam_stream >/dev/null 2>&1 & sleep 2; "
                "ps | grep m1s_cam_stream | grep -v grep | head -1",
                timeout=45,
            )
            print(out)
            if "AUDIO_OK" not in out or "AUDIO_RC:0" not in out:
                print("FAIL: audio energy", flush=True)
                fail = 1
            else:
                print("PASS: audio energy", flush=True)
        finally:
            tn.close()
            httpd.shutdown()

    print("=== RTSP SDP ===", flush=True)
    time.sleep(1)
    try:
        sdp = rtsp_describe(args.board, args.rtsp_port)
    except OSError as e:
        print("FAIL: RTSP connect", e, flush=True)
        return 1
    print(sdp[:800])
    ok_v = ("H264" in sdp) or ("H264/90000" in sdp)
    ok_a = ("PCMU" in sdp) or ("PCMU/8000" in sdp)
    if not ok_v:
        print("FAIL: no H264 in SDP", flush=True)
        fail = 1
    else:
        print("PASS: H264 track", flush=True)
    if not ok_a:
        print("FAIL: no PCMU in SDP", flush=True)
        fail = 1
    else:
        print("PASS: PCMU track", flush=True)
    if "sprop-parameter-sets" in sdp:
        print("PASS: SPS/PPS in SDP", flush=True)
    else:
        print("WARN: SDP missing sprop (warmup may still catch up)", flush=True)

    print("=== RTSP PLAY RTP ===", flush=True)
    try:
        v_n, a_n, v_max = rtsp_play_stats(args.board, args.rtsp_port)
        print(f"video_pkts={v_n} audio_pkts={a_n} video_max={v_max}", flush=True)
        if v_n < 20 or v_max < 200:
            print("FAIL: video RTP too thin (ISP/cam path?)", flush=True)
            fail = 1
        else:
            print("PASS: video RTP", flush=True)
        if a_n < 10:
            print("FAIL: audio RTP missing", flush=True)
            fail = 1
        else:
            print("PASS: audio RTP", flush=True)
    except OSError as e:
        print("FAIL: RTSP PLAY", e, flush=True)
        fail = 1

    if fail:
        print("RESULT: FAIL", flush=True)
        return 1
    print("RESULT: PASS", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
