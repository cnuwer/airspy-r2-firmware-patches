# v1.0.0: health counters, watchdog and a 128 KiB send ring for the Airspy R2

Seven patches to Airspy's open-source firmware ([airspyone_firmware], commit
`cf1a374`). Host software is unchanged: airspy_adsb, airspy_rx, SDR++,
dump1090 and anything else built on libairspy work as before.

[airspyone_firmware]: https://github.com/airspy/airspyone_firmware

## What's in it

- **Health counters** (0001, 0007): the Airspy counts every block of samples
  it makes and what happened to it (sent, lost, or sent while being
  overwritten), plus ADC and DMA errors. Read them with `airspy_stats`,
  alongside your decoder. In steady state, a healthy device reads 0 on every
  error counter.
- **Overload gauge, `hot`** (0002): counts blocks where the signal came
  within 3 dB of full scale, the sign of a tuner overloaded by too much
  gain.
- **ADC bias current matched to the sample rate** (0003): 24 MSPS now gets
  the current NXP specifies for that speed. Nothing changes at 20 MSPS.
- **Watchdog** (0004): if either core hangs or crashes, the Airspy resets
  itself within about 5 seconds and records why, instead of going silent
  until someone unplugs it.
- **Bigger send buffer with in-order catch-up** (0005, 0006): 128 KiB
  waiting for USB instead of the stock 32 KiB ring, sent oldest first after
  a hiccup, with every lost block counted exactly.

## Measured

On an Airspy R2 at 20 MSPS, with `airspy_stall` pausing the host on
purpose, 50 times per pause length:

| | Stock firmware | This release |
|---|---|---|
| Send window (16-bit / packed) | about 0.4 ms | 2.5 ms / 2.9 ms |
| Longest pause with no block lost or corrupted (16-bit / packed) | under 0.3 ms | 1.5 ms / 2.5 ms |
| Host pause of 3 to 45 s | jumps to the newest block; nothing counted | every block counted; sending resumes at once |
| Firmware hang | silent until replugged | resets within about 5 s |

At 24 MSPS packed, nothing was lost with pauses up to 1.5 ms.

In service on a Linux ADS-B station (airspy_adsb, packed, 20 MSPS), next to
a second station on stock firmware: 348 million blocks over 19 h 48 min of
streaming, none lost, late or corrupted, no hardware errors and no watchdog
resets. The patched station's verified-message lead over the stock one
(+0.13%) stayed inside the range it showed when both ran stock firmware.

## Install

1. Back up the firmware you have now:

       airspy_spiflash -r my_backup.bin -l 65536

2. Download `airspy_rom_to_ram.bin` and `airspy_rom_to_ram.bin.sha256`
   from this release and check them (`sha256sum -c` on Linux):

       shasum -a 256 -c airspy_rom_to_ram.bin.sha256

3. Flash, then unplug and replug the Airspy:

       airspy_spiflash -w airspy_rom_to_ram.bin

4. Build `airspy_stats` from `tools/` and check the firmware answers:

       cc -O2 -Wall -o airspy_stats airspy_stats.c $(pkg-config --cflags --libs libusb-1.0)
       ./airspy_stats -r

   The first line should include `version=4`.

To go back, flash your backup with `airspy_spiflash -w my_backup.bin`. The
README covers recovery for a device that no longer shows up on USB.

To build the firmware yourself instead, run `./build-airspy-fw.sh` from
the top of the repository (needs Docker). It uses the GNU ARM 4.7-2013q3
toolchain Airspy documents, as this release's binary did.

## Compatibility

- **Behaviour differences you might notice:** stock firmware sends one
  extra block at the start of a stream, before any real samples, and this
  firmware doesn't. At 24 MSPS the ADC runs at bias current 1 instead of 0.
  A watchdog reset looks to the computer like a quick unplug and replug, so
  make sure your decoder's service restarts on its own
  (`systemctl show airspy_adsb -p Restart` should not say `no`).
- **Tested on the Airspy R2 only.** The Airspy Mini shares most of this
  firmware but wasn't tried.
- **Use the `airspy_stats` from this release.** Older copies refuse the
  larger counter layout.
- **Counts around a start or stop are normal:** a few hundred skipped
  blocks when a decoder stops or restarts, occasionally a few at the first
  stream after power-up, and now and then `clip hi 1 lo 1` as a decoder
  starts. The README's Known behaviour section explains each. Only counts
  in steady-state intervals point to a problem.
- **Tested at:** patches 0001-0006 on two units, one in service; all seven
  on the spare and then on two stations in service, one of them for 10
  hours at 24 MSPS with no blocks lost.

## Source

GPL-2.0-or-later, as upstream. The binary is built from airspyone_firmware
`cf1a374` plus `patches/0001` to `0007` in this tag.

This project is independent and not affiliated with or endorsed by Airspy.
