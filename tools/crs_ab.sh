#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# crs_ab.sh - A/B test the ADC bias current (CRS) on an Airspy running a
# firmware build with patch 0003.
#
# For each round it sets every CRS value in turn, takes a short raw capture,
# checks that the firmware really used that value, and finally compares all
# captures with adc_compare.py. Repeating rounds shows how much results move
# between identical captures, so real differences stand out.
#
# Usage: ./crs_ab.sh [-a rate_hz] [-f MHz] [-g gain] [-t seconds] [-k rounds]
#                    [-c "0 1 2"] [-p 0|1] [-o dir]
#   -a  ADC sample rate in Hz        (default 24000000, the rate CRS matters for)
#   -f  frequency in MHz              (default 1090)
#   -g  linearity gain 0..21          (default 0)
#   -t  seconds per capture           (default 2)
#   -k  rounds                        (default 3)
#   -c  CRS values to compare         (default "0 1 2"; the first is the reference)
#   -p  packing 0 or 1                (default: 1 above 20 MSPS, else 0)
#   -o  output directory              (default ./crs_ab_<date-time>)
#
# Connect only the Airspy under test. Nothing else may be streaming from it.
# The ADC current is set back to auto at the end.

set -u

RATE=24000000
FREQ=1090
GAIN=0
SECS=2
ROUNDS=3
CRS_LIST="0 1 2"
PACK=""
OUT=""

while getopts "a:f:g:t:k:c:p:o:h" opt; do
  case "$opt" in
    a) RATE=$OPTARG ;;
    f) FREQ=$OPTARG ;;
    g) GAIN=$OPTARG ;;
    t) SECS=$OPTARG ;;
    k) ROUNDS=$OPTARG ;;
    c) CRS_LIST=$OPTARG ;;
    p) PACK=$OPTARG ;;
    o) OUT=$OPTARG ;;
    *) sed -n '2,22p' "$0"; exit 1 ;;
  esac
done

HERE=$(cd "$(dirname "$0")" && pwd)
[ -n "$OUT" ] || OUT="./crs_ab_$(date +%Y%m%d-%H%M%S)"
[ -n "$PACK" ] || { if [ "$RATE" -gt 20000000 ]; then PACK=1; else PACK=0; fi; }

# Tools: airspy_stats from this folder or the current one, else from PATH
STATS=""
for c in "$HERE/airspy_stats" "./airspy_stats"; do
  [ -x "$c" ] && { STATS=$c; break; }
done
[ -n "$STATS" ] || STATS=$(command -v airspy_stats || true)
RX=$(command -v airspy_rx || true)
PY=$(command -v python3 || true)
[ -n "$STATS" ] || { echo "airspy_stats not found (build it next to this script)"; exit 1; }
[ -n "$RX" ] || { echo "airspy_rx not found (install the Airspy host tools)"; exit 1; }
[ -n "$PY" ] || { echo "python3 not found"; exit 1; }
[ -f "$HERE/adc_compare.py" ] || { echo "adc_compare.py must be next to this script"; exit 1; }

# airspy_rx -t 5 counts 12-bit samples: N samples = 1.5*N bytes. Packed files
# hold exactly N samples; unpacked 16-bit files hold 0.75*N.
if [ "$PACK" = 1 ]; then
  NSAMP=$(awk -v r="$RATE" -v t="$SECS" 'BEGIN{printf "%d", r*t}')
else
  NSAMP=$(awk -v r="$RATE" -v t="$SECS" 'BEGIN{printf "%d", r*t*4/3}')
fi

mkdir -p "$OUT" || exit 1
LOG="$OUT/capture.log"
: > "$LOG"

# Firmware check (also refuses if more than one Airspy is connected)
if ! "$STATS" -c auto >>"$LOG" 2>&1; then
  echo "Cannot set the ADC current:"; tail -n 3 "$LOG"; exit 1
fi

capture() { # file
  "$RX" -r "$1" -t 5 -p "$PACK" -a "$RATE" -f "$FREQ" -g "$GAIN" -n "$NSAMP" >>"$LOG" 2>&1
}

echo "ADC $RATE Hz, $FREQ MHz, gain $GAIN, packing $PACK, ${SECS}s per capture,"
echo "$ROUNDS rounds of CRS: $CRS_LIST. Files and log in $OUT"

# Warm-up capture, discarded: the first stream after power-up can differ
capture /dev/null || { echo "airspy_rx failed:"; tail -n 5 "$LOG"; exit 1; }

FILES=""
r=1
while [ "$r" -le "$ROUNDS" ]; do
  for c in $CRS_LIST; do
    f="$OUT/crs${c}_r${r}.raw"
    if ! "$STATS" -c "$c" >>"$LOG" 2>&1; then
      echo "Setting CRS $c failed:"; tail -n 3 "$LOG"; exit 1
    fi
    if ! capture "$f"; then
      echo "airspy_rx failed:"; tail -n 5 "$LOG"; "$STATS" -c auto >/dev/null 2>&1; exit 1
    fi
    used=$("$STATS" -r 2>>"$LOG" | sed -n 's/.*adc_crs_active=\(0x[0-9a-fA-F]*\).*/\1/p')
    used_crs=$(( ${used:-0xff} & 255 ))
    if [ "$used_crs" != "$c" ]; then
      if [ -n "$used" ]; then
        echo "Round $r: asked for CRS $c but the firmware used CRS $used_crs. Stopping."
      else
        echo "Round $r: could not read which CRS the firmware used. Stopping."
      fi
      "$STATS" -c auto >/dev/null 2>&1
      exit 1
    fi
    printf "round %s CRS %s: %s (%s bytes)\n" "$r" "$c" "$f" "$(wc -c < "$f" | tr -d ' ')"
    FILES="$FILES $f"
  done
  r=$((r + 1))
done

"$STATS" -c auto >>"$LOG" 2>&1 && echo "ADC current set back to auto."
echo
# shellcheck disable=SC2086
"$PY" "$HERE/adc_compare.py" -r "$RATE" $FILES
echo
echo "Captures use $(du -sh "$OUT" | cut -f1); delete them with: rm -r $OUT"
