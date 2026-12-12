#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Force long USB stalls and check that the firmware accounts for every block
# and resumes at once. Pauses airspy_rx (kill -STOP) for 3, 10, 20 and 45 s
# while it streams; the 20 and 45 s pauses are longer than 65,536 blocks in
# packed mode, where the 16-bit sequence number of earlier builds wrapped.
#
# Usage: ./long_stall_test.sh [-p 0|1] [-s serial] [pause seconds ...]
#   -p 1  packed (default), -p 0 16-bit
#   -s    full 16-digit serial, if more than one Airspy is plugged in
#
# Needs airspy_rx (Airspy's host tools) on the PATH and airspy_stats built
# in this folder. Stop any other program using the Airspy first.
#
# For each pause it reads the counters right before the pause, at its end,
# and 2 s after resuming, and checks:
#   accounting: blocks made = sent + skipped, give or take what's in the
#               ring (a few blocks)
#   resume:     in the 2 s after the pause, sent keeps up with blocks made
#
set -euo pipefail

PACK=1
SERIAL=""
while getopts "p:s:h" opt; do
  case $opt in
    p) PACK=$OPTARG ;;
    s) SERIAL=$OPTARG ;;
    *) sed -n '3,22p' "$0"; exit 1 ;;
  esac
done
shift $((OPTIND - 1))
PAUSES=${*:-"3 10 20 45"}

# A plain string, not an array: macOS's bash 3.2 treats an empty array as
# unset under set -u. A serial has no spaces, so word splitting is safe.
RX_SERIAL=""
if [ -n "$SERIAL" ]; then
  [ ${#SERIAL} -eq 16 ] || { echo "Give the full 16-digit serial with -s." >&2; exit 1; }
  RX_SERIAL="-s 0x$SERIAL"
fi

STATS=./airspy_stats
[ -x "$STATS" ] || { echo "Build airspy_stats in this folder first." >&2; exit 1; }
command -v airspy_rx >/dev/null || { echo "airspy_rx is not on the PATH." >&2; exit 1; }

RX_PID=""
cleanup() {
  if [ -n "$RX_PID" ]; then
    kill -CONT "$RX_PID" 2>/dev/null || true
    kill "$RX_PID" 2>/dev/null || true
    wait "$RX_PID" 2>/dev/null || true
  fi
}
trap cleanup EXIT

# One counter reading: sets DMA, SENT, SKIP
snap() {
  local line
  line=$("$STATS" ${SERIAL:+-s "$SERIAL"} -r | grep -m1 'dma_blocks=')
  DMA=$(sed -E 's/.*[[:space:]]dma_blocks=([0-9]+).*/\1/' <<<"$line")
  SENT=$(sed -E 's/.*[[:space:]]sent_blocks=([0-9]+).*/\1/' <<<"$line")
  SKIP=$(sed -E 's/.*[[:space:]]skipped_blocks=([0-9]+).*/\1/' <<<"$line")
}

# Counter difference, allowing for one 32-bit wrap
delta() { echo $(( ($2 - $1 + 4294967296) % 4294967296 )); }

echo "Streaming with airspy_rx ($( [ "$PACK" = 1 ] && echo packed || echo 16-bit ), 20 MSPS) ..."
airspy_rx $RX_SERIAL -r /dev/null -t 5 -a 20000000 -p "$PACK" >/dev/null 2>&1 &
RX_PID=$!
sleep 4
kill -0 "$RX_PID" 2>/dev/null || { echo "airspy_rx exited; is the Airspy free?" >&2; exit 1; }

fails=0
for pause in $PAUSES; do
  snap; A_DMA=$DMA; A_SENT=$SENT; A_SKIP=$SKIP
  kill -STOP "$RX_PID"
  sleep "$pause"
  snap; B_DMA=$DMA; B_SENT=$SENT
  kill -CONT "$RX_PID"
  sleep 2
  snap; C_DMA=$DMA; C_SENT=$SENT; C_SKIP=$SKIP

  made=$(delta "$A_DMA" "$C_DMA")
  sent=$(delta "$A_SENT" "$C_SENT")
  skipped=$(delta "$A_SKIP" "$C_SKIP")
  unaccounted=$(( made - sent - skipped ))
  after_made=$(delta "$B_DMA" "$C_DMA")
  after_sent=$(delta "$B_SENT" "$C_SENT")

  verdict=PASS
  [ "${unaccounted#-}" -le 16 ] || verdict=FAIL
  [ $(( after_sent * 10 )) -ge $(( after_made * 9 )) ] || verdict=FAIL
  [ "$verdict" = PASS ] || fails=$((fails + 1))
  printf "pause %3s s: made %8d  sent %8d  skipped %8d  unaccounted %6d | after resume: sent %6d of %6d made  %s\n" \
    "$pause" "$made" "$sent" "$skipped" "$unaccounted" "$after_sent" "$after_made" "$verdict"
  sleep 3
done

if [ "$fails" -eq 0 ]; then
  echo "All pauses PASS: every block accounted for, streaming resumed at once."
else
  echo "$fails pause(s) FAILED."
  exit 1
fi
