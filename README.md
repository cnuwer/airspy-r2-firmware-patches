# Airspy R2 firmware enhancements

[![Build](https://github.com/cnuwer/airspy-r2-firmware-patches/actions/workflows/build.yml/badge.svg)](https://github.com/cnuwer/airspy-r2-firmware-patches/actions/workflows/build.yml)

The Airspy R2 is a software-defined radio receiver. Inside it, a tuner chip
picks out a slice of the radio spectrum, a 12-bit analog-to-digital
converter (ADC) samples it up to 20 or 24 million times a second, and an
NXP LPC4370 microcontroller passes those samples to your computer over USB.
That microcontroller runs Airspy's open-source firmware on two cores: a
**main core** (ARM Cortex-M4) that collects the samples from the ADC, and a
**USB core** (Cortex-M0) that sends them to the computer.

The stock firmware streams well, but you can't see inside it. If samples
are lost or damaged inside the Airspy, nothing on the computer tells you.
If the firmware ever hangs, the receiver stays plugged in but goes silent.
And it can only hold about half a millisecond of samples if the computer
is briefly slow to collect them.

These thirteen patches to Airspy's firmware ([airspyone_firmware], commit
`cf1a374`) add seven improvements. Your existing software (airspy_adsb,
airspy_rx, SDR++, dump1090 and so on) needs no changes: the Airspy looks
and streams the same. The new features are reached through a few extra USB
requests that only the tools in this repository use.

This is an independent project, not affiliated with or endorsed by Airspy.
Flashing it is at your own risk; section 5 covers getting back to stock
firmware, even from a device that no longer shows up on USB.

[airspyone_firmware]: https://github.com/airspy/airspyone_firmware

![How samples flow from the ADC to the host, stock firmware against the patches](docs/sample-path.png)

## What's new, in plain terms

| Enhancement | What it does | Why it matters | What you do |
|---|---|---|---|
| **Health counters** (patches 0001, 0007, 0009, 0010) | The Airspy counts every block of samples it makes, and what happened to it: sent, lost, or sent while being overwritten. Blocks made while the tuner is set up at a start, and blocks still waiting when a decoder stops, are counted apart, not as lost. It also counts ADC and DMA errors. A healthy Airspy reads 0 on every loss and error counter, starts and stops included (see [Known behaviour](#known-behaviour)). | Lost or corrupted samples inside the receiver used to be invisible. | Run `airspy_stats` next to your decoder. |
| **Overload gauge, "hot"** (0002) | Counts blocks where the signal came within 3 dB of the tuner's limit. | Too much gain makes the tuner compress strong signals, which hurts reception. The ADC's own clip flags never catch it, because the tuner saturates first. | Watch the `hot` percentage when choosing gain. |
| **ADC current matched to the sample rate** (0003) | At 24 MSPS the ADC now gets the bias current NXP specifies for that speed. Nothing changes at 20 MSPS or below. | Halves the ADC's step-size error at 24 MSPS. | Nothing; it's automatic. `airspy_stats -c` can override it. |
| **Watchdog** (0004) | If the firmware ever hangs or crashes, the Airspy resets itself within about 5 s, reconnects, and records why. | A crash used to leave the receiver dead until someone unplugged it. | Nothing. Make sure your decoder restarts after a USB reconnect. `airspy_stats` shows the reset history. |
| **Stalled-stream restart** (0008) | If samples stop coming from the ADC while the firmware itself keeps running, the Airspy restarts the ADC within about a quarter of a second, without a reset, and counts it. If three restarts don't help, the watchdog resets it. | A stream that stopped this way would have stayed silent until the decoder was restarted. It has never been seen; this is insurance. | Nothing. `airspy_stats` shows `stream_restarts`, which should stay 0. |
| **RF level meter** (0011, 0012) | While your decoder runs, the Airspy measures the signal it receives: the noise level, the level of the busiest 1% (aircraft) and the ADC's DC offset, every few seconds. It also reports how busy its main core is. | LNA, filter, gain and antenna changes become numbers you can compare over days, on more than one station, without stopping a decoder for a capture. | Watch `rf` in `airspy_stats`, or the JSON file. |
| **Bigger buffer with catch-up** (0005, 0006) | The Airspy keeps four times as much data waiting for USB, and after a hiccup it sends what piled up in order instead of jumping ahead. | In tests, pauses on the computer of up to 1.5 ms (16-bit) or 2.5 ms (packed), which cost stock firmware hundreds of corrupted blocks, now cost nothing. Longer ones are counted exactly. | Nothing. `airspy_stall` measures it. |

Tested on three Airspy R2s: a spare on a macOS host, through every test
in this README, and two in service on Linux ADS-B stations (airspy_adsb,
packed). The first ran alongside an identical station left on stock
firmware: it sent 348 million blocks without losing one, and decoded as
well as before. Both ran 0001-0007 at 20 MSPS (one also for 10 hours at
24 MSPS), and both have run 0001-0013 since December 12: over their first
17 hours, each sent about 300 million blocks with none lost, late or
corrupted, no stall restarts and no watchdog resets. 0008 to 0013 were
also tested on the spare
(see [What was and wasn't verified](#what-was-and-wasnt-verified)). The
tools run on Linux (including Raspberry Pi) and macOS.

## Quick start

1. **Back up** the firmware you have now (the first 64 KiB of the Airspy's
   flash; its calibration data lives elsewhere and is never touched):

       airspy_spiflash -r my_backup.bin -l 65536

2. **Get the firmware.** Either download `airspy_rom_to_ram.bin` from this
   repository's Releases page (check it with the `.sha256` file next to
   it; GitHub builds it from the release's source, and a build of your own
   gives the same checksum), or build it yourself. With Docker installed, from the top of this
   repository run:

       ./build-airspy-fw.sh

   It applies every patch in `patches/` and leaves
   `out/airspy_rom_to_ram.bin` (section 2 has the details).
3. **Flash** it (your build's `out/` copy, or the downloaded file), then
   unplug and replug the Airspy:

       airspy_spiflash -w out/airspy_rom_to_ram.bin

4. **Build the reader** and check the new firmware answers:

       cd tools
       cc -O2 -Wall -o airspy_stats airspy_stats.c $(pkg-config --cflags --libs libusb-1.0)
       ./airspy_stats -r

   The first line should include `version=9`.
5. **Use it:** start your decoder as usual, then `./airspy_stats -i 60`.

To go back, flash your backup: `airspy_spiflash -w my_backup.bin`
(section 5 covers recovery if the Airspy stops showing up on USB).

You need Airspy's host tools (`airspy_rx`, `airspy_spiflash`; the `airspy`
package on Debian, Ubuntu and Raspberry Pi OS) and libusb 1.0 with its
headers (`libusb-1.0-0-dev` on Debian-based systems) plus `pkg-config`.

## Using airspy_stats

`airspy_stats` reads the counters over USB. It never takes over the
device, so it runs safely alongside airspy_adsb or any other program that
is streaming from the same Airspy. On macOS, start the streaming program
first. If it can't open the device, run it with `sudo` (or install
Airspy's udev rules on Linux).

| Command | What it does |
|---|---|
| `./airspy_stats -i 60` | One line per minute per Airspy. Ctrl-C prints totals. |
| `./airspy_stats -r` | All raw counters once, as `name=value`. |
| `./airspy_stats -s 4513 -i 60` | One device, picked by the last digits of its serial. |
| `nohup ./airspy_stats -i 300 >> airspy.log 2>&1 &` | Long-term log, every 5 minutes, that keeps running after you log out (`-n 288` stops it after a day; `pkill -x airspy_stats` stops it early and writes totals). On a Mac, put `caffeinate -i` after `nohup` so it doesn't sleep. |
| `./airspy_stats -i 10 -Q -j stats.json` | Also write the counters to a JSON file after every poll (`-j`), without a line per interval (`-Q`). This is what the service below runs. |
| `./airspy_stats -c 1` / `-c auto` | Set the ADC current (CRS 0-4), or return it to automatic. |
| `./airspy_stats -T m4-hang` | Crash the Airspy on purpose to test the watchdog, or stall its stream to test the restart (`dma-stop`, `adc-stop`, `stream-dead`, while streaming). Spare units only. |

When it starts, it prints a health line for each Airspy:

    B58069DC390D4513: ADC 20.000 MSPS, current setting auto, last start used CRS 0 (auto)
    B58069DC390D4513: up 3h12m, watchdog on, 0 watchdog resets since it last started normally

Then one line per interval, for example over one minute in packed mode:

    08:15:00 B58069DC390D4513 RX  packed  20.00 MSPS | sent 292969 skipped 0 late 0 (0.00%) overrun 0 | hot 1520 (0.52%) | crs 0 | clip hi 0 lo 0 | fifo 0 dma 0

| Column | Meaning | Normal | When to worry |
|---|---|---|---|
| `RX` / `off` | Whether the Airspy is streaming | `RX` while your decoder runs | |
| `packed` / `16bit` | Sample format on USB | Either | |
| MSPS | Sample rate measured on the device | 20.00 (or your rate) | Noticeably below the rate you set |
| `sent` | Blocks sent to the computer | Steady | |
| `skipped` | Blocks lost inside the Airspy: the computer didn't collect them in time | 0 | Any. The computer's USB fell behind for longer than the buffer covers. |
| `late`, `overrun` | Blocks sent while being overwritten: damaged data | 0 | Any |
| `hot` | Blocks where the signal came within 3 dB of the tuner's limit | Up to a few percent (strong nearby signals) | A high, steady percentage: lower the gain |
| `crs` | ADC bias current in use (`forced` if set by hand) | 0 at 20 MSPS or less, 1 at 24 | |
| `clip hi`, `lo` | Blocks with a sample at the ADC's absolute limits | 0 | Rarely moves: the tuner limits first |
| `fifo` | The ADC's input buffer overflowed: samples dropped before they reached the Airspy's own buffer | 0 | Any |
| `dma`, `dscr-err` | Hardware errors moving samples; `dscr-err` means a sample was converted before the ADC was fully awake | 0 | Any |
| `m4-behind`, `m4-slow` | The main core fell behind (shown only when it happens) | absent | Any |
| `STALLED, restarted` | The stream stopped and the firmware restarted it (patch 0008; shown only when it happens) | absent | Any: samples stopped coming from the ADC for 0.12 s or more |
| `m4` | How busy the main core was moving samples (patch 0011) | About 74% at 20 MSPS packed, 60% at 20 MSPS 16-bit, 87% at 24 MSPS packed | Well above those, or with `m4-slow` |
| `rf floor`, `med`, `top`, `dc` | Signal level from the RF level meter (patch 0012), in dBFS: `med` is the noise level, `floor` a steadier figure about 0.8 dB under it, `top` the busiest 1% of the time (aircraft); `dc` is the ADC's DC offset in codes. `(N% measured)` appears when the meter left blocks out because the main core was busy | Depends on your antenna, LNA and gain; DC about +8 at 20 MSPS, +15 at 24 | A `med` that climbs with nothing changed: new interference or a failing LNA |
| `at start` | Blocks made while the tuner was being set up at a start (patch 0010; shown only when it happens). Never sent, and not a loss | 10 to 40 per start | |
| `at stop` | Blocks still unsent when the decoder stopped the stream (patch 0009; shown only when it happens). Not a loss: the decoder had stopped reading | A few with `airspy_rx -n`, hundreds when airspy_adsb stops | |
| `restarted` | The stream was stopped and started in that interval | | Its counts cover only part of the interval |

The counters are counts of **blocks**: 8192 samples unpacked, 4096 packed.
Every ADC start converts a few samples before the ADC has fully woken up;
patch 0007 leaves the first block after each start out of the range,
descriptor and `hot` counters, so they read 0 on a healthy device.

### Run it as a service, and see it in fa-funnel

`tools/airspy-stats.service` runs airspy_stats in the background, polling
every 10 seconds and keeping the counters in `/run/airspy-stats/stats.json`.
[fa-funnel](https://github.com/cnuwer/fa-funnel) 1.0.28 and later reads
that file and shows an Airspy health table and status chip on its page,
for the comparison site too when it has the same setup. On a Linux
station, in `tools/`:

    cc -O2 -Wall -o airspy_stats airspy_stats.c $(pkg-config --cflags --libs libusb-1.0)
    sudo install -m 755 airspy_stats /usr/local/bin/airspy_stats
    sudo install -m 644 airspy-stats.service /etc/systemd/system/
    sudo systemctl daemon-reload
    sudo systemctl enable --now airspy-stats

`systemctl status airspy-stats` should show it running, and
`/run/airspy-stats/stats.json` should appear within 10 seconds. The JSON
file (format 1) holds, per Airspy: its serial, sample rate, packing,
uptime and watchdog state; `device`, the counters since the Airspy
started; `interval`, the changes over the last poll; and `polled`, the
totals since airspy_stats started, carried across device resets. With
patch 0008, each set of counters has `stall_restarts` (`null` before),
and the watchdog part says whether the last reset was for a stalled
stream (`stall_reset`). With patch 0009, they also have
`skipped_at_stop` and `stream_stops`, and with 0010 `skipped_at_start`.
With 0011, `m4_block_max_us` and, per interval, `m4_load_pct`; with 0012,
`rf` objects (since the Airspy started, and per interval) with
`floor_dbfs`, `median_dbfs`, `top_dbfs`, `dc_codes`, and the slices
measured and skipped. Each poll
is one small USB control request, which the firmware answers in
microseconds while streaming carries on.

With `-j`, airspy_stats keeps running when an Airspy has stock firmware:
the file lists it with `"custom_firmware": false`, and fa-funnel shows
nothing for it. It checks again on every poll, so flashing the custom
firmware (or going back to stock) shows up within one interval, without
restarting the service.

### Known behaviour

With all ten patches, a healthy Airspy reads 0 on every loss and error
counter, starts and stops included. Builds without 0009 and 0010 showed a
few counts around a decoder starting or stopping:

- **Skipped blocks at a decoder stop** (counted as `at stop` from 0009). A
  decoder stops reading a moment before it tells the Airspy to stop
  streaming, so the blocks made in between go uncollected: about 490 (a
  tenth of a second) when airspy_adsb was stopped (section 11).
- **Skipped, late and overrun blocks at a start** (counted as `at start`
  from 0010). The tuner is set up after the ADC has started, and nothing
  can be sent meanwhile; most starts made more blocks than the ring
  keeps. Twice, on two stations, the first stream after power-up began
  with 7 skipped, 1 late and 1 overrun block. Power-up had nothing to do
  with it: starts are rare in service, so those were the ones seen
  (section 12).
- **`clip hi 1 lo 1` at a decoder start** (left out from 0010). Once in 8
  starts on one station and once in 4 on another, as airspy_adsb started.
  On the spare, every such flag at a start came during the tuner setup.
  Why `hot` sometimes didn't tick with them isn't known.

### Everyday recipes

- **Is my receiver losing samples?** Run `./airspy_stats -i 60` for an hour
  or more while your decoder runs. `skipped`, `late`, `overrun` and `fifo`
  should stay at 0. If they don't, look at the computer's USB: other busy
  devices on the same USB 2.0 link, or (on a Raspberry Pi) the USB buffer
  memory limit (section 4).
- **Is my gain too high?** Watch `hot`. A few percent from strong, close
  aircraft is normal. A high, steady percentage means the tuner is
  overloaded: lower the gain a step at a time until it drops. For a direct
  measurement, stop your decoder for a moment and take a short capture
  with `adc_headroom.py` (end of this file).
- **Did my Airspy reset?** The health line shows the uptime, how many
  watchdog resets happened since the Airspy last started normally, how long
  the previous run lasted, and the core and address of any crash. While
  polling, `airspy_stats` notices the device drop off USB and come back,
  and reports why.
- **Will my decoder survive a watchdog reset?** A reset looks to the
  computer like a quick unplug and replug. On a systemd system, check that
  the decoder's service restarts by itself:
  `systemctl show airspy_adsb -p Restart` should not say `no` (use your
  service's name; `airspy_adsb` is the usual one for airspy_adsb). Check
  the name with `systemctl status airspy_adsb` first: for a service that
  doesn't exist, `show` also says `no`.
- **Did a change at the antenna help?** Note `rf med` and `top` before and
  after, over the same time of day (traffic changes `top`). A lower `med`
  at the same gain means less noise reaching the ADC; with two stations on
  one antenna, compare them side by side. A gain step changes `med` too,
  so compare at the same gain (section 14).
- **How much USB hiccup can my setup ride out?** Stop your decoder, then
  run `./airspy_stall` (16-bit) and `./airspy_stall -p 1` (packed). It
  pauses on purpose and reports what was lost (section 8).

### The other tools

| Tool | What it's for |
|---|---|
| `build-airspy-fw.sh` | Builds the firmware in Docker with Airspy's documented compiler, on a Mac or x86 Linux. Applies every `0*.patch` in `patches/`, in order. |
| `airspy_start` (`airspy_start.c`) | Starts and stops the stream without reading it, and reports for each start how long the tuner setup took, how many blocks were made meanwhile, and any ADC flags (section 12). Stop your decoder first. Builds like `airspy_stats`. |
| `airspy_stall` (`airspy_stall.c`) | Streams and pauses the computer on purpose, to measure how long a USB stall the Airspy rides out. It takes over the device, so stop your decoder first. Builds like `airspy_stats`. |
| `adc_headroom.py` | Analyzes a short raw capture: peak and average level, and headroom to the ADC's limits. Plain Python 3. |
| `adc_compare.py` | Compares raw captures (packed or not): noise, linearity (DNL), and with numpy the spectrum and spurs. |
| `crs_ab.sh` | Captures with each ADC current setting in turn and compares them (section 6). |
| `long_stall_test.sh` | Pauses `airspy_rx` for several seconds at a time and checks that the firmware accounts for every block and resumes at once (section 8). Stop your decoder first. |
| `ram_map.py` | Shows how a build uses each of the chip's RAM banks and where free space is left. `build-airspy-fw.sh` runs it after every build and saves `out/ram_map.txt`. |

Everything except `build-airspy-fw.sh` lives in `tools/`. Build the C tools
there and run the scripts from there too: `crs_ab.sh` and
`long_stall_test.sh` look for `airspy_stats` in their own folder.

### Compatibility and caveats

- **Host software is unchanged.** libairspy and the programs built on it work as
  before. A few things behave differently:
  - Stock firmware sent one extra block when a stream started, before any
    real samples. This firmware starts with samples taken once the tuner
    is set up: the 2.7 to 8.5 ms of setup are never sent (patch 0010).
  - At 24 MSPS the ADC runs at bias current 1 instead of 0.
  - A watchdog reset looks like a brief unplug and replug.
- **Rebuild `airspy_stats` with the firmware.** A copy from before patch
  0008 refuses firmware with a newer counter layout. From 0008 on, it reads
  newer layouts too and shows the counters it knows.
- **A stalled-stream restart (0008) costs 0.12 to 0.24 s of samples**, a
  gap the decoder sees like a short USB hiccup.
- **Only the R2 has been tested.** The Airspy Mini shares much of this firmware but was not tried.
- **Uptime is approximate.** It counts on the watchdog's own clock, the
  chip's internal RC oscillator, which is only accurate to a percent or
  two. On one unit it ran about 0.25% fast. The block counts follow the
  ADC's crystal clock and are exact.
- **Watchdog boot-loop guard:** if the watchdog fires three times in a row,
  each within 60 s of starting, it stops resetting until the Airspy is
  replugged. That way a bad build can't lock you out of reflashing over USB.

### Glossary

- **ADC**: the analog-to-digital converter that turns the tuner's output
  into numbers (12-bit codes, 0 to 4095).
- **MSPS**: million samples per second. The Airspy R2 runs its ADC at 20
  MSPS (shown as 10 MSPS IQ by some software) or 24 MSPS.
- **Block**: the unit the Airspy moves samples in (8192 samples unpacked,
  4096 packed). All counters count blocks.
- **Packed mode**: the Airspy squeezes each 12-bit sample into 12 bits
  instead of 16 before sending, cutting USB traffic by a quarter.
  airspy_rx `-p 1`, and an option in airspy_adsb.
- **Ring buffer**: memory the Airspy fills in a circle. It holds samples
  until USB sends them; once full, new samples overwrite the oldest.
- **DMA**: hardware that copies the ADC's samples into memory without the
  processor. **FIFO**: the ADC's own 16-sample holding buffer, emptied by
  the DMA.
- **dBFS**: decibels relative to full scale, the loudest signal the ADC
  can represent (0 dBFS).
- **Compression**: an overloaded amplifier stops growing its output with
  its input, which distorts strong signals and desensitizes weak ones.
- **CRS**: the ADC's bias current setting (0-4). More current lets it
  convert faster.
- **DNL**: differential non-linearity, how unevenly spaced the ADC's steps
  are. Lower is better.
- **Watchdog**: a hardware timer that resets the chip unless the firmware
  keeps confirming it's still working.
- **USB stall**: a moment when the computer doesn't ask the Airspy for
  data, for example when it's busy elsewhere.

---

# Technical reference

The sections below cover building, flashing, testing and how each patch
works, followed by a log of what was verified.

## Files

`patches/`, applied in order on top of airspyone_firmware master (`cf1a374`):

- `0001-Add-streaming-and-ADC-health-counters-AIRSPY_GET_STA.patch`: streaming counters and the stats request
- `0002-Add-a-tuner-compression-counter-using-the-ADC-window.patch`: the `hot` counter, using the ADC's built-in window comparator (M4 only; the USB core is unchanged)
- `0003-Set-the-ADC-bias-current-from-the-sample-rate-with-a.patch`: ADC bias current (CRS) picked from the sample rate, a request to override it, stats version 3
- `0004-Add-a-watchdog-that-resets-the-device-if-either-core.patch`: watchdog, reset history (a RAM flag recognises a watchdog reset, since the chip's own reset flags don't record it), crash-test request, stats version 4
- `0005-Buffer-more-samples-and-catch-up-in-order-after-a-US.patch`: 64 KiB send ring, in-order catch-up after a USB stall, the `m4_slow_blocks` counter
- `0006-Double-the-send-ring-to-128-KiB-across-both-local-SR.patch`: 128 KiB send ring split across both local SRAM banks, slot table (section 8)
- `0007-Don-t-count-the-ADC-s-start-up-flags-as-errors.patch`: leaves the ADC's start-up flags out of the error counters (section 9)
- `0008-Restart-a-stalled-ADC-DMA-stream-in-place.patch`: restarts a stalled ADC and DMA in place, the `stream_restarts` counter, stats version 5, three stall tests (section 10)
- `0009-Count-blocks-left-at-a-stop-apart-from-real-losses.patch`: blocks still unsent when a stream stops counted in `skipped_at_stop` instead of `skipped`, the `stream_stops` counter, stats version 6 (section 11)
- `0010-Start-sending-once-the-tuner-is-set-up.patch`: sending starts once the tuner is set up; blocks made during the setup counted in `skipped_at_start`, and their ADC flags left out; stats version 7 (section 12)
- `0011-Measure-the-main-core-s-load.patch`: the main core's load and its slowest block move, stats version 8 (section 13)
- `0012-Add-an-RF-level-meter.patch`: RF level meter (noise level, busiest 1%, DC offset) from a slice of every block, stats version 9 (section 14)
- `0013-Make-the-USB-core-s-request-table-fixed.patch`: the USB core's table of USB requests becomes a constant instead of being filled in at start-up, freeing 132 bytes for later changes there; nothing else changes

Each patch's commit message explains the change and lists what was
measured on hardware. To build a subset, pass the patches you want:
`./build-airspy-fw.sh patches/000[1-5]-*.patch`. Patches build on the ones
before them, so pick a prefix of the series.

`tools/`:

- `airspy_stats.c`: reader tool (Linux or macOS); `-c` sets the ADC current, `-T` tests the watchdog and the stall restart, `-j` writes the counters to a JSON file
- `airspy_start.c`: starts and stops the stream over and over without reading it, and times each start (section 12)
- `airspy-stats.service`: systemd unit that runs airspy_stats in the background for fa-funnel's Airspy health card
- `airspy_stall.c`: streams and pauses the host on purpose, to measure how long a stall the firmware rides out
- `adc_headroom.py`: measures how close a raw capture gets to ADC full scale
- `crs_ab.sh` and `adc_compare.py`: A/B test of the ADC current settings (section 6)
- `long_stall_test.sh`: long-stall check, pausing `airspy_rx` for 3 to 45 s (section 8)
- `seqsim.c`: bit-exact model of the send-ring arithmetic, old and new, against ground truth (`cc -O2 -o seqsim seqsim.c && ./seqsim`)
- `ram_map.py`: RAM use by bank for a build (run by `build-airspy-fw.sh`; output in `out/ram_map.txt`, with both cores' ELF and map files in `out/build-info/`)

At the top: `build-airspy-fw.sh` (builds the firmware in Docker, on a Mac
or x86 Linux), `toolchain.sha256` (the SHA-256 of the GNU ARM toolchain
the script accepts), `CHANGELOG.md`, `RELEASE_NOTES.md` and `LICENSE`.
`.github/workflows/build.yml` is the automatic build.
`docs/` holds the diagrams shown in this README.

## Diagrams

Where everything sits in the chip's RAM, stock firmware against the
patches (addresses and sizes from the linker map of the 0001-0006 build;
0007 adds a few bytes of main-core code and nothing else):

![RAM map of the LPC4370, stock firmware against patches 0001-0006](docs/ram-map.png)

The send ring's slots, and the rules the USB core uses to send and count
blocks:

![Send-ring slot table, send window and send rule](docs/ring-slots.png)

Measured stall margin and soak results, and the page of shared memory the
two cores talk through:

![Stall-test and soak results, stock firmware against the patches, and the shared page layout](docs/results.png)

## 1. Before you start

These steps assume a spare Airspy R2 with nothing else using it, on a Linux
machine (a Raspberry Pi works) or a Mac. On Debian-based Linux, install
Airspy's host tools and the libusb headers:

    sudo apt install airspy libusb-1.0-0-dev pkg-config

1. Check the stock firmware version: `airspy_info`
2. Back up the current firmware (the first 64 KiB of flash; calibration lives
   at 128 KiB and is never touched by flashing):

       airspy_spiflash -r stock_backup.bin -l 65536

3. Also download the official v1.0.0-rc10-6 `airspy_rom_to_ram.bin` from
   https://github.com/airspy/airspyone_firmware/releases as a second fallback.

If more than one Airspy is plugged in, add `-s 0x<SERIAL>` to the
airspy_spiflash and airspy_rx commands (airspy_stats takes `-s` with just
the last digits).

## 2. Build

### Easiest: one script, on a Mac or x86 Linux (needs Docker Desktop)

From the top of this repository, run:

    ./build-airspy-fw.sh

It runs the documented Linux build inside a 32-bit Debian container (the
toolchain below, the same source commit, the patches in `patches/`), and
leaves `out/airspy_rom_to_ram.bin` and `out/build.log`. Nothing else is installed
on the Mac. The toolchain is downloaded once into `cache/` (with retries) and
reused. If Launchpad keeps failing, download the Linux tarball from
https://launchpad.net/gcc-arm-embedded/4.7/4.7-2013-q3-update yourself and
drop it, still named `.tar.bz2`, into `cache/`. On Apple Silicon, Docker emulates the 32-bit x86 container, so it
is slower but works the same.

The script checks the toolchain against `toolchain.sha256` and stops if it
differs. At the end it prints the USB core's size (`USB core: 12120 of
12288 bytes ...`, and stops if it doesn't fit), the version string
`airspy_info` will show, and the `.bin`'s SHA-256, also saved as
`out/airspy_rom_to_ram.bin.sha256`. The build is reproducible: it applies
the patches the same way every time, so the same patches give the same
`.bin`, byte for byte, on any machine. Your checksum should match the
release's.

### Automatic builds on GitHub

Every push to `main` and every pull request runs
`.github/workflows/build.yml`. It builds the firmware with this same script
on GitHub's Linux machines, and builds the tools on Linux and macOS with
warnings treated as errors, running the send-ring model (`seqsim`). A
change that breaks the build, outgrows the USB core or adds a warning on
Linux shows up as a failed run (and the badge at the top turns red). The
macOS build is advisory: GitHub's Macs are sometimes short of capacity, so
a macOS job that fails or never gets a machine is marked in the run without
failing it. Each run's
summary shows the USB core's size, the version string and the `.bin`'s
SHA-256; the `.bin`, its checksum, the build log and the RAM report are
kept with the run for 90 days.

Publishing a release builds the tagged source the same way and attaches
`airspy_rom_to_ram.bin` and `airspy_rom_to_ram.bin.sha256` to it, so create
releases without attaching the firmware yourself (a file of the same name
is replaced).

If the Airspy is plugged into another machine, copy `out/airspy_rom_to_ram.bin`
there, then go to step 3.

### Manual build on x86 Linux

**Don't build on the Pi.** The toolchain Airspy documents is an x86 build and
won't run on the Pi's ARM CPU. The resulting `.bin` is the same whichever
machine builds it.

The Airspy wiki says to build only with **GNU ARM 4.7-2013q3**; it reports
build failures or misbehaving firmware with other versions. Debian's
`gcc-arm-none-eabi` may work but Airspy never validated it, so use the
documented toolchain:

    sudo apt install gcc-multilib git python-is-python3 python3-git
    cd ~
    wget https://launchpad.net/gcc-arm-embedded/4.7/4.7-2013-q3-update/+download/gcc-arm-none-eabi-4_7-2013q3-20130916-linux.tar.bz2
    tar xjf gcc-arm-none-eabi-4_7-2013q3-20130916-linux.tar.bz2
    export PATH=$PATH:~/gcc-arm-none-eabi-4_7-2013q3/bin

(`gcc-multilib` is on the wiki's list for this toolchain. The build calls
`python` to stamp the git version, hence `python-is-python3` and `python3-git`.)

    git clone https://github.com/airspy/airspyone_firmware.git airspy_fw
    cd airspy_fw
    git checkout -b stats cf1a374
    git am --keep-cr /path/to/this/repo/patches/*.patch
    make -C libopencm3 && make -C libopencm3 install
    make

`--keep-cr` matters: three of the source files use Windows line endings and
a plain `git am` rejects the patches.

The result is `airspy_rom_to_ram/airspy_rom_to_ram.bin`.

(`install` copies libopencm3 into the toolchain folder in your home
directory, so it doesn't need sudo.)

**If the build (manual or script) stops with "region `ram_ahb2' overflowed" (or "will not fit
in region")**: the USB core (M0) runs from a fixed 16 KiB RAM area, and
its code and data must fit in 12,288 bytes of it. With all thirteen patches
it uses 12,120 (measured), leaving 168. If a later change doesn't fit, the link
fails and nothing gets flashed. `build-airspy-fw.sh` prints the figure at
the end of every build.

## 3. Flash

    airspy_spiflash -w airspy_rom_to_ram.bin

Unplug and replug the Airspy, then check:

    airspy_info

The firmware version comes from `git describe` at build time. A build of
unpatched `cf1a374` reads `v1.0.0-rc10-6-8-gcf1a374`; a build of all thirteen
patches with `build-airspy-fw.sh` reads `v1.0.0-rc10-6-21-ge877ebb 2026-12-12`
(the date is the last patch's). The hash changes only when the patches do.
A manual build, or one made with a copy of the script from before
automatic builds, shows another hash in place of `e877ebb` for the same
code. `./airspy_stats -r` showing
`version=9` is the surer check.

## 4. Read the counters

Build the reader in `tools/`, on the machine the Airspy is plugged into:

    cd tools
    cc -O2 -Wall -o airspy_stats airspy_stats.c $(pkg-config --cflags --libs libusb-1.0)

    ./airspy_stats -r              # one line of raw counters: proves the new request works
    ./airspy_stats -i 5            # every 5 s, Ctrl-C for totals
    ./airspy_stats -s 1693 -i 10   # one device, by the last digits of its serial
    ./airspy_stats -c 1            # ADC current: CRS 0..4 or auto (patch 0003, section 6)
    ./airspy_stats -T m4-hang      # watchdog test: the device resets (patch 0004, section 7)
    ./airspy_stats -T dma-stop     # stall test while streaming: the stream restarts (patch 0008, section 10)

If it can't open the device, run it with sudo. Devices still on stock
firmware are reported and skipped. Rebuild the tool when you flash a new
build: copies from before patch 0008 reject its replies. Later copies
accept newer firmware and show the counters they know.

### Test with airspy_rx (no airspy_adsb needed)

`airspy_rx` (from the `airspy` package) drives the same firmware paths:
same sample rates, same packing. Run it in one terminal and
`./airspy_stats -i 5` in another. `-t 5` passes samples through untouched,
which keeps the computer's CPU out of the way, and `-r /dev/null` throws them away.

| Test | airspy_rx command | Expect from airspy_stats |
|---|---|---|
| 1. 20 MSPS, 16-bit | `airspy_rx -r /dev/null -t 5 -a 20000000 -p 0` | ~20.00 MSPS, skipped 0, overrun 0 |
| 2. 24 MSPS, packed (airspy_adsb's mode) | `airspy_rx -r /dev/null -t 5 -a 24000000 -p 1` | ~24.00 MSPS, skipped 0, overrun 0 |
| 3. Deliberate overload | `airspy_rx -r /dev/null -t 5 -a 24000000 -p 0` | skipped, late and overrun climbing |
| 4. Compression (antenna attached) | `airspy_rx -r /dev/null -t 5 -a 20000000 -p 1 -f 751 -g 21`, then `-g 5` | hot close to 100% at -g 21, far lower at -g 5 (first unit: 100% and 0%) |

Test 3 asks for 48 MB/s, more than USB 2.0 can carry, so the device must
drop data. If the counters stay at zero there, they are not working.

Test 4 tunes to a 700 MHz LTE downlink at maximum gain. On the first test
unit that pinned the tuner's output at −2 dBFS, so nearly every block should
count as hot. If `hot` stays at 0 there, the comparator is not set up right.
`clip` will most likely stay at 0 throughout: the tuner limits before the ADC
reaches its own limits.

If tests 1 or 2 show losses, check the computer before blaming the
firmware. On Linux, raise the USB buffer memory limit:
`echo 128 | sudo tee /sys/module/usbcore/parameters/usbfs_memory_mb`. Also
unplug other busy USB 2.0 devices; on a Raspberry Pi 4, all four ports share
one USB 2.0 link.

Reading the columns:

- MSPS is the raw ADC rate (20 or 24), as airspy_adsb reports it.
- **skipped** or **overrun** above 0 means samples were really lost or
  corrupted on the device side.
- **late** shows how thin the USB margin is. A small percentage is
  harmless; if it climbs, overruns follow.
- **hot** is the overload gauge: a block counts when any of its samples
  went past −3 dBFS. A few percent from strong nearby aircraft is normal;
  a high, steady percentage means the gain is too high for the signals present.
- **clip** counts blocks, not samples, and will rarely move (see Test 4).
- Without patch 0007, `clip hi`, `clip lo`, `dscr-err` and `hot` each tick
  once at every stream start (section 9).

## 5. If something goes wrong

- **Device still enumerates** (airspy_info works): flash the backup or the
  official binary back with `airspy_spiflash -w stock_backup.bin`.
- **Device no longer shows up on USB**: use the boot ROM's DFU mode, which
  can't be overwritten:
  1. Unplug the Airspy, open the case and set jumper **P5 to 1-2** (Boot USB0).
  2. Plug it in and flash with the `lpcdfu` tool from
     http://airspy.com/downloads/lpcdfu-1.02_src_linux_win32_airspy_fw_v1.0.0-rc4.7z
     (`make`, then `./dfuprog.sh airspy_rom_to_ram.bin`, using the official
     binary).
  3. Unplug, set **P5 back to 2-3** (Boot SPIFI), close the case.

(From the Airspy firmware wiki's Linux flashing page.)

## 6. ADC bias current (patch 0003)

The ADC's bias current (the CRS setting) limits how fast it can convert.
Stock firmware always uses the lowest setting, 0. NXP's own LabTool firmware
for this chip uses 0 only up to 20 MSPS and 1 from 20 to 30 MSPS, so at
24 MSPS (airspy_adsb `-m 24`) the stock ADC runs above the range NXP set
that current for.

With 0003 the firmware picks the setting from the sample rate (auto, the
default):

| ADC rate | CRS (auto) | Stock |
|---|---|---|
| up to 20 MSPS (all of the stock rates, including the common 20 MSPS) | 0 | 0 |
| 24 MSPS | 1 | 0 |

So nothing changes at 20 MSPS or below. `airspy_stats -c 0..4` forces a
value and `-c auto` goes back. It applies when streaming next starts
(restart airspy_adsb, or the next airspy_rx), and resets to auto when the
Airspy loses power. `airspy_stats` shows the setting in use (`crs 1`, plus
`forced` if it was set by hand).

### Check that it works

1. Flash a build that includes 0003 and rebuild `airspy_stats`.
2. `./airspy_stats -r`: expect `version=3`, `adc_crs_request=auto`,
   `adc_crs_active=0xff` (not started yet).
3. Start `airspy_rx -r /dev/null -t 5 -a 24000000 -p 1`, then
   `./airspy_stats -i 5` in another terminal. Expect `crs 1` on each line
   and no losses. At `-a 20000000` it should say `crs 0`.

### A/B test: does the current make a difference?

Disconnect the antenna (or fit a 50-ohm load) so every capture sees the
same input. In `tools/`, with `airspy_stats` built there and only the
spare Airspy plugged in:

    chmod +x crs_ab.sh
    ./crs_ab.sh              # 1) gain 0: the ADC's own noise floor and spurs
    ./crs_ab.sh -g 21        # 2) gain 21: tuner noise fills the codes, for linearity (DNL)

Each run takes a minute or two: 3 rounds of CRS 0, 1 and 2 at 24 MSPS
packed, 2 s per capture, about 650 MB of files (it prints the `rm` command).
It checks that the firmware used each value, sets auto again at the end, and
prints a table plus a summary in this form (numbers from synthetic test data):

    Change from CRS 0 ...
      quiet floor    CRS 1 -0.31 dB (real); CRS 2 -0.30 dB (real)   spread 0.02 dB
      DNL excess     CRS 1 -0.124 LSB (real); CRS 2 -0.123 LSB (real)   spread 0.001 LSB

- **same**: the difference is within how much repeats of one setting move.
- **tiny**: real, but too small to matter for reception.
- **real**: worth acting on.
- Lower **floor** = a quieter ADC; lower **DNL excess** = more even code
  steps (better linearity); fewer or weaker **spurs** = fewer false signals.

If run 2 prints "DNL not measured", the tuner's noise alone is too small to
spread over enough codes. Reconnect the antenna and use a band full of
steady signals instead: `./crs_ab.sh -f 98 -g 15` (FM broadcast). Ignore its
RMS and floor rows, which move with the stations; DNL is still valid.

What to do with the answer:

- **CRS 1 or 2 better than 0**: auto (CRS 1 at 24 MSPS) is the right
  default, and 24 MSPS gets cleaner than on stock firmware.
- **All "same"**: the setting doesn't matter on this unit; auto is harmless.
- **CRS 0 better**: unexpected; use `-c 0` on that unit.

Optional: `./crs_ab.sh -a 20000000 -c "0 1"` checks whether forcing 1 helps
at 20 MSPS (auto keeps 0 there). On the test unit it made no difference
that mattered.

`adc_compare.py` also works on its own, on any raw captures (packed or
not): `python3 adc_compare.py -r 24e6 a.raw b.raw`. Plain Python 3 is
enough; with numpy installed it is faster and adds the spectrum (noise
floor and spurs).

## 7. Watchdog (patch 0004)

Stock firmware has no watchdog. If either core crashes, the Airspy stays
on USB but stops delivering samples until someone unplugs it. With 0004:

- The chip's watchdog resets the whole Airspy 5 s after either core stops
  making progress. It drops off USB and comes back about 2 s later, as if
  replugged.
- **What it catches:** a crash (fault) on either core, a core stuck with
  interrupts off, an interrupt handler that never returns, and a USB core
  that never starts.
- **What it doesn't:** the USB core's main loop waiting on the host. That
  looks the same as a decoder that stopped reading, and a device shouldn't
  reset because its host is slow. Flash erases (seconds long) run in an
  interrupt that the heartbeat interrupt preempts, so they shouldn't trip it.
  Nor does it see the samples: a stream that stops while both cores keep
  running is patch 0008's job (section 10).
- **Boot-loop guard:** if the watchdog fires 3 times in a row, each within
  60 s of boot, it stops resetting until the Airspy is replugged, so a bad
  build can't lock you out of reflashing over USB.
- **Reset history** survives the reset: `airspy_stats` shows uptime, how
  many watchdog resets happened since the Airspy last started normally, how
  long the previous run lasted, and the core and address of the last crash.

What `airspy_stats` shows:

    644064DC2B331A4F: up 2h05m, watchdog on, 0 watchdog resets since it last started normally

and while polling, if the device resets, it follows it:

    14:02:11 644064DC2B331A4F dropped off USB (LIBUSB_ERROR_NO_DEVICE); waiting for it to come back
    14:02:16 644064DC2B331A4F back on USB after 5 s: it reset
    644064DC2B331A4F: up 2s, watchdog on, last start was a WATCHDOG RESET (previous run lasted 2h05m), ...

### Test it (spare Airspy, nothing else using it)

1. Flash a build that includes 0004 and rebuild `airspy_stats`.
2. `./airspy_stats -r`: expect `version=4` or later and `wdt_flags=0x9` (watchdog on,
   USB core heartbeat seen).
3. Run each test. Each one waits until the Airspy has been up 60 s (so the
   tests don't trip the boot-loop guard), crashes it on purpose, waits for
   it to drop off USB and come back, and prints PASS or FAIL:

       ./airspy_stats -T m4-hang     # main core stuck with interrupts off
       ./airspy_stats -T m4-fault    # main core crashes (also records the address)
       ./airspy_stats -T m4-stall    # main core stuck inside an interrupt
       ./airspy_stats -T m0-hang     # USB core stopped dead

   Expect "Reset seen 5.x s after the trigger" and "Back on USB" under a
   second or two later (m0-hang also prints "Stopped answering" right
   after the trigger). If a test says FAIL and the device stays hung,
   replug it.
4. Optional, the guard: run `./airspy_stats -T m4-hang -q` three times in a
   row (`-q` skips the 60 s wait). After the third reset the health line
   says `watchdog OFF (3 quick resets in a row; replug to re-arm)`, and
   `-T` refuses to run. Replug to re-arm.

Before using this on a station, check how airspy_adsb takes a device that
drops off USB for a few seconds: `systemctl show airspy_adsb -p Restart`
(use your service's name; `systemctl status` confirms it exists, since
`show` reports `no` for a service that doesn't). `no` means a reset would
leave the decoder stopped until restarted by hand.

## 8. Bigger buffer, in-order catch-up (patches 0005, 0006)

Stock firmware sends USB data straight from the ring the ADC's DMA fills:
32 KiB, two 16 KiB blocks unpacked, about 0.8 ms at 20 MSPS but only about
0.4 ms of slack. When USB fell behind, it jumped to the newest block,
losing everything in between, and a block still being sent when the DMA
came back to it went out corrupted.

How 0005 works:

- **Send ring:** USB sends from a separate 64 KiB ring in the 72 KiB local
  SRAM bank the main core barely uses (its data at the bottom, its stack
  at the top): 4 slots unpacked, 8 packed.
- **DMA ring unchanged:** the ADC's DMA keeps the stock 32 KiB ring, which
  spans two RAM banks so the DMA writes one while the other is read. The
  main core moves each finished block out of it, first into a 16 KiB
  staging buffer in RAM only it uses (packing it on the way in packed
  mode), then into the send ring. USB never reads the DMA ring.
- **In-order catch-up:** the USB core sends blocks oldest first and
  catches up after a stall. It only sends blocks at least one block away
  from being overwritten; older ones count as `skipped`.
- **Block numbers:** every block gets a 32-bit sequence number, and block
  n always sits in slot n of the ring (counting round), so the newest
  block's number tells the USB core where every block is. Its arithmetic
  stays exact through stalls of up to 2^31 blocks, about 122 hours.
- **DMA descriptors:** every 8 KiB the DMA fetches its next 16-byte
  descriptor from RAM, and can't drain the ADC meanwhile. They sit in the
  4 KiB of AHB SRAM Airspy's linker script reserves for ADC use, which USB
  never reads.
- **`m4_slow_blocks`** counts blocks the main core read too slowly. It
  should stay 0.

How it got there: 0005 was developed as five steps, and two layouts failed
on hardware along the way. Both lessons are built into the design above:

- With the DMA writing the new ring directly while USB read the same RAM
  bank, the ADC's 16-sample FIFO overflowed in about 98% of blocks.
- With the DMA's descriptors left in ordinary main-core RAM (the send
  ring's bank), the FIFO still overflowed a few times per stall-test run,
  only while USB was catching up: it reads that bank flat out, which
  could delay a descriptor fetch past the FIFO's 0.4 us of slack. The
  staging buffer was added while chasing this. It wasn't the cause
  (`m4_slow_blocks` stayed 0), but it keeps the main core's read of the
  DMA ring short whatever USB is doing.

Measured on the test unit at 20 MSPS, lost / corrupted blocks per 50 host
pauses, firmware 0001-0004 ("before", stock streaming) against the final
0001-0005 ("after"). After, the ADC FIFO never overflowed and the rate
held at 20.001-20.003 MSPS:

| Pause | 16-bit before | 16-bit after | Packed before | Packed after |
|---|---|---|---|---|
| 0.3 ms | 0 / 567 | 0 / 0 | 34 / 250 | 0 / 0 |
| 0.6 ms | 34 / 607 | 21 / 19 | 124 / 225 | 0 / 0 |
| 1.0 ms | 100 / 473 | 63 / 50 | 207 / 270 | 8 / 8 |
| 1.5 ms | 188 / 231 | 145 / 50 | 355 / 197 | 127 / 50 |
| 2.0 ms | 200 / 650 | 199 / 50 | 480 / 247 | 256 / 50 |

Counts vary between runs with USB timing on the host, by up to about 20
blocks per 50 pauses.

Packed mode does better because it needs only 30 MB/s of USB at 20 MSPS,
which leaves more spare speed to catch up. With long pauses, the one block
in flight when the pause starts is always overwritten before it finishes
sending: that is the 50 in the corrupted column.

`late` and `overrun` now mean the block's slot started being refilled /
was refilled while it was still being sent.

### Test it

1. Build with all the patches (`./build-airspy-fw.sh`), flash, replug,
   and build the tools in `tools/` from the latest sources:

       cd tools
       cc -O2 -Wall -o airspy_stall airspy_stall.c $(pkg-config --cflags --libs libusb-1.0)
       cc -O2 -Wall -o airspy_stats airspy_stats.c $(pkg-config --cflags --libs libusb-1.0)

2. **Sanity**, antenna off:

       airspy_rx -r test.raw -t 5 -p 0 -a 20000000 -f 1090 -g 21 -n 20000000
       python3 adc_headroom.py test.raw

   On the test unit this gave an RMS of about -42.4 dBFS and a DC offset
   of about +8 codes, the same as stock.
3. **Stall tests:**

       ./airspy_stall | tee stall_after_16bit.txt
       ./airspy_stall -p 1 | tee stall_after_packed.txt

   The `ADC ovf`, `M4 slow` and `M4 behind` columns must be 0 on every
   row (`M4 behind` may read 1 or -1 from snapshot timing), and the rate
   must read 20.00 MSPS. The lost/corrupt columns should match the
   "after" columns above. The tool now also tries 2.5 and 3 ms pauses,
   which the table above doesn't cover; with 0005 they lose more than
   the 2 ms row.
4. **Long stalls** (about 2 minutes): pauses `airspy_rx` for 3, 10, 20
   and 45 s while it streams, then checks that every block made was sent
   or counted as skipped, and that sending resumed at once:

       ./long_stall_test.sh          # packed
       ./long_stall_test.sh -p 0     # 16-bit

   Every pause should say PASS. Firmware with the earlier 16-bit block
   numbers fails the longer pauses (10 s and up packed, 20 s and up
   16-bit).

If anything fails, flash your backup with `airspy_spiflash -w`.

### Patch 0006: 128 KiB ring across both banks

0005's ring fills the only bank it fits in. The 128 KiB bank that holds
the main core's code has about 90 KiB free (the code takes 22 KiB), so
0006 adds a second 64 KiB half there:

- **Half A** stays at 0x10081000 (72 KiB bank); **half B** goes at
  0x1000C000 (128 KiB bank), between the code and the staging buffer.
  A linker check keeps the code below half B.
- 8 slots of 16 KiB in 16-bit mode, 16 of 8 KiB packed, alternating
  between the halves, so the block USB is sending and the one the main
  core is writing are normally in different banks.
- The main core writes each slot's address to a small table in the
  shared page; the USB core looks blocks up there. Everything else
  (block numbers, catch-up, counters) works as in 0005.
- **Expected margin at 20 MSPS:** about 2.5 ms in 16-bit mode (0005:
  0.8 ms) and 2.9 ms packed (0005: 1.2 ms).

Why half B can go in the code bank: a test build with all of 0005's ring
in that bank streamed valid data in both modes, with no ADC FIFO
overflows, no slow main-core reads, and every block accounted for
through 45 s pauses. USB catch-up got a little slower (packed, 1 ms
pauses: 71 blocks lost per 50 instead of 8); in 0006 only every other
slot is there.

Measured with 0006, same unit and host, lost / corrupted blocks per 50
pauses (0005 for comparison):

| Pause | 16-bit 0005 | 16-bit 0006 | Packed 0005 | Packed 0006 |
|---|---|---|---|---|
| 0.6 ms | 21 / 19 | 0 / 0 | 0 / 0 | 0 / 0 |
| 1.0 ms | 63 / 50 | 0 / 0 | 8 / 8 | 0 / 0 |
| 1.5 ms | 145 / 50 | 0 / 0 | 127 / 50 | 0 / 0 |
| 2.0 ms | 199 / 50 | 1 / 1 | 256 / 50 | 0 / 0 |
| 2.5 ms | not tested | 52 / 50 | not tested | 0 / 0 |
| 3.0 ms | not tested | 109 / 50 | not tested | 101 / 50 |

ADC FIFO overflows, `M4 slow` and `M4 behind` stayed at 0 (`M4 behind`
within its ±1 snapshot jitter), and the rate held at 20.001-20.004 MSPS.
The packed 1.0 and 1.5 ms rows are from a rerun: the first run showed 35 / 1
and 7 / 1 there, single host hiccups, while its 2.0 and 2.5 ms rows were
clean.

At 24 MSPS packed (`./airspy_stall -a 24000000 -p 1`), blocks come 20%
faster, so the window shrinks in proportion:

| Pause | 20 MSPS packed | 24 MSPS packed |
|---|---|---|
| up to 1.5 ms | 0 / 0 | 0 / 0 |
| 2.0 ms | 0 / 0 | 12 / 4 |
| 2.5 ms | 0 / 0 | 124 / 50 |
| 3.0 ms | 101 / 50 | 274 / 50 |

The losses at 2.5 and 3 ms put the effective window at about 2.1 ms at
24 MSPS against 2.6 ms at 20, a ratio of 0.80 where 20/24 = 0.83 is
expected. No ADC FIFO overflows or slow main-core blocks, and every pause
up to 1.5 ms was caught up in full despite the smaller USB margin (36 MB/s
of a USB 2.0 link).

To test it yourself, build with all the patches, flash, and repeat steps
2 to 4 above.

## 9. ADC start-up flags (patch 0007)

Every time the ADC starts, it converts a few samples before it has fully
woken up. The ADC flags that itself as a descriptor error (`DSCR_ERROR`,
which NXP defines as a conversion while the ADC wasn't fully awake), and
those first samples land on the rails, so the over-range, under-range and
window-comparator (`hot`) flags fire too. Stock firmware does exactly the
same on every start; it just never counted it.

Without 0007, a healthy Airspy therefore reads 1 on `adc_over_range`,
`adc_under_range`, `adc_dscr_error` and `adc_hot_blocks` for every stream
start. On the test unit, after 14 starts and every stall test, all four
equalled `stream_starts` exactly; a unit in service read 1 on each after
348 million blocks and its one start. None of them ever moved while
streaming.

With 0007 the main core clears those four flags in the first DMA block
after each start without counting them, so a healthy device reads 0. A
FIFO overflow in that block still counts. The cost is that a real range or
descriptor event in the first block after a start (about 0.2 ms of samples
packed, 0.4 ms unpacked) goes uncounted. The ADC's start sequence is
unchanged.

To check it: read the counters, start and stop a stream a few times, and
read them again:

    ./airspy_stats -r | grep -oE 'stream_starts=[0-9]+|adc_(over|under)_range=[0-9]+|adc_dscr_error=[0-9]+|adc_hot_blocks=[0-9]+'
    airspy_rx -r /dev/null -t 5 -a 20000000 -p 1 -n 20000000

`stream_starts` goes up by one per run; with the antenna off, the other
four stay at 0.

## 10. Stalled stream (patch 0008)

The watchdog (section 7) watches the two cores, not the samples. If the
ADC, or the DMA that moves its samples into RAM, stopped while both cores
kept running, the Airspy would stay on USB and answer requests but send
nothing until the decoder stopped and restarted the stream. A DMA bus
error is one way that could happen: the chip switches the DMA channel
off. It has never been seen on these units; 0008 is insurance.

With 0008:

- While streaming, the main core checks about every 0.12 s that a new
  block has arrived since the last check (one arrives every 0.2 ms packed
  at 20 MSPS). If none has, it restarts the ADC and DMA in place. The
  decoder sees a gap of 0.12 to 0.24 s, then the stream carries on; the
  Airspy doesn't reset or leave USB.
- Each restart counts in `stream_restarts`. `airspy_stats` marks the
  interval `STALLED, restarted xN`, and the health line and totals show
  the count; fa-funnel 1.0.31 has a Stall restarts column. It should
  stay 0.
- If three restarts in a row bring no samples, the firmware lets the
  watchdog reset the Airspy, about 6 s after the stall. The health line
  after it says `its stream had stalled and would not restart`.
- A computer that stops reading doesn't count: the Airspy keeps making
  blocks and counts them as skipped, as before.

### Test it (spare Airspy)

Start a capture in one terminal, then run the tests in another:

    airspy_rx -r /dev/null -t 5 -a 20000000 -p 1
    ./airspy_stats -T dma-stop      # DMA switched off: expect a restart, no reset
    ./airspy_stats -T adc-stop      # ADC reset: expect a restart, no reset
    ./airspy_stats -T stream-dead   # DMA off and every restart fails: expect a watchdog reset

`dma-stop` and `adc-stop` print when the restart came (expect 0.12 to 0.25
s after the trigger), check that blocks flow again at the full rate, and
print PASS. `stream-dead` waits until the Airspy has been up 60 s, like the
watchdog tests, and ends in a reset, so the capture loses the device: stop
it with Ctrl-C afterwards. To check that host pauses don't set it off, run
`long_stall_test.sh`; `./airspy_stats -r` should still show
`stream_restarts=0`.

### The counter layout

Stats version 5 replies with 124 bytes: the 104 of version 4, then four
words of the USB core's own bookkeeping (not counters), then
`stream_restarts` at byte 120. Those four words already sat right after
the version 4 fields, and the USB core reaches them with short offsets:
moving them would have cost USB-core code, which had 84 bytes left. The
size also avoids a multiple of 64 bytes, because the firmware's USB stack
doesn't end such a reply with a zero-length packet, and a host asking for
more would wait until it timed out. A host that asks for 104 bytes still
gets the version 4 layout. Version 6 (patch 0009) adds `skipped_at_stop`
and `stream_stops` at bytes 124 and 128, for 132 bytes, and version 7
(patch 0010) adds `skipped_at_start` at byte 132, for 136. Version 8
(0011) adds the load counters (144 bytes). Version 9 (0012) makes the
reply span the ring word, 7 spare words and the slot table, so neither
moves, and puts the meter after them, from byte 240: 508 bytes.

## 11. Blocks left at a stop (patch 0009)

A decoder stops reading a moment before it tells the Airspy to stop
streaming. Until 0009, the blocks made in between were counted as skipped,
so every decoder stop added to the loss counter: about 490 blocks when
airspy_adsb stopped. The USB core counted them only after the stop, once
the main core had stopped. At the same moment it queued one more block on
the USB endpoint the stop had just switched off (counted as sent, never
delivered) and dropped the rest of what was waiting (13 blocks packed)
from the counts.

With 0009, blocks still unsent when the stream stops go into their own
counter, `skipped_at_stop` (`at stop` in airspy_stats), and the main core
counts stops in `stream_stops`. So:

- `skipped` counts only blocks lost while the decoder was meant to be
  reading, and stays at 0 through a stop.
- Once a stream has stopped, every block adds up exactly: published =
  sent + skipped + left at stop.
- Blocks made at a start, before the tuner is set up, are counted apart
  too, from patch 0010 (section 12).

### Test it (spare Airspy)

    for i in 1 2 3; do airspy_rx -r /dev/null -t 5 -a 20000000 -p 1 -n 20000000 >/dev/null 2>&1; ./airspy_stats -r | grep -oE "(stream_starts|stream_stops|skipped_blocks|skipped_at_stop)=[0-9]+" | tr '\n' ' '; echo; done
    ./airspy_stats -r | tr ' ' '\n' | awk -F= '{v[$1]=$2} END{print "published", v["published_blocks"], "= sent+skipped+at_stop", v["sent_blocks"]+v["skipped_blocks"]+v["skipped_at_stop"]}'

Starts and stops go up by one per capture, `skipped_at_stop` grows by a
few blocks each time, and the two numbers on the last line are equal.
With 0010, add `skipped_at_start` to the sum.

## 12. Starting after tuner setup (patch 0010)

When a decoder starts the stream, the USB core tells the main core to
start the ADC, then, still handling the same request, sets up the tuner:
its registers, then an IF-filter calibration that retunes it to 88 MHz and
takes 1 to 6 tries of about 0.9 ms. The main core makes blocks all along,
but nothing can be sent until the request is done. On the spare, start
requests took 2.7 to 8.5 ms, and 49 of 62 starts made more blocks than the
ring keeps (14 packed).

Before 0010, a reading decoder therefore lost the excess at the start
(counted as skipped), got samples from the tuner setup, and got a first
block already about 13 blocks old, which a decoder slow to begin reading
received late or overwritten. That was the first stream after power-up
seen on two stations (7 skipped, 1 late, 1 overrun): starts are rare in
service, so those were the ones seen. Cold starts after a replug behave
like warm ones. The setup also drove the ADC to its limits now and then:
every start that set range, descriptor or hot flags past the first block
set them during the setup.

With 0010, at the end of the start request the USB core counts the blocks
made so far in `skipped_at_start` (`at start` in airspy_stats) and starts
sending from the newest block, as stock firmware did. The main core leaves
the range, descriptor and hot flags of those blocks out of the counters,
as 0007 does for the first block; FIFO overflows still count. So a start
leaves `skipped`, `late`, `overrun`, `clip` and `hot` at 0, the decoder
gets no samples from the tuner setup, and every block adds up: published
= sent + skipped + at start + at stop.

### Test it (spare Airspy)

`airspy_start` (in `tools/`, builds like airspy_stats) starts and stops
the stream without reading it, and times each start. Stop your decoder
first.

    ./airspy_start -n 40

Each line shows the request time, the blocks made by its end and, with
0010, `dev`, the firmware's own count of them (a block or two lower: the
tool reads the counters a moment later). The last line should say flags
during setup in 0.

## 13. Main-core load (patch 0011)

The main core moves every block out of the DMA ring into the send ring,
packing it on the way in packed mode. 0011 times each move with the
core's cycle counter and keeps two counters: the total time spent moving
blocks (airspy_stats shows it as `m4` percent per interval) and the
slowest single move since the Airspy started (in the health line, against
the time between blocks).

| Mode | Load | Slowest move | Time between blocks |
|---|---|---|---|
| 20 MSPS packed | 70% | 157 µs | 205 µs |
| 20 MSPS 16-bit | 59% | 255 µs | 410 µs |
| 24 MSPS packed | 85% | | 171 µs |
| 24 MSPS 16-bit | 72% (USB overloaded) | | 341 µs |

Packing costs about 145 µs per block at either rate, so 24 MSPS packed
has the least room. A move must end before the DMA needs that RAM bank
again; `m4-slow` counts any that didn't.

## 14. RF level meter (patch 0012)

After moving each block, the main core measures a slice of it: 256
samples up to 20 MSPS, 128 above (6% of all samples at 20 MSPS packed).
Each slice's power, around its own mean, is counted in a 1 dB step from
-63 to 0 dBFS, and its mean goes toward the DC offset. 0 dBFS is an RMS of
2048 codes, as in `adc_headroom.py`. A slice lasts 12.8 µs at 20 MSPS,
shorter than an ADS-B message, so most slices hold only noise:

- `med`, the median slice, is the noise level;
- `floor`, the 10th percentile, sits a steady 0.8 dB under it (0.9 dB at
  24 MSPS) and moves less with traffic;
- `top`, the 99th percentile, shows the busiest 1%: aircraft, and any
  interference;
- `dc` is the average DC offset in ADC codes.

The meter only uses spare time. A slice is taken only if the previous
move plus the slice stays within 90% of the time between blocks;
otherwise it's skipped, and airspy_stats shows `(N% measured)`. At 20
MSPS packed every block is measured; at 24 MSPS packed about half. Nothing
is measured during the tuner setup at a start, or for 3 blocks after it.

Cost: about 4 points of load (70% to 74% at 20 MSPS packed), 8 bytes of
USB core.

### Test it (spare Airspy)

Compare the meter with `adc_headroom.py` on the same stream. With the
antenna disconnected the two should agree within a few tenths of a dB:

    for g in 19 10; do airspy_rx -r cap.raw -t 5 -p 0 -a 20000000 -f 1090 -g $g -n 40000000 >/dev/null 2>&1 & pid=$!; sleep 0.3; ./airspy_stats -i 1 -n 1 | grep -o "rf floor.*"; wait $pid; python3 adc_headroom.py cap.raw | grep -E "RMS|DC offset"; done

## What was and wasn't verified

- Both cores' changed files compile with clang for Cortex-M4 and Cortex-M0
  against the repo's real headers, with no new warnings and no new
  unresolved symbols. Patch 0002 leaves the M0 (USB core) code
  instruction-for-instruction identical.
- Patch 0001 built with the documented toolchain (build-airspy-fw.sh): the
  USB core used 12,056 of the 12,288 bytes available before its hard limit.
- The tool builds against libusb and decodes the firmware's exact 64-byte
  layout, including counter wraparound.
- A simulation of the skipped/late/overrun rules matched ground truth in
  healthy, slow-USB, M0-stall and packed scenarios.
- Tested on hardware (Airspy R2, macOS host): 20 MSPS 16-bit and 24 MSPS
  packed ran with zero losses; a deliberate 24 MSPS 16-bit overload showed
  skipped, late, overrun and ADC FIFO overflows, and sent + skipped matched
  the blocks produced. The ADC's own range flags fire (at stream start,
  which patch 0007 now leaves out) but a raw capture showed the tuner tops
  out at about −2 dBFS, so they never trip in normal use. That is why
  patch 0002 adds the `hot` counter.
- Patch 0002 (`hot`) tested on hardware: at 751 MHz, gain 21 marked
  99.98–100% of blocks hot and gain 5 marked 0%, with no losses at either
  gain. Built with the documented toolchain; the USB core is unchanged.
- Patch 0003 (ADC current): compiles for both cores with no new warnings or
  unresolved symbols; the USB core grows by about 60 bytes (clang estimate).
  The disassembly writes CRS into POWER_CONTROL and the matching DGEC value
  into ADC_SPEED. The 80-byte layout and the M0 words after it were checked
  on the host, the tool decodes version 2 and 3 replies, and all three
  patches apply to master, intact or with stripped line endings.
  `crs_ab.sh` ran end to end against stand-in tools, including a firmware
  that ignores the setting (it stops) and old firmware (it says so).
  `adc_compare.py` gave identical results for packed and unpacked files, with
  and without numpy, and recovered known noise, spur and DNL differences in
  synthetic captures (DNL reads about 10% high).
- Patch 0003 built with the documented toolchain and tested on hardware
  (spare R2, antenna off, 3 repeats per setting):
  - The setting reaches the ADC: its DC offset shifts with CRS (about +11.7,
    +15.1 and +19.4 codes for CRS 0, 1 and 2 at 24 MSPS).
  - 24 MSPS: DNL excess 0.054 LSB rms at CRS 0, 0.029 at CRS 1, 0.025 at
    CRS 2. At 20 MSPS, CRS 0 already gives 0.033 (0.027 at CRS 1, within
    the repeat spread). So CRS 1 brings 24 MSPS back to 20 MSPS linearity,
    and auto's table (0 up to 20 MSPS, 1 above) matches the hardware.
  - Noise floor unchanged by CRS at either rate (within 0.1 dB at gain 21).
  - Side finding: at 24 MSPS the spectrum has spurs at whole MHz (1, 3, 4,
    6, 8 MHz, -59 to -81 dBFS), about 5 dB stronger in some streams than
    others, whatever the CRS. None showed at 20 MSPS.
- Patch 0004 (watchdog): compiles for both cores with no new warnings or
  unresolved symbols; the USB core grows by about 100 bytes. The M4
  watchdog code (boot decisions, feeding rules, uptime, guard, fault notes,
  test codes) ran on the host against simulated registers: it reset
  5.0-5.2 s after either core stopped, 15 s after a USB core that never
  started, never in 120 s of healthy running, tripped the guard on the
  third quick reset, cleared the history on a normal start, and kept uptime
  within a second over 440 s of uneven ticks. `airspy_stats -T` and the
  reconnect logic ran against a simulated USB device (pass, fail, guard
  refusal, lost history, polling through a reset).
- Patch 0004 on hardware, built with the documented toolchain (USB core
  12,192 of 12,288 bytes):
  - A first version read the chip's own reset flags to recognise a
    watchdog reset. On the LPC43xx those (WWDT WDTOF, RGU
    RESET_EXT_STAT0) read 0 after one, which NXP has confirmed: the device
    reset as intended but didn't know why. 0004 now uses a flag in RAM, as
    NXP suggests.
  - All four `-T` tests PASS. m4-hang, m4-fault and m4-stall reset the
    device 5.0-5.2 s after the trigger, and it was back on USB 0.3 s later.
    Every boot reported the watchdog reset, the count went 1, 2, 3, 4, the
    previous run's length (1m02s) was right, and the m4-fault crash address
    (0x00000d1a, the firmware's own code) was kept through the later
    resets. m0-hang: the USB core stopped answering at once and the device
    was back 5.6 s after the trigger. No test tripped the boot-loop guard.
  - The device is off USB for only about 0.3 s during a reset, too short to
    catch reliably by watching the device list, so `-T` detects the reset
    through the connection it held before the test, which stops working
    for good once the chip resets.
  - Boot-loop guard: three `-T m4-hang -q` in a row (previous runs of 54 s,
    8 s and 3 s) each reset and PASSed; after the third the device reported
    `watchdog OFF (3 quick resets in a row; replug to re-arm)`.
- Patch 0005 (bigger buffer): both cores compile with no new warnings or
  unresolved symbols, and with no division helper on the M0 (which has
  none). The USB core grows by about 20 bytes, to 12,220 of 12,288
  (measured). A timing simulation of the DMA and both cores (300 random
  stall patterns, ring sizes 2-16) kept blocks in order with no
  duplicates, every block either sent or skipped, and the late/overrun
  counters equal to the true refill timing.
- Patch 0005 on hardware, built with the documented toolchain: unpacked
  and packed captures valid (RMS -42.3 / -42.4 dBFS, DC +8.1 / +8.6
  codes, as on stock). Both stall tests free of ADC FIFO overflows at
  every pause length (6 rows x 2 modes), `m4_slow_blocks` 0, rate
  20.001-20.004 MSPS, stall tolerance as in the section 8 table. The
  failed intermediate layouts are described in section 8.
- The five-patch series was folded from the ten patches tested above.
  Both cores compiled to the same object code as the tested build. All
  five apply in order to master with `git am --keep-cr`, and with
  stripped line endings through build-airspy-fw.sh's fallback.
- Overnight soak of that build (8 h 09 m, packed, 20 MSPS, macOS host,
  `airspy_stats -i 300`): 117 million blocks sent, and every 5-minute
  interval with the Mac awake (72 of them) had 0 skipped, late, overrun,
  FIFO or DMA errors. No watchdog resets.
- The Mac also slept seven times, for 28 s to 23 minutes, and that found a
  bug: the block sequence numbers were 16-bit, compared as signed. After a
  stall longer than 32,767 blocks (6.7 s packed), `skipped` came up short
  by whole multiples of 65,536 (all seven sleeps matched to within a
  second), and about half the time the USB core sent nothing for up to
  another 32,768 blocks after the host came back. Stock firmware jumps to
  the newest block, so it never had this.
- Fixed in 0005 with 32-bit sequence numbers, and checked with a
  bit-exact model of the M4 and USB-core arithmetic (`seqsim.c`): over
  300 random runs with stalls up to 150,000 blocks, 509 restarts, mode
  changes and sequence numbers crossing 2^32, every block was sent,
  skipped or dropped by a restart, all three counters matched the truth,
  and the USB core never sat idle with a block waiting. The same model
  with the old arithmetic reproduced the soak's numbers.
- The fix on hardware, built with the documented toolchain: the USB core
  got 16 bytes smaller, to 12,204 of 12,288 bytes (84 to spare).
  `long_stall_test.sh` paused the host's reader for 3, 10, 20 and 45 s
  in both modes. With the fix, every pause passed: at most 1 block
  unaccounted (up to 219,702 skipped in the 45 s packed pause), and about
  99% of new blocks sent in the 2 s after each pause. The same test on
  the build before the fix failed the 10, 20 and 45 s packed pauses: the
  USB core sent 0 blocks in the 2 s after the 10 s pause, and the longer
  pauses left exactly 65,536 and 196,608 blocks unaccounted. The
  short-stall tests were unchanged (section 8 table, final columns).
- Patch 0006 (128 KiB ring), checked before hardware: both cores compile
  with no new warnings; `seqsim.c` built with `-DRING_SIZE=0x20000u` passes
  the same 300 random runs with 8 and 16 slots; a script checked that the
  slot table never overlaps, stays inside both halves, and alternates
  banks between consecutive slots.
- Before 0006, an experiment (not part of the series) moved all of 0005's
  64 KiB ring into the code bank. It streamed valid data in both modes
  (-42.3 / -42.43 dBFS), with no ADC FIFO overflows or slow main-core
  reads and every block accounted for through 45 s pauses; USB catch-up
  got a little slower (packed, 1 ms pauses: 71 blocks lost per 50
  instead of 8).
- Patch 0006 on hardware, built with the documented toolchain: main-core
  code 22.5 KiB (25.5 KiB free below half B), USB core unchanged at
  12,204 bytes. Captures valid in both modes (-42.4 / -42.59 dBFS, DC
  +8.8 / +9.13 codes, no missing codes). Stall tests as in section 8.
  `long_stall_test.sh` passed every pause in both modes, 0 or 1 block
  unaccounted.
- Soak of 0006 (7 h, 16-bit, 20 MSPS, macOS host left idle,
  `airspy_stats -i 300`): 85 intervals, about 62 million blocks. 84
  intervals had 0 skipped, late, overrun, FIFO or DMA errors and no
  `m4-behind` or `m4-slow`. One had a single host pause of about 30 ms:
  65 blocks skipped and 1 overwritten, all counted, sending resumed at
  once. A pause that long is beyond any on-chip buffer (the chip's whole
  RAM holds about 7 ms of 16-bit samples).
- Patch 0006 at 24 MSPS packed: stall tolerance as in section 8 (nothing
  lost up to 1.5 ms), no ADC FIFO overflows or slow main-core blocks.
- **In service**, 0001-0006 on a Linux ADS-B station (airspy_adsb, packed,
  20 MSPS), next to a second station running the same decoder on stock
  firmware, from December 2026:
  - Device counters after 19 h 48 min of streaming: 348,211,969 blocks
    sent, 0 skipped, late or overrun, 0 FIFO or DMA errors, 0 slow
    main-core blocks, no faults or watchdog resets, one stream start.
    Range and descriptor counters read 1 each: that start (section 9).
    `hot` 1,081 blocks, 0.0003%.
  - `airspy_stats -i 300` through the night and the afternoon peak: no
    interval with a lost, late or corrupted block, and 20.00001 MSPS
    against the host's clock.
  - Decoding: over the 18 hours after the flash, the patched station's
    lead over the stock one was +0.13% in verified messages, +0.13% in
    positions and +0.21% in track-minutes, inside the range of the stock
    days before it (+0.13% to +0.25% in verified messages). Messages
    readsb couldn't verify (mostly DF4/DF5 replies from unknown
    addresses) swung by tens of percent from day to day on both stations,
    with or without the patches.
  - Uptime read 19 h 53 min against 19 h 48 min of streaming by block
    count: the watchdog's internal oscillator ran about 0.25% fast.
- Patch 0007: both cores compile with no new warnings (the USB core is
  unchanged). On hardware: three stream starts left `stream_starts` at 3
  and over-range, under-range, descriptor and `hot` at 0, where they read
  1 per start before. The 20 MSPS packed stall test matched 0006 (one
  long host pause cost 10 blocks at 2.0 ms; 2.5 ms was clean).
- **In service**, 0001-0007 on both stations overnight: 0 skipped, late
  or overrun in every steady-state interval, FIFO and DMA at 0. The counts
  around decoder starts and stops are listed under [Known
  behaviour](#known-behaviour).
- **24 MSPS in service:** one station ran airspy_adsb at 24 MSPS packed
  for 10 hours, with CRS 1 applied as designed: 0 blocks lost, no hardware
  errors. Over the same hours, the other station, at 20 MSPS, verified
  9% to 25% fewer radar replies (DF5, DF16, DF20, DF21) and slightly more
  ADS-B positions. That is a decoder result, not a firmware one.
- Patch 0008: both cores compile with no new warnings. In a clang build the
  USB core's code changes by two constants and nothing else; with the
  documented toolchain it is the same size as with 0007 (12,204 of 12,288
  bytes). The new `airspy_stats` tests and version 5 output ran against a
  simulated Airspy: a restart, no restart, a reset instead, a stream that
  never comes back, stock and version 4 firmware.
- Patch 0008 on hardware (spare R2, macOS host, 20 MSPS packed): `-T
  dma-stop` and `-T adc-stop` restarted the stream 0.19 s and 0.21 s after
  the trigger, and blocks flowed again 7 ms later at 20.00 MSPS, with
  nothing skipped, no FIFO, DMA or descriptor errors, and no reset. `-T
  stream-dead`: 23 restarts, then a watchdog reset 6.1 s after the
  trigger, back on USB 0.3 s later and reported as a reset for a stalled
  stream. `long_stall_test.sh` passed every pause (3 to 45 s) with
  `stream_restarts` still 0.
- Patch 0009, built with the documented toolchain: the USB core grows by
  16 bytes, to 12,220 of 12,288. On the spare (20 MSPS packed), three
  1-second `airspy_rx -n` captures left 8, 9 and 9 blocks at stop,
  `stream_stops` counted each, and published matched sent + skipped + left
  at stop exactly (14,809 blocks). After `long_stall_test.sh`, whose 3 to
  45 s pauses all passed and counted as skipped, it still matched exactly:
  517,235. One of the three captures skipped 10 blocks, most likely at its
  start. The 0008 `dma-stop` test still passed on the new layout (restart
  0.18 s after the trigger).
- Before 0010 (0001-0009 on the spare, 20 MSPS packed, `airspy_start`):
  start requests took 2.7, 3.6, 4.6, 5.5 or 7.5 ms, in steps of one
  calibration try, and 49 of 62 starts made more than the 14 blocks the
  ring keeps. Cold starts after a replug were no different from warm
  ones. 4 of 40 starts set range, descriptor or hot flags past the first
  block, all of them before the request ended.
- Patch 0010, built with the documented toolchain: the USB core grows by
  24 bytes, to 12,244 of 12,288 (44 free). On the spare, 40 starts (2.7 to
  8.5 ms) counted 10 to 38 blocks each at start, and none set a flag.
  Three `airspy_rx` captures: 0 skipped, late or overrun. Published
  matched sent + skipped + at start + at stop exactly (50,145 blocks), and
  `long_stall_test.sh` and the 0008 `dma-stop` test passed. An
  airspy_stats built for version 6 read the version 7 firmware and showed
  the counters it knew.
- Patch 0011, built with the documented toolchain (USB core unchanged):
  the loads and slowest moves in the section 13 table.
- Patch 0012: a model of its integer arithmetic on synthetic noise at -55,
  -42 and -30 dBFS put the median within 0.05 dB of the true RMS and the
  DC within 0.05 code. Built with the documented toolchain: the USB core
  grows by 8 bytes, to 12,252 of 12,288. On the spare: 20 MSPS packed,
  load 74%, every block measured, slowest move 165 µs of 205; 24 MSPS
  packed, load 87%, half the blocks measured, slowest move 165 µs of 171;
  no slow main-core blocks in either. Against `adc_headroom.py` on 16-bit
  captures of the same stream (antenna off): median -49.7 dBFS against an
  RMS of -49.8 at gain 19, -55.4 against -55.6 at gain 10; DC +8.3 codes
  against +8.4 and +8.3. At 24 MSPS the DC read +15.0, matching the +15.1
  measured for 0003 at that bias current.
- Patch 0013: in the compiled table, all 31 request numbers point to the
  same handlers as before. Built with the documented toolchain: the USB
  core's code and initialised data shrink by 132 bytes, to 12,120 of
  12,288 (168 free). On the spare: `airspy_info` and `airspy_stats` read
  everything as before, a 20 MSPS packed capture streamed normally, the
  0008 `dma-stop` test passed, and flashing the same image again through
  the patched firmware's own erase and write requests read back byte for
  byte.
- **In service, 0001-0013** on both stations (airspy_adsb, 20 MSPS packed,
  one antenna through a splitter), first 17 hours: 299.8 and 301.0 million
  blocks sent, 0 lost, late or corrupted, no clips, FIFO or DMA errors, no
  stall restarts and no watchdog resets (uptime unbroken); 0.0034% and
  0.0037% of blocks hot. Over 16 full hours, the two stations' positions,
  verified messages, track minutes and aircraft at FlightAware stayed
  within 0.7% of each other, as close as over the same hours the day
  before on 0001-0007. The meter measured every block, about 17.58 million
  slices an hour. In the quietest hours the median sat 0.6 to 0.9 dB above
  the floor, as on noise alone; in busy hours aircraft lifted it 2 to 4 dB
  above. The busiest 1% read 0.76 dB higher on one station than the other
  in every hour, within 0.1 dB: the gain difference between the two paths
  after the splitter.

### Measuring headroom directly: adc_headroom.py

`adc_headroom.py` analyses a short raw capture and reports the peak and RMS
level in dBFS and how many samples sit at the ADC's limits:

    airspy_rx -r cap.raw -t 5 -p 0 -a 20000000 -f 1090 -g 19 -n 40000000
    python3 adc_headroom.py cap.raw

`-p 0` is required (the script reads unpacked 16-bit samples). With `-t 5`,
airspy_rx counts `-n` in 12-bit samples, so an unpacked file holds three
quarters of that: 30M samples (1.5 s at 20 MSPS) here. Peaks
bunching up just below −2 dBFS, with little gap between peak and RMS, mean
the tuner is compressing.

Airspy's repository also has two unmerged branches worth knowing about:
`timestamp` (2018, adds a frame counter and ADC status inside the sample
stream, which needs host support) and `adsb` (2015, Malcolm Robb's message
queue between the two cores). These patches are separate from both and need
no host changes.

## License

GPL-2.0-or-later, the same as airspyone_firmware: the full text is in
`LICENSE`. The patches modify GPL source files and keep their notices; the
tools carry `SPDX-License-Identifier: GPL-2.0-or-later`. The source for any
firmware binary published here is airspyone_firmware at `cf1a374` plus the
patches in `patches/`, built with `build-airspy-fw.sh`.

This project is independent and not affiliated with or endorsed by Airspy.
