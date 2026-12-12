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
#   airspy_rom_to_ram.bin.sha256  its SHA-256 (check with shasum -a 256 -c)
#   build.log               full build log
#   ram_map.txt             how the build uses each RAM bank (needs ram_map.py
#                           in tools/ or next to this script)
#   build-info/             the ELF and map files of both cores, for size checks
#
# The toolchain is downloaded once into ./cache and reused on later runs.
# If Launchpad is down, download the Linux tarball yourself from
#   https://launchpad.net/gcc-arm-embedded/4.7/4.7-2013-q3-update
# and put it in ./cache (keep the .tar.bz2 name). Either way it is checked
# against toolchain.sha256 next to this script, and the build stops if it
# differs.
#
# The build is reproducible: the same patches give the same .bin, byte for
# byte, wherever it is built (the GitHub workflow uses this script too), so
# its checksum can be compared with a release's.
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

sha256_of() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1
  else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

# Check the compiler against the checksum kept in the repository: the copy
# every tested release was built with.
TC_SUM="$(sha256_of "$CACHE/$TC_FILE")"
if [ -f "$HERE/toolchain.sha256" ]; then
  TC_WANT="$(awk -v f="$TC_FILE" '$2 == f || $2 == "*" f { print $1; exit }' "$HERE/toolchain.sha256")"
  if [ -z "$TC_WANT" ]; then
    echo "toolchain.sha256 has no line for $TC_FILE." >&2
    exit 1
  fi
  if [ "$TC_SUM" != "$TC_WANT" ]; then
    echo "The toolchain in $CACHE does not match toolchain.sha256:" >&2
    echo "  expected $TC_WANT" >&2
    echo "  found    $TC_SUM" >&2
    echo "Nothing was built. Delete $CACHE/$TC_FILE and run this script again to" >&2
    echo "download it afresh; if it still differs, find out why before building." >&2
    exit 1
  fi
  echo "Toolchain matches toolchain.sha256."
else
  echo "(No toolchain.sha256 next to this script, so the toolchain was not checked."
  echo " Its SHA-256 is $TC_SUM.)"
fi

rm -f "$OUT/airspy_rom_to_ram.bin" "$OUT/airspy_rom_to_ram.bin.sha256" "$OUT/ram_map.txt"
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
    # A fixed identity, and each commit dated by its patch: the patched
    # commits, and so the version string and the .bin, come out the same on
    # every run and every machine.
    git config --global user.name build
    git config --global user.email build@localhost
    git clone -q https://github.com/airspy/airspyone_firmware.git fw
    cd fw
    git -c advice.detachedHead=false checkout -q -b stats cf1a374
    if ! git am -q --keep-cr --committer-date-is-author-date /out/patches/*.patch; then
      echo "== A patch did not apply byte for byte (its Windows line endings were"
      echo "== probably lost in transfer). Retrying with --ignore-whitespace."
      git am --abort
      git am -q --keep-cr --ignore-whitespace --committer-date-is-author-date /out/patches/*.patch
    fi
    git log --oneline -4
    echo "== Firmware version (airspy_info shows this): $(git describe --tags --always --dirty --long) $(git show -s --format=%ai | cut -d" " -f1)"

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

# The USB core's code and initialised data must fit in 12,288 bytes: its
# variables start at the 12 KiB mark of its 16 KiB bank (README, section 2).
M0_LIMIT=12288
M0_USED="$(awk '$NF == "airspy_m0/airspy_m0.elf" && $1 ~ /^[0-9]+$/ { print $1 + $2; exit }' "$OUT/build.log")"
if [ -z "$M0_USED" ]; then
  echo "Could not find the USB core's size in build.log." >&2
  exit 1
fi
if [ "$M0_USED" -gt "$M0_LIMIT" ]; then
  echo "USB core: $M0_USED of $M0_LIMIT bytes for code and initialised data, $((M0_USED - M0_LIMIT)) over" | tee -a "$OUT/build.log"
  rm -f "$OUT/airspy_rom_to_ram.bin"
  echo "The USB core is too big, so the .bin was deleted: nothing to flash." >&2
  exit 1
fi
echo "USB core: $M0_USED of $M0_LIMIT bytes for code and initialised data, $((M0_LIMIT - M0_USED)) free" | tee -a "$OUT/build.log"

BIN_SUM="$(sha256_of "$OUT/airspy_rom_to_ram.bin")"
echo "$BIN_SUM  airspy_rom_to_ram.bin" > "$OUT/airspy_rom_to_ram.bin.sha256"

echo
echo "Done: $OUT/airspy_rom_to_ram.bin"
echo "SHA-256: $BIN_SUM (also in out/airspy_rom_to_ram.bin.sha256)"
[ -f "$OUT/ram_map.txt" ] && echo "RAM report: $OUT/ram_map.txt"
echo "Flash it with: airspy_spiflash -w out/airspy_rom_to_ram.bin"
