#!/usr/bin/env python3
import shutil
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from pathlib import Path

SDK = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SDK / "scripts"))
from auto_isp_debug import Telnet, analyze_y  # noqa: E402

board = "192.168.1.240"
ASSET = Path.home() / (
    ".grok/agent-host-daemon/projects/"
    "home-100ask-m1s-M1s-BL808-Linux-SDK-sdcard/assets"
)
OUT = Path("/tmp/scene_fix3")
OUT.mkdir(exist_ok=True)


def http_get(path, t=20):
    with urllib.request.urlopen(f"http://{board}:8080{path}", timeout=t) as r:
        return r.read()


def cfg(**kw):
    q = urllib.parse.urlencode(kw)
    return http_get(f"/cfg?{q}").decode()


try:
    http_get("/sns", t=3)
except Exception:
    tn = Telnet(board)
    tn.login()
    tn.run(
        "killall -9 m1s_cam_stream; sleep 1; m1s_cam_stream -d >/dev/null 2>&1 & sleep 12; echo DBG",
        timeout=40,
    )
    tn.close()
    time.sleep(1)


def score_nv(nv):
    w, h = 1280, 720
    ysz = w * h
    y = nv[:ysz]
    uv = nv[ysz:]
    sc = analyze_y(y, w, h)
    cu = cv = n = 0
    for yy in range(h // 4, 3 * h // 4, 4):
        for xx in range(w // 4, 3 * w // 4, 4):
            ui = (yy // 2) * (w // 2) + (xx // 2)
            cu += uv[ui * 2]
            cv += uv[ui * 2 + 1]
            n += 1
    cu /= n
    cv /= n
    chroma = sum(
        abs(int(uv[i]) - 128) + abs(int(uv[i + 1]) - 128) for i in range(0, len(uv), 64)
    ) / max(len(uv) // 64, 1)
    clip = sum(1 for b in y[::16] if b > 245) / max(len(y[::16]), 1)
    s = (
        -abs(sc["mean"] - 115)
        - clip * 400
        - (abs(cu - 128) + abs(cv - 128)) * 5
        - chroma * 0.5
        + min(sc["hx"], 30) * 0.4
        + min(sc["hy"], 30) * 0.4
    )
    return dict(
        score=s, mean=sc["mean"], cu=cu, cv=cv, chroma=chroma, clip=clip, hx=sc["hx"], hy=sc["hy"]
    )


def shot(tag, **kw):
    cfg(**kw)
    time.sleep(0.4)
    nv = http_get("/nv12")
    (OUT / f"{tag}.nv12").write_bytes(nv)
    sc = score_nv(nv)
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
    print(
        f'{tag}: score={sc["score"]:.1f} mean={sc["mean"]:.0f} '
        f'cu/cv={sc["cu"]:.0f}/{sc["cv"]:.0f} ch={sc["chroma"]:.0f}'
    )
    return sc, tag


base = dict(
    cb=0,
    pix=0x800203FF,
    tot_w=2060,
    act_w=1600,
    act_h=1200,
    exp=0x3500,
    gain=0x28,
    bri=112,
    con=110,
    sat=80,
    wbr=0x80,
    wbb=0xA0,
)
best = (-1e9, None, None)

for bn, bv in [
    ("BG", 0x06400700),
    ("RG", 0x06400400),
    ("GR", 0x06400500),
    ("GB", 0x06400600),
]:
    for sx in (0, 1):
        for sy in (0, 1):
            kw = dict(base, bayer=bv, act_sx=sx, act_sy=sy)
            sc, tag = shot(f"ph_{bn}_x{sx}y{sy}", **kw)
            if sc["score"] > best[0]:
                best = (sc["score"], tag, kw)

print("phase best", best[1], best[0])

kw = dict(best[2])
for blc in (0, 16, 32, 48, 64, 96):
    sc, tag = shot(f"blc_{blc}", **dict(kw, blc=blc))
    if sc["score"] > best[0]:
        best = (sc["score"], tag, dict(kw, blc=blc))

kw = dict(best[2])
for sat in (50, 70, 90, 110):
    for bri in (100, 112, 124):
        sc, tag = shot(f"sat{sat}_b{bri}", **dict(kw, sat=sat, bri=bri))
        if sc["score"] > best[0]:
            best = (sc["score"], tag, dict(kw, sat=sat, bri=bri))

print("OVERALL BEST", best[1], best[0], best[2])

kw = best[2]
bv = kw["bayer"]
pix = kw.get("pix", 0x800203FF)
exp = kw.get("exp", 0x3500)
gain = kw.get("gain", 0x28)
bri_s = int(kw.get("bri", 112)) - 128
con = kw.get("con", 110)
sat = kw.get("sat", 80)
wbr = kw.get("wbr", 128)
wbb = kw.get("wbb", 160)

tn = Telnet(board)
tn.login()
cmd = (
    f"printf '%s\\n' 'brightness={bri_s}' 'contrast={con}' 'saturation={sat}' "
    f"'wb_r={wbr}' 'wb_b={wbb}' > /etc/m1s_isp.conf; "
    f"printf '%s\\n' 'exp=0x{exp:04x}' 'gain=0x{gain:02x}' 'bayer=0x{bv:08x}' "
    f"'pix=0x{pix:08x}' > /etc/m1s_isp_raw.conf; "
    "killall -9 m1s_cam_stream; sleep 1; "
    "m1s_cam_stream -f 10 -p /tmp/m1s_cam_rtsp.pid >/dev/null 2>&1 & sleep 8; "
    "i2ctransfer -y 0 w3@0x3c 0x35 0x03 0x27; "
    f"i2ctransfer -y 0 w3@0x3c 0x35 0x01 0x{(exp >> 8) & 0xff:02x}; "
    f"i2ctransfer -y 0 w3@0x3c 0x35 0x02 0x{exp & 0xff:02x}; "
    f"i2ctransfer -y 0 w3@0x3c 0x35 0x0b 0x{gain:02x}; "
    f"devmem 0x30011110 32 0x{bv:08x}; "
    f"devmem 0x30010004 32 0x{pix:08x}; "
    "kill -HUP $(cat /tmp/m1s_cam_rtsp.pid); echo DONE"
)
print(tn.run(cmd, timeout=40)[-500:])
tn.close()

subprocess.run(
    [
        "ffmpeg",
        "-hide_banner",
        "-loglevel",
        "error",
        "-y",
        "-rtsp_transport",
        "tcp",
        "-stimeout",
        "8000000",
        "-i",
        f"rtsp://{board}:8554/cam",
        "-frames:v",
        "1",
        "-q:v",
        "2",
        str(ASSET / "scene_rtsp_fixed.jpg"),
    ],
    timeout=30,
)
shutil.copy(ASSET / f"{best[1]}.jpg", ASSET / "scene_best.jpg")
print("best preview", best[1], "rtsp", (ASSET / "scene_rtsp_fixed.jpg").stat().st_size)
