#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build the patched Airspy firmware inside a Docker container, with the
# GNU ARM 4.7-2013q3 toolchain the Airspy wiki requires.
#
# Works on Intel and Apple Silicon Macs with Docker Desktop, and on x86
# Linux. Nothing is installed on the host apart from the output.
#
# Usage:
#   ./build-airspy-fw.sh [patch ...]
#
# With no arguments it applies every 0*.patch file in the patches/ folder
# next to this script, in name order (0001-..., 0002-...). If there is no
# such folder, it takes the 0*.patch files next to the script instead.
#
# Output, in ./out (under the folder you run it from):
#   airspy_rom_to_ram.bin   the firmware to flash with airspy_spiflash -w
#   build.log               full build log
#   ram_map.txt             how the build uses each RAM bank (needs ram_map.py
#                           in tools/ or next to this script)
#   build-info/             the ELF and map files of both cores, for size checks
#
# The toolchain is downloaded once into ./cache and reused on later runs.
# If Launchpad is down, download the Linux tarball yourself from
#   https://launchpad.net/gcc-arm-embedded/4.7/4.7-2013-q3-update
# and put it in ./cache (keep the .tar.bz2 name).
#
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"

if [ $# -gt 0 ]; then
  PATCHES=("$@")
elif ls "$HERE"/patches/0*.patch >/dev/null 2>&1; then
  PATCHES=("$HERE"/patches/0*.patch)
else
  PATCHES=("$HERE"/0*.patch)
fi
for p in "${PATCHES[@]}"; do
  if [ ! -f "$p" ]; then
    echo "Patch not found: $p (put the .patch files in patches/ next to this script)" >&2
    exit 1
  fi
done

RAM_MAP=""
for c in "$HERE/tools/ram_map.py" "$HERE/ram_map.py"; do
  if [ -f "$c" ]; then RAM_MAP="$c"; break; fi
done

if ! docker info >/dev/null 2>&1; then
  echo "Docker is not running. Start Docker Desktop and retry." >&2
  exit 1
fi

TC_FILE="gcc-arm-none-eabi-4_7-2013q3-20130916-linux.tar.bz2"
TC_URL="https://launchpad.net/gcc-arm-embedded/4.7/4.7-2013-q3-update/+download/$TC_FILE"
CACHE="$(pwd)/cache"
OUT="$(pwd)/out"
mkdir -p "$CACHE" "$OUT"

# Download the toolchain on the host (retries, then an integrity check),
# so a flaky download never wastes a container run.
if [ ! -f "$CACHE/$TC_FILE" ]; then
  echo "Downloading GNU ARM 4.7-2013q3 from Launchpad (retries automatically)..."
  if ! curl -fL --retry 6 --retry-delay 10 --retry-all-errors \
         -o "$CACHE/$TC_FILE.part" "$TC_URL"; then
    rm -f "$CACHE/$TC_FILE.part"
    echo "Launchpad download failed. Try again later, or download the Linux tarball from" >&2
    echo "  https://launchpad.net/gcc-arm-embedded/4.7/4.7-2013-q3-update" >&2
    echo "and put it in $CACHE" >&2
    exit 1
  fi
  mv "$CACHE/$TC_FILE.part" "$CACHE/$TC_FILE"
fi

if ! tar tjf "$CACHE/$TC_FILE" >/dev/null 2>&1; then
  echo "$CACHE/$TC_FILE was not a valid .tar.bz2 (incomplete or failed download)." >&2
  echo "Deleted it. Run this script again." >&2
  rm -f "$CACHE/$TC_FILE"
  exit 1
fi

rm -f "$OUT/airspy_rom_to_ram.bin" "$OUT/ram_map.txt"
rm -rf "$OUT/patches" "$OUT/tools" "$OUT/build-info"
mkdir -p "$OUT/patches" "$OUT/tools"
cp "${PATCHES[@]}" "$OUT/patches/"
echo "Patches:"
for p in "${PATCHES[@]}"; do echo "  $(basename "$p")"; done
if [ -n "$RAM_MAP" ]; then
  cp "$RAM_MAP" "$OUT/tools/ram_map.py"
else
  echo "(ram_map.py not found in tools/ or next to this script: no RAM report this time)"
fi

echo "Building in a 32-bit Debian container (the first run downloads a Debian image; expect a few minutes on Apple Silicon)..."

# The 2013 toolchain is a 32-bit Linux build, so the container is linux/386.
docker run --rm --platform linux/386 -v "$OUT":/out -v "$CACHE":/cache:ro debian:bookworm \
  bash -c 'set -euo pipefail
    echo "== Installing build tools"
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends \
      git make python3 python3-git python-is-python3 bzip2 ca-certificates >/dev/null

    echo "== Unpacking GNU ARM 4.7-2013q3"
    cd /tmp
    tar xjf /cache/gcc-arm-none-eabi-4_7-2013q3-20130916-linux.tar.bz2
    export PATH=/tmp/gcc-arm-none-eabi-4_7-2013q3/bin:$PATH
    arm-none-eabi-gcc --version

    echo "== Fetching firmware source and applying the patches"
    # Throwaway identity for this container: git am (and git am --abort) need one
    git config --global user.name build
    git config --global user.email build@localhost
    git clone -q https://github.com/airspy/airspyone_firmware.git fw
    cd fw
    git -c advice.detachedHead=false checkout -q -b stats cf1a374
    if ! git am -q --keep-cr /out/patches/*.patch; then
      echo "== A patch did not apply byte for byte (its Windows line endings were"
      echo "== probably lost in transfer). Retrying with --ignore-whitespace."
      git am --abort
      git am -q --keep-cr --ignore-whitespace /out/patches/*.patch
    fi
    git log --oneline -4

    echo "== Building libopencm3"
    make -C libopencm3
    make -C libopencm3 install

    echo "== Building firmware"
    make

    echo "== Sizes (send these if anything looks off)"
    arm-none-eabi-size airspy_m0/airspy_m0.elf airspy_rom_to_ram/airspy_rom_to_ram.elf
    cp airspy_rom_to_ram/airspy_rom_to_ram.bin /out/

    mkdir -p /out/build-info
    cp airspy_m0/airspy_m0.elf airspy_m0/airspy_m0.map \
       airspy_rom_to_ram/airspy_rom_to_ram.elf airspy_rom_to_ram/airspy_rom_to_ram.map /out/build-info/
    if [ -f /out/tools/ram_map.py ]; then
      echo "== RAM use by bank (also saved as out/ram_map.txt)"
      python3 /out/tools/ram_map.py . > /out/ram_map.txt \
        && cat /out/ram_map.txt \
        || echo "(RAM report failed; the firmware itself built fine)"
    fi
  ' 2>&1 | tee "$OUT/build.log"

rm -rf "$OUT/patches" "$OUT/tools"
echo
echo "Done: $OUT/airspy_rom_to_ram.bin"
[ -f "$OUT/ram_map.txt" ] && echo "RAM report: $OUT/ram_map.txt"
echo "Flash it with: airspy_spiflash -w out/airspy_rom_to_ram.bin"
