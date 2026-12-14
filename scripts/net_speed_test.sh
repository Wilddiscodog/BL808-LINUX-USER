#!/bin/sh
# M1s board-side XRAM-net (PSRAM payload) throughput test.
# BusyBox ash compatible: uses wget / nc / dd / awk /proc/uptime.
#
# PC first:
#   python3 scripts/net_speed_test_host.py
#
# Board:
#   net_speed_test.sh <PC_IP> [SIZE_MB] [HTTP_PORT] [UPLOAD_PORT]
#   net_speed_test.sh 192.168.1.10
#   net_speed_test.sh 192.168.1.10 16
#
# Reports board-observed download & upload Mbps (payload through bleth0/XRAM).

set -e

HOST="${1:-}"
SIZE_MB="${2:-8}"
HTTP_PORT="${3:-9876}"
UP_PORT="${4:-9877}"
IFACE="${IFACE:-bleth0}"

if [ -z "$HOST" ]; then
    echo "Usage: $0 <PC_IP> [SIZE_MB=8] [HTTP_PORT=9876] [UPLOAD_PORT=9877]"
    echo "Env:   IFACE=bleth0 (optional)"
    exit 1
fi

case "$SIZE_MB" in
    ''|*[!0-9]*)
        echo "SIZE_MB must be integer"
        exit 1
        ;;
esac
if [ "$SIZE_MB" -lt 1 ] || [ "$SIZE_MB" -gt 128 ]; then
    echo "SIZE_MB range: 1..128"
    exit 1
fi

BYTES=$((SIZE_MB * 1024 * 1024))

uptime_s() {
    # /proc/uptime first field, fractional seconds
    awk '{print $1}' /proc/uptime
}

mbps() {
    # args: bytes elapsed_seconds
    awk -v b="$1" -v t="$2" 'BEGIN {
        if (t < 0.001) t = 0.001
        printf "%.2f", (b * 8) / t / 1000000
    }'
}

elapsed() {
    # args: t0 t1 (uptime floats)
    awk -v a="$1" -v b="$2" 'BEGIN { printf "%.3f", b - a }'
}

echo "=============================================="
echo " M1s XRAM-net speed test (PSRAM payload mode)"
echo "=============================================="
echo " peer      : $HOST"
echo " size      : ${SIZE_MB} MB ($BYTES bytes)"
echo " ports     : http=$HTTP_PORT  upload=$UP_PORT"
echo " iface     : $IFACE"
if command -v ifconfig >/dev/null 2>&1; then
    ifconfig "$IFACE" 2>/dev/null | awk '/inet |RX packets|TX packets|RX bytes|TX bytes/{print "  "$0}'
elif [ -r "/sys/class/net/$IFACE/statistics/rx_bytes" ]; then
    echo "  rx_bytes=$(cat /sys/class/net/$IFACE/statistics/rx_bytes)  tx_bytes=$(cat /sys/class/net/$IFACE/statistics/tx_bytes)"
fi
echo

# ---------- DOWNLOAD (PC -> board) ----------
URL="http://${HOST}:${HTTP_PORT}/down/${SIZE_MB}m"
echo "[1/2] DOWNLOAD  wget -O /dev/null $URL"
RX0=0
TX0=0
[ -r "/sys/class/net/$IFACE/statistics/rx_bytes" ] && RX0=$(cat /sys/class/net/$IFACE/statistics/rx_bytes)
[ -r "/sys/class/net/$IFACE/statistics/tx_bytes" ] && TX0=$(cat /sys/class/net/$IFACE/statistics/tx_bytes)

T0=$(uptime_s)
# BusyBox wget: -O /dev/null -q ; some builds need -T timeout
if ! wget -q -O /dev/null -T 60 "$URL"; then
    echo "DOWNLOAD FAILED (is host script running? reachable?)"
    exit 2
fi
T1=$(uptime_s)
DT=$(elapsed "$T0" "$T1")
SPD=$(mbps "$BYTES" "$DT")

RX1=$RX0
TX1=$TX0
[ -r "/sys/class/net/$IFACE/statistics/rx_bytes" ] && RX1=$(cat /sys/class/net/$IFACE/statistics/rx_bytes)
[ -r "/sys/class/net/$IFACE/statistics/tx_bytes" ] && TX1=$(cat /sys/class/net/$IFACE/statistics/tx_bytes)
RXD=$((RX1 - RX0))
TXD=$((TX1 - TX0))

echo "  time       : ${DT}s"
echo "  goodput    : ${SPD} Mbps   (app payload ${SIZE_MB} MB)"
echo "  iface rx+  : $RXD bytes   tx+ : $TXD bytes"
echo

# ---------- UPLOAD (board -> PC) ----------
echo "[2/2] UPLOAD    dd if=/dev/zero | nc $HOST $UP_PORT"
RX0=$RX1
TX0=$TX1
[ -r "/sys/class/net/$IFACE/statistics/rx_bytes" ] && RX0=$(cat /sys/class/net/$IFACE/statistics/rx_bytes)
[ -r "/sys/class/net/$IFACE/statistics/tx_bytes" ] && TX0=$(cat /sys/class/net/$IFACE/statistics/tx_bytes)

T0=$(uptime_s)
# bs=64k keeps fewer syscalls; count = SIZE_MB * 16
COUNT=$((SIZE_MB * 16))
if ! dd if=/dev/zero bs=65536 count="$COUNT" 2>/dev/null | nc "$HOST" "$UP_PORT"; then
    echo "UPLOAD FAILED (nc connect/send error)"
    exit 3
fi
T1=$(uptime_s)
DT=$(elapsed "$T0" "$T1")
SPD=$(mbps "$BYTES" "$DT")

RX1=$RX0
TX1=$TX0
[ -r "/sys/class/net/$IFACE/statistics/rx_bytes" ] && RX1=$(cat /sys/class/net/$IFACE/statistics/rx_bytes)
[ -r "/sys/class/net/$IFACE/statistics/tx_bytes" ] && TX1=$(cat /sys/class/net/$IFACE/statistics/tx_bytes)
RXD=$((RX1 - RX0))
TXD=$((TX1 - TX0))

echo "  time       : ${DT}s"
echo "  goodput    : ${SPD} Mbps   (app payload ${SIZE_MB} MB)"
echo "  iface rx+  : $RXD bytes   tx+ : $TXD bytes"
echo
echo "Done. Compare PC-side [DOWN]/[UP] lines for cross-check."
echo "Tip: run twice; first run may be colder (ARP/TCP). SIZE_MB=16~32 is steadier."
