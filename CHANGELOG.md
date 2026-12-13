# Changelog

## v1.1.0 (2026-12-13)

Patches 0001 to 0013, with the tool, build and documentation changes in
the sections below, down to v1.0.0. Released after both stations ran
0001-0013 for 17 hours with no block lost, late or corrupted, no stall
restarts and no watchdog resets. The release's firmware is built by
GitHub from the tagged source and reads `v1.0.0-rc10-6-21-ge877ebb`.

## Automatic builds (2026-12-12)

- Every push to `main` and every pull request is built on GitHub with the
  documented toolchain (`.github/workflows/build.yml`), and the tools are
  built on Linux and macOS with warnings as errors. Publishing a release
  attaches `airspy_rom_to_ram.bin` and its `.sha256`, built from the
  tagged source.
- `build-airspy-fw.sh` checks the toolchain against `toolchain.sha256`,
  checks that the USB core fits in its 12,288 bytes, and writes
  `out/airspy_rom_to_ram.bin.sha256`. It applies the patches with a fixed
  identity and each patch's own date, so the same patches give the same
  version string and the same `.bin` wherever they are built. With
  patches 0001 to 0013, `airspy_info` reads `v1.0.0-rc10-6-21-ge877ebb`.

## Patches 0008 to 0013 (2026-12-12)

- The firmware restarts a stalled ADC and DMA in place: about every
  0.12 s while streaming, the main core checks that a new block has
  arrived, and restarts both if none has, without a reset (0008). It
  counts each restart in `stream_restarts` (stats version 5). If three
  restarts in a row bring no samples, the watchdog resets the Airspy and
  the reset is recorded as being for a stalled stream.
- Stall tests for `airspy_stats -T`: `dma-stop`, `adc-stop` and
  `stream-dead`.
- `airspy_stats` shows stall restarts per interval (`STALLED, restarted
  xN`), in the health line, the totals, `-r` and the JSON file
  (`stall_restarts`, and `stall_reset` under `watchdog`), and from now on
  reads firmware newer than itself instead of refusing it.
- Blocks still unsent when a decoder stops the stream are counted in
  `skipped_at_stop`, not `skipped`, and stops in `stream_stops` (0009,
  stats version 6). `skipped` now means only real loss, and once a stream
  has stopped, published = sent + skipped + skipped at stop exactly.
  Before, each stop also counted one block as sent that never left, and
  dropped 13 blocks (packed) from the counts.
- `airspy_stats` shows blocks left at a stop (`at stop N`), in the totals,
  `-r` and the JSON file (`skipped_at_stop`, `stream_stops`).
- Sending starts once the tuner is set up (0010). The USB core sets the
  tuner up after the ADC has started, which takes 2.7 to 8.5 ms (1 to 6
  filter-calibration tries), and most starts made more blocks meanwhile
  than the ring keeps: decoders lost the excess as skipped blocks, got
  samples from the setup, and could get the first block late or
  overwritten. Those blocks are now never sent and counted in
  `skipped_at_start` (stats version 7), and their range, descriptor and
  hot flags are left out. This was the "first stream after power-up" and
  the clip at a start in Known behaviour.
- `tools/airspy_start.c`: starts and stops the stream without reading it
  and times each start.
- `airspy_stats` shows blocks made during the setup (`at start N`), in
  the totals, `-r` and the JSON file (`skipped_at_start`).
- The main core's load and its slowest block move (0011, stats version
  8), shown by `airspy_stats` as `m4` and in the health line.
- RF level meter (0012, stats version 9): the main core measures a slice
  of every block it moves, as spare time allows, and counts slice power
  in 1 dB steps and the DC offset. `airspy_stats` shows the noise level,
  a floor, the busiest 1% and the DC offset per interval (`rf`), in the
  totals and in the JSON file. It matched `adc_headroom.py` within 0.2 dB.
- The USB core's table of USB requests is a constant instead of being
  filled in at start-up (0013). Nothing changes in how the Airspy
  behaves; the USB core gets 132 bytes more room for later changes (168
  of 12,288 free, against 36).
- fa-funnel 1.0.31 adds a Stall restarts column to its Airspy health card.

## Tools (2026-12-12)

- `airspy_stats -j FILE` writes the counters to a JSON file after every
  poll (format 1: device, interval and polled counters, sample rate,
  uptime and watchdog state), and `-Q` drops the per-interval lines.
- `tools/airspy-stats.service` runs it in the background, keeping
  `/run/airspy-stats/stats.json` for fa-funnel's Airspy health card
  (fa-funnel 1.0.28 and later).
- With `-j`, airspy_stats keeps running on stock firmware, marks the
  Airspy `"custom_firmware": false`, and starts counting as soon as the
  custom firmware is flashed (and stops when it's flashed back).

## Documentation (2026-12-12)

- README and release notes: a Known behaviour section for the counts a
  decoder start or stop leaves (skipped blocks, the first stream after
  power-up, an occasional `clip` at a start), and "healthy reads 0" now
  says "in steady state".
- In-service results for all seven patches on two stations, including 10
  hours at 24 MSPS.

## v1.0.0 (2026-12-11)

First release. Seven patches on airspyone_firmware `cf1a374`.

### Added

- `AIRSPY_GET_STATS` (vendor request 28): streaming and ADC health
  counters, read by `tools/airspy_stats` (0001).
- `hot` counter from the ADC's window comparator: blocks with a sample
  past -3 dBFS (0002).
- ADC bias current (CRS) picked from the sample rate, CRS 1 at 24 MSPS;
  `AIRSPY_SET_ADC_CRS` (vendor request 29) to override it (0003).
- Watchdog on both cores, reset history kept through a reset, boot-loop
  guard, and `AIRSPY_TEST_CRASH` (vendor request 30) to test it (0004).
- 64 KiB send ring with in-order catch-up after a USB stall, 32-bit block
  sequence numbers, and the `m4_slow_blocks` counter (0005).
- Send ring doubled to 128 KiB across both local SRAM banks, with a slot
  table in the shared page (0006).
- Tools: `airspy_stats`, `airspy_stall`, `long_stall_test.sh`,
  `crs_ab.sh`, `adc_compare.py`, `adc_headroom.py`, `ram_map.py`,
  `seqsim.c`, and `build-airspy-fw.sh` to build in Docker.

### Fixed during development

- The ADC's start-up flags made the range, descriptor and `hot` counters
  read 1 per stream start on a healthy device; the first DMA block after
  a start is now left out of them (0007).
- An overnight soak found that 16-bit block sequence numbers undercounted
  stalls longer than 32,767 blocks and could leave the USB core idle
  afterwards. 0005 uses 32-bit sequence numbers.
- The first watchdog read the chip's own reset flags to recognise a
  watchdog reset; on the LPC43xx they read 0 after one. 0004 uses a flag
  in RAM instead.
- Two send-ring layouts overflowed the ADC's FIFO on hardware (USB reading
  the bank the DMA was writing, and DMA descriptors in a bank USB reads
  flat out). 0005 keeps USB off the DMA ring and the descriptors in the
  ADC's reserved RAM.
