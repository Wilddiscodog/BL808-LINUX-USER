#!/usr/bin/env python3
"""Pull ISP debug frames from board without RTSP.

Board:  m1s_cam_stream -d
Host:   ./scripts/isp_pull_frame.py [board_ip] [outdir]
"""
import os
import sys
import urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.1.240"
OUT = sys.argv[2] if len(sys.argv) > 2 else "/tmp/isp_pull"
BASE = f"http://{HOST}:8080"
os.makedirs(OUT, exist_ok=True)

def get(path, dest):
    url = BASE + path
    print("GET", url)
    with urllib.request.urlopen(url, timeout=15) as r:
        data = r.read()
    with open(dest, "wb") as f:
        f.write(data)
    print(" ", dest, len(data), "bytes")
    return data

get("/stats", os.path.join(OUT, "stats.txt"))
get("/regs", os.path.join(OUT, "regs.txt"))
get("/y.pgm", os.path.join(OUT, "y.pgm"))
get("/nv12", os.path.join(OUT, "frame.nv12"))
print("done ->", OUT)
print("view Y:  ffplay -f rawvideo -pix_fmt gray -s 1280x720", os.path.join(OUT, "y.pgm"))
print("   or:  display", os.path.join(OUT, "y.pgm"))
