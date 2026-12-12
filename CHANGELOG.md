# Changelog

## Patches 0008 and 0009 (2026-12-12)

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
