# M1s RAW+ISP + Audio — fully automatic test plan

Board default IP: `192.168.1.240` (after some OTAs may be `.241`).

## Pipeline under test

- Sensor: OV2685 **RAW10** 1280×720 (MIPI), PLL/HS aligned to CSI D-PHY
- SoC: CSI → DVP_TSRC0 → **DSP2 ISP** → Scaler A → OSD → YUV Adjust → NV12
- App: `m1s_cam_stream` encodes H.264 + MIC1 PCMU → RTSP TCP `rtsp://<ip>:8554/cam`
- Picture controls: `/etc/m1s_isp.conf` (brightness/contrast/saturation + AWB)

## One-shot commands (host)

```bash
# 1) Build + OTA cam_stream, run DSP2 ISP auto-tune, verify RTSP
python3 scripts/auto_isp_tune.py --board 192.168.1.240

# 2) A/V regression (FIFO energy + SDP + interleaved RTP)
python3 scripts/auto_av_test.py --board 192.168.1.240

# 3) CSI shear / 1-lane RAW bring-up (1600x1200 + mainline PLL; CB hx/hy)
python3 scripts/auto_raw_1lane.py --board 192.168.1.240
# Note: -S 800x600 binning still yields no CAM frames; keep 1600x1200 for now.
```

Exit code `0` = PASS.

## What each gate checks

| Gate | Pass criteria |
|------|----------------|
| Audio FIFO | `AUDIO_OK` with nz samples, scal≈20 |
| ISP tune | `ISP_TUNE_OK`; Y mean 55–175, std≥14; writes `/etc/m1s_isp.conf` |
| RTSP SDP | H264 + PCMU; preferably `sprop-parameter-sets` |
| RTSP PLAY | ≥20 video (ch0) pkts with max≥200 B; ≥10 audio (ch2) 172 B PCMU |

## Manual / on-device helpers

```bash
# ISP tune only (no RTSP), then restart stream
killall m1s_cam_stream
m1s_cam_stream -t
m1s_cam_stream &

# Force re-tune later
cat /etc/m1s_isp.conf
```

## Notes

- Tiny rootfs: avoid writing large logs under `/tmp` (`df` ~800KB free).
- After hard-kill, wait ~2s before reopen; `-t` free-runs CSI ~5s before scoring.
- If video RTP vanishes but SDP still lists H264, re-check OV2685 `0x4837` / PLL vs CSI D-PHY (CRC sticky `csi=0x30`).
