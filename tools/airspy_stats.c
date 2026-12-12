/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * airspy_stats - poll the streaming/ADC counters of Airspy R2/Mini devices
 * running firmware with the AIRSPY_GET_STATS request (vendor request 28),
 * set the ADC bias current (AIRSPY_SET_ADC_CRS, 29) and test the watchdog
 * (AIRSPY_TEST_CRASH, 30). While polling it follows a device through a
 * reset and reports why it reset.
 *
 * It never claims the USB interface, so it can run alongside airspy_adsb,
 * SDR++ or anything else that is streaming from the same device.
 *
 * With -j it also writes the counters to a JSON file after every poll, for
 * other programs to show (fa-funnel's Airspy health card reads it); -Q drops
 * the per-interval lines, for running it as a service. With -j it keeps
 * running when an Airspy has stock firmware, marks it "custom_firmware":
 * false in the file, and picks the counters up as soon as the custom
 * firmware is flashed (and the other way round).
 *
 * Build:  gcc -O2 -Wall -o airspy_stats airspy_stats.c $(pkg-config --cflags --libs libusb-1.0)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 */

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libusb.h>

#define AIRSPY_VID           0x1d50
#define AIRSPY_PID           0x60a1
#define AIRSPY_GET_STATS     28
#define AIRSPY_SET_ADC_CRS   29
#define AIRSPY_TEST_CRASH    30
#define AIRSPY_TEST_CRASH_KEY 0xC0DE
#define AIRSPY_STATS_VERSION 9   /* newest version this tool knows (newer ones only add fields) */
#define STATS_SIZE           64  /* versions 1 and 2 */
#define STATS_SIZE_V3        80  /* version 3 */
#define STATS_SIZE_V4        104 /* version 4 */
#define STATS_SIZE_V5        124 /* version 5 */
#define STATS_SIZE_V6        132 /* version 6 */
#define STATS_SIZE_V7        136 /* version 7 */
#define STATS_SIZE_V8        144 /* version 8 */
#define STATS_SIZE_V9        508 /* version 9 */
#define STATS_SIZE_MAX       STATS_SIZE_V9
#define METER_BINS           64  /* RF level meter: 1 dB bins */
#define METER_LOW_DBFS       (-63) /* bin 0 is below this; bin k covers LOW-1+k to LOW+k dBFS */
#define METER_OFFSET         240 /* meter fields in the version 9 reply */
#define M4_STREAM_HZ         140000000.0 /* main-core clock while streaming */
#define ADC_CRS_MAX          4
#define ADC_CRS_AUTO         0xFF
#define ADC_CRS_NONE         0xFF
#define ADC_CRS_FORCED       (1u << 8)

#define WDT_ENABLED          (1u << 0)
#define WDT_GUARD            (1u << 1)
#define WDT_LAST_RESET       (1u << 2)
#define WDT_M0_SEEN          (1u << 3)
#define WDT_FAULT_M0         (1u << 4)
#define WDT_FAULT_M4         (1u << 5)
#define WDT_STALL            (1u << 6)   /* the watchdog reset was for a stream that would not restart */
#define STALL_RESTARTS_MAX   3           /* restarts in a row before the firmware lets the watchdog reset */
#define WDT_QUICK_S          60   /* resets sooner than this after boot count toward the guard */
#define WDT_TIMEOUT_S        5
#define MAX_DEVICES          8
#define USB_TIMEOUT_MS       1000

#define FLAG_STREAMING (1u << 0)
#define FLAG_PACKING   (1u << 1)

/* Mirror of airspy_stats_t in the firmware (common/airspy_stats.h) */
typedef struct
{
  uint16_t version;
  uint16_t size;
  uint32_t flags;
  uint32_t usb_block_bytes;
  uint32_t stream_starts;
  uint32_t dma_blocks;
  uint32_t published_blocks;
  uint32_t sent_blocks;
  uint32_t skipped_blocks;
  uint32_t late_blocks;
  uint32_t overrun_blocks;
  uint32_t adc_over_range;
  uint32_t adc_under_range;
  uint32_t adc_fifo_overflow;
  uint32_t adc_dscr_error;
  uint32_t dma_error;
  uint32_t adc_hot_blocks;   /* version 2 and later (was reserved in version 1) */
  /* version 3 and later (has_v3 set) */
  int has_v3;
  uint32_t adc_crs_request;  /* 0..4, or ADC_CRS_AUTO */
  uint32_t adc_crs_active;   /* bits 7..0: CRS at the last ADC start (ADC_CRS_NONE: not started), + ADC_CRS_FORCED */
  uint32_t adc_rate_hz;
  /* version 4 and later (has_v4 set) */
  int has_v4;
  uint32_t uptime_s;
  uint32_t wdt_flags;
  uint32_t wdt_resets;
  uint32_t faults;
  uint32_t fault_pc;
  uint32_t prev_uptime_s;
  uint32_t m4_slow_blocks;   /* patch 0005 (reserved, 0, before) */
  /* version 5 and later (has_v5 set) */
  int has_v5;
  uint32_t stream_restarts;  /* ADC and DMA restarted in place after a stall (patch 0008) */
  /* version 6 and later (has_v6 set) */
  int has_v6;
  uint32_t skipped_at_stop;  /* blocks still unsent when the host stopped streaming (patch 0009) */
  uint32_t stream_stops;
  /* version 7 and later (has_v7 set) */
  int has_v7;
  uint32_t skipped_at_start; /* blocks made while the tuner was set up at a start (patch 0010) */
  /* version 8 and later (has_v8 set) */
  int has_v8;
  uint32_t m4_busy_us;       /* main core's time spent moving blocks (patch 0011) */
  uint32_t m4_block_max_cycles;
  /* version 9 and later (has_v9 set): RF level meter (patch 0012) */
  int has_v9;
  uint32_t meter_slices, meter_skipped, meter_dc_sum;
  uint32_t meter_hist[METER_BINS];
} stats_t;

/* RF levels over an interval (or since boot), from the meter's counters */
typedef struct
{
  int valid;              /* at least one slice measured */
  uint32_t slices, skipped;
  double floor_dbfs;      /* 10th percentile of slice levels */
  double median_dbfs;
  double top_dbfs;        /* 99th percentile: the busiest 1% */
  double dc_codes;        /* average DC offset, in ADC codes */
} rf_t;

/* Counter totals carried across device resets while polling */
typedef struct
{
  uint64_t sent, skipped, late, overrun, hot, dma, over, under, fifo, dmaerr, dscr, starts, stalls;
  uint64_t at_stop, stops, at_start;
} totals_t;

typedef struct
{
  libusb_device_handle *handle;   /* NULL while the device is gone (reset, unplugged) */
  char serial[64];
  int ok;            /* device answered at least once */
  stats_t first;     /* first read of this connection, for totals */
  stats_t prev;      /* previous read, for interval deltas */
  totals_t carried;  /* totals from earlier connections (before a reset) */
  int resets_seen;   /* reconnections while polling */
  double first_time;
  double prev_time;
  double lost_time;  /* when the device went away */
  int online;        /* answering on USB right now */
  int stock;         /* answers on USB but has no stats request (stock firmware) */
  int have_interval; /* before..prev is a complete interval, for the JSON file */
  stats_t before;    /* read before prev */
  double before_time;
} device_t;

static libusb_context *usb_ctx = NULL;

static volatile sig_atomic_t stop_requested = 0;

static void on_signal(int sig)
{
  (void)sig;
  stop_requested = 1;
}

static double now_seconds(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static uint32_t rd32(const unsigned char *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Decode the little-endian reply field by field (no struct packing assumptions) */
static void decode_stats(const unsigned char *buf, int len, stats_t *s)
{
  memset(s, 0, sizeof(*s));
  s->version = (uint16_t)(buf[0] | (buf[1] << 8));
  s->size = (uint16_t)(buf[2] | (buf[3] << 8));
  s->flags = rd32(buf + 4);
  s->usb_block_bytes = rd32(buf + 8);
  s->stream_starts = rd32(buf + 12);
  s->dma_blocks = rd32(buf + 16);
  s->published_blocks = rd32(buf + 20);
  s->sent_blocks = rd32(buf + 24);
  s->skipped_blocks = rd32(buf + 28);
  s->late_blocks = rd32(buf + 32);
  s->overrun_blocks = rd32(buf + 36);
  s->adc_over_range = rd32(buf + 40);
  s->adc_under_range = rd32(buf + 44);
  s->adc_fifo_overflow = rd32(buf + 48);
  s->adc_dscr_error = rd32(buf + 52);
  s->dma_error = rd32(buf + 56);
  s->adc_hot_blocks = rd32(buf + 60);
  if(s->version >= 3 && len >= STATS_SIZE_V3)
  {
    s->has_v3 = 1;
    s->adc_crs_request = rd32(buf + 64);
    s->adc_crs_active = rd32(buf + 68);
    s->adc_rate_hz = rd32(buf + 72);
  }
  if(s->version >= 4 && len >= STATS_SIZE_V4)
  {
    s->has_v4 = 1;
    s->uptime_s = rd32(buf + 76);
    s->wdt_flags = rd32(buf + 80);
    s->wdt_resets = rd32(buf + 84);
    s->faults = rd32(buf + 88);
    s->fault_pc = rd32(buf + 92);
    s->prev_uptime_s = rd32(buf + 96);
    s->m4_slow_blocks = rd32(buf + 100);
  }
  /* Bytes 104 to 119 are the firmware's internal words, not counters */
  if(s->version >= 5 && len >= STATS_SIZE_V5)
  {
    s->has_v5 = 1;
    s->stream_restarts = rd32(buf + 120);
  }
  if(s->version >= 6 && len >= STATS_SIZE_V6)
  {
    s->has_v6 = 1;
    s->skipped_at_stop = rd32(buf + 124);
    s->stream_stops = rd32(buf + 128);
  }
  if(s->version >= 7 && len >= STATS_SIZE_V7)
  {
    s->has_v7 = 1;
    s->skipped_at_start = rd32(buf + 132);
  }
  if(s->version >= 8 && len >= STATS_SIZE_V8)
  {
    s->has_v8 = 1;
    s->m4_busy_us = rd32(buf + 136);
    s->m4_block_max_cycles = rd32(buf + 140);
  }
  /* Bytes 144 to 239 are the firmware's internal words, not counters */
  if(s->version >= 9 && len >= STATS_SIZE_V9)
  {
    int k;

    s->has_v9 = 1;
    s->meter_slices = rd32(buf + METER_OFFSET);
    s->meter_skipped = rd32(buf + METER_OFFSET + 4);
    s->meter_dc_sum = rd32(buf + METER_OFFSET + 8);
    for(k = 0; k < METER_BINS; k++)
      s->meter_hist[k] = rd32(buf + METER_OFFSET + 12 + 4 * k);
  }
}

/* q-quantile of slice levels in dBFS, straight-line within a 1 dB bin */
static double meter_quantile(const uint32_t *h, uint32_t n, double q)
{
  double t = q * n, c = 0;
  int k;

  for(k = 0; k < METER_BINS; k++)
  {
    if(h[k] && c + h[k] >= t)
      return METER_LOW_DBFS - 1 + k + (t - c) / h[k];
    c += h[k];
  }
  return METER_LOW_DBFS - 1 + METER_BINS;
}

/* RF levels from a to b (a zeroed: since boot) */
static rf_t rf_between(const stats_t *a, const stats_t *b)
{
  rf_t r;
  uint32_t h[METER_BINS];
  int k;

  memset(&r, 0, sizeof(r));
  if(!b->has_v9)
    return r;
  r.slices = b->meter_slices - a->meter_slices;
  r.skipped = b->meter_skipped - a->meter_skipped;
  for(k = 0; k < METER_BINS; k++)
    h[k] = b->meter_hist[k] - a->meter_hist[k];
  if(r.slices == 0)
    return r;
  r.valid = 1;
  r.floor_dbfs = meter_quantile(h, r.slices, 0.10);
  r.median_dbfs = meter_quantile(h, r.slices, 0.50);
  r.top_dbfs = meter_quantile(h, r.slices, 0.99);
  r.dc_codes = (int32_t)(b->meter_dc_sum - a->meter_dc_sum) / 16.0 / r.slices;
  return r;
}

/* Main-core load over an interval, in percent (-1: unknown) */
static double m4_load_pct(const stats_t *a, const stats_t *b, double seconds)
{
  if(!b->has_v8 || !a->has_v8 || seconds <= 0)
    return -1.0;
  return (b->m4_busy_us - a->m4_busy_us) / (seconds * 1e4);
}

/* Time between DMA blocks at the current rate, in microseconds (0: unknown) */
static double block_period_us(const stats_t *s)
{
  if(!s->has_v3 || s->adc_rate_hz == 0)
    return 0.0;
  return 1e6 * ((s->flags & FLAG_PACKING) ? 4096.0 : 8192.0) / s->adc_rate_hz;
}

/* Returns 0 on success, a libusb error code otherwise */
static int read_stats(libusb_device_handle *h, stats_t *s)
{
  unsigned char buf[STATS_SIZE_MAX];
  int r;

  memset(buf, 0, sizeof(buf));
  r = libusb_control_transfer(h,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
        AIRSPY_GET_STATS, 0, 0, buf, sizeof(buf), USB_TIMEOUT_MS);
  if(r < 0)
    return r;
  if(r < STATS_SIZE)
    return LIBUSB_ERROR_OVERFLOW;

  decode_stats(buf, r, s);
  return 0;
}

/* AIRSPY_SET_ADC_CRS: 0..ADC_CRS_MAX, or ADC_CRS_AUTO */
static int set_adc_crs(libusb_device_handle *h, unsigned value)
{
  int r = libusb_control_transfer(h,
        LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
        AIRSPY_SET_ADC_CRS, 0, (uint16_t)value, NULL, 0, USB_TIMEOUT_MS);
  return (r < 0) ? r : 0;
}

/* "CRS 1 (auto)", "CRS 3 (forced)", "not started yet" */
static const char *crs_text(const stats_t *s, char *out, size_t out_len)
{
  unsigned crs = s->adc_crs_active & 0xFF;

  if(!s->has_v3)
    snprintf(out, out_len, "n/a");
  else if(crs == ADC_CRS_NONE)
    snprintf(out, out_len, "not started yet");
  else
    snprintf(out, out_len, "CRS %u (%s)", crs, (s->adc_crs_active & ADC_CRS_FORCED) ? "forced" : "auto");
  return out;
}

static const char *crs_request_text(uint32_t request, char *out, size_t out_len)
{
  if(request == ADC_CRS_AUTO)
    snprintf(out, out_len, "auto");
  else
    snprintf(out, out_len, "CRS %u", (unsigned)request);
  return out;
}

static void read_serial(libusb_device_handle *h, libusb_device *dev, char *out, size_t out_len)
{
  struct libusb_device_descriptor desc;
  unsigned char str[64];
  int r;

  snprintf(out, out_len, "unknown");
  if(libusb_get_device_descriptor(dev, &desc) != 0 || desc.iSerialNumber == 0)
    return;

  r = libusb_get_string_descriptor_ascii(h, desc.iSerialNumber, str, sizeof(str) - 1);
  if(r <= 0)
    return;
  str[r] = 0;

  /* Airspy format: "AIRSPY SN:" followed by 16 hex digits */
  if(r == 26 && strncmp((char *)str, "AIRSPY SN:", 10) == 0)
    snprintf(out, out_len, "%s", (char *)str + 10);
  else
    snprintf(out, out_len, "%s", (char *)str);
}

/* Case-insensitive "does serial end with filter" (so a short suffix is enough) */
static int serial_matches(const char *serial, const char *filter)
{
  size_t ls = strlen(serial), lf = strlen(filter), i;

  if(lf == 0)
    return 1;
  if(lf > ls)
    return 0;
  for(i = 0; i < lf; i++)
  {
    char a = serial[ls - lf + i], b = filter[i];
    if(a >= 'a' && a <= 'z') a = (char)(a - 32);
    if(b >= 'a' && b <= 'z') b = (char)(b - 32);
    if(a != b)
      return 0;
  }
  return 1;
}

/* Samples carried by one ADC DMA block: 16 KiB unpacked, 8 KiB raw when packing */
static double samples_per_dma_block(const stats_t *s)
{
  return (s->flags & FLAG_PACKING) ? 4096.0 : 8192.0;
}

static void print_header(void)
{
  printf("Counts are per interval. skipped = blocks never sent (lost); late = sent while\n"
         "being overwritten (at risk); overrun = sent after being overwritten (corrupted);\n"
         "at start / at stop = blocks made while the tuner was set up at a start, or\n"
         "still unsent when the decoder stopped the stream (not losses);\n"
         "hot = ADC blocks with a sample past -3 dBFS (tuner near/into compression);\n"
         "rf = signal level from slices of each block: floor (10th percentile, about\n"
         "0.8 dB under the noise level), median, top (busiest 1%%), DC offset in codes;\n"
         "clip = ADC blocks at the ADC rails (rare: the tuner limits first);\n"
         "fifo/dma = hardware errors. Ignore lines marked off or restarted.\n\n");
}

static void print_interval(device_t *d, const stats_t *s, double t)
{
  const stats_t *p = &d->prev;
  double dt = t - d->prev_time;
  uint32_t dma = s->dma_blocks - p->dma_blocks;
  uint32_t pub = s->published_blocks - p->published_blocks;
  uint32_t sent = s->sent_blocks - p->sent_blocks;
  uint32_t late = s->late_blocks - p->late_blocks;
  double msps = (dt > 0) ? (dma * samples_per_dma_block(s) / dt / 1e6) : 0.0;
  char clock[16];
  time_t wall = time(NULL);

  strftime(clock, sizeof(clock), "%H:%M:%S", localtime(&wall));

  printf("%s %s %-3s %-6s %6.2f MSPS | sent %u skipped %u late %u (%.2f%%) overrun %u",
         clock, d->serial,
         (s->flags & FLAG_STREAMING) ? "RX" : "off",
         (s->flags & FLAG_PACKING) ? "packed" : "16bit",
         msps,
         sent,
         s->skipped_blocks - p->skipped_blocks,
         late, sent ? (100.0 * late / sent) : 0.0,
         s->overrun_blocks - p->overrun_blocks);

  /*
    The M4 moves (and in packed mode packs) each DMA block before publishing
    it, so one block can be "in flight" when the counters are read: a
    difference of +1 or -1 between intervals is normal. 2 or more means it
    fell behind. (On stock firmware this only applied in packed mode.)
  */
  if((int32_t)(dma - pub) >= 2)
    printf(" m4-behind %d", (int)(dma - pub));

  if(s->version >= 2)
  {
    uint32_t hot = s->adc_hot_blocks - p->adc_hot_blocks;
    printf(" | hot %u (%.2f%%)", hot, dma ? (100.0 * hot / dma) : 0.0);
  }

  if(s->has_v3 && (s->adc_crs_active & 0xFF) != ADC_CRS_NONE)
    printf(" | crs %u%s", (unsigned)(s->adc_crs_active & 0xFF),
           (s->adc_crs_active & ADC_CRS_FORCED) ? " forced" : "");

  printf(" | clip hi %u lo %u | fifo %u dma %u",
         s->adc_over_range - p->adc_over_range,
         s->adc_under_range - p->adc_under_range,
         s->adc_fifo_overflow - p->adc_fifo_overflow,
         s->dma_error - p->dma_error);

  if(s->m4_slow_blocks != p->m4_slow_blocks)
    printf(" | m4-slow %u", s->m4_slow_blocks - p->m4_slow_blocks);
  if(s->has_v8 && (s->flags & FLAG_STREAMING))
    printf(" | m4 %.0f%%", m4_load_pct(p, s, dt));
  {
    rf_t rf = rf_between(p, s);

    if(rf.valid)
    {
      printf(" | rf floor %.1f med %.1f top %.1f dBFS dc %+.1f", rf.floor_dbfs, rf.median_dbfs,
             rf.top_dbfs, rf.dc_codes);
      if(rf.skipped * 200 > rf.slices + rf.skipped)
        printf(" (%.0f%% measured)", 100.0 * rf.slices / (rf.slices + rf.skipped));
    }
  }
  if(s->stream_restarts != p->stream_restarts)
    printf(" | STALLED, restarted x%u", s->stream_restarts - p->stream_restarts);
  if(s->skipped_at_start != p->skipped_at_start)
    printf(" | at start %u", s->skipped_at_start - p->skipped_at_start);
  if(s->skipped_at_stop != p->skipped_at_stop)
    printf(" | at stop %u", s->skipped_at_stop - p->skipped_at_stop);
  if(s->stream_starts != p->stream_starts)
    printf(" | restarted x%u", s->stream_starts - p->stream_starts);
  if(s->adc_dscr_error != p->adc_dscr_error)
    printf(" | dscr-err %u", s->adc_dscr_error - p->adc_dscr_error);
  printf("\n");
}

/* Add the counter changes from a to b (one connection) into t */
static void totals_add(totals_t *t, const stats_t *a, const stats_t *b)
{
  t->sent += b->sent_blocks - a->sent_blocks;
  t->skipped += b->skipped_blocks - a->skipped_blocks;
  t->late += b->late_blocks - a->late_blocks;
  t->overrun += b->overrun_blocks - a->overrun_blocks;
  t->hot += b->adc_hot_blocks - a->adc_hot_blocks;
  t->dma += b->dma_blocks - a->dma_blocks;
  t->over += b->adc_over_range - a->adc_over_range;
  t->under += b->adc_under_range - a->adc_under_range;
  t->fifo += b->adc_fifo_overflow - a->adc_fifo_overflow;
  t->dmaerr += b->dma_error - a->dma_error;
  t->dscr += b->adc_dscr_error - a->adc_dscr_error;
  t->starts += b->stream_starts - a->stream_starts;
  t->stalls += b->stream_restarts - a->stream_restarts;
  t->at_stop += b->skipped_at_stop - a->skipped_at_stop;
  t->stops += b->stream_stops - a->stream_stops;
  t->at_start += b->skipped_at_start - a->skipped_at_start;
}

static void print_totals(device_t *d)
{
  totals_t t = d->carried;

  totals_add(&t, &d->first, &d->prev);

  printf("%s totals over %.0f s: sent %llu, skipped %llu, late %llu, overrun %llu, ",
         d->serial, d->prev_time - d->first_time,
         (unsigned long long)t.sent, (unsigned long long)t.skipped,
         (unsigned long long)t.late, (unsigned long long)t.overrun);
  if(d->prev.version >= 2)
    printf("hot %llu of %llu ADC blocks, ", (unsigned long long)t.hot, (unsigned long long)t.dma);
  printf("clip hi %llu lo %llu, fifo %llu, dma %llu, dscr-err %llu, restarts %llu",
         (unsigned long long)t.over, (unsigned long long)t.under, (unsigned long long)t.fifo,
         (unsigned long long)t.dmaerr, (unsigned long long)t.dscr, (unsigned long long)t.starts);
  if(d->prev.has_v5)
    printf(", stall restarts %llu", (unsigned long long)t.stalls);
  if(d->prev.has_v7)
    printf(", made during tuner setup %llu", (unsigned long long)t.at_start);
  if(d->prev.has_v6)
    printf(", left at stop %llu over %llu stop%s", (unsigned long long)t.at_stop,
           (unsigned long long)t.stops, (t.stops == 1) ? "" : "s");
  if(d->resets_seen)
    printf(", device resets %d", d->resets_seen);
  printf("\n");
  {
    rf_t rf = rf_between(&d->first, &d->prev);

    if(rf.valid)
      printf("%s RF level over the run: floor %.1f, median %.1f, busiest 1%% %.1f dBFS, DC %+.2f "
             "codes, %u slices (%.1f%% of blocks measured)\n", d->serial, rf.floor_dbfs,
             rf.median_dbfs, rf.top_dbfs, rf.dc_codes, rf.slices,
             100.0 * rf.slices / (rf.slices + rf.skipped));
  }
}

/* "3d04h", "2h05m", "4m10s", "35s" */
static const char *duration_text(uint32_t s, char *out, size_t out_len)
{
  if(s >= 86400)
    snprintf(out, out_len, "%ud%02uh", s / 86400, (s % 86400) / 3600);
  else if(s >= 3600)
    snprintf(out, out_len, "%uh%02um", s / 3600, (s % 3600) / 60);
  else if(s >= 60)
    snprintf(out, out_len, "%um%02us", s / 60, s % 60);
  else
    snprintf(out, out_len, "%us", s);
  return out;
}

/* One line on uptime, watchdog state and reset history (version 4) */
static void print_health(const device_t *d, const stats_t *s)
{
  char up[24], prev[24];

  if(!s->has_v4)
    return;

  printf("%s: up %s, watchdog %s", d->serial, duration_text(s->uptime_s, up, sizeof(up)),
         (s->wdt_flags & WDT_ENABLED) ? "on" :
         (s->wdt_flags & WDT_GUARD) ? "OFF (3 quick resets in a row; replug to re-arm)" : "off");
  if(s->wdt_flags & WDT_LAST_RESET)
    printf(", last start was a WATCHDOG RESET (previous run lasted %s%s)",
           duration_text(s->prev_uptime_s, prev, sizeof(prev)),
           (s->wdt_flags & WDT_STALL) ? "; its stream had stalled and would not restart" : "");
  printf(", %u watchdog reset%s since it last started normally", s->wdt_resets,
         (s->wdt_resets == 1) ? "" : "s");
  if(s->faults)
    printf(", %u fault%s, last on the %s at 0x%08x", s->faults, (s->faults == 1) ? "" : "s",
           (s->wdt_flags & WDT_FAULT_M0) ? "M0 (USB) core" : "M4 core", s->fault_pc);
  if(s->has_v5 && s->stream_restarts)
    printf(", stream restarted after a stall %u time%s since it started", s->stream_restarts,
           (s->stream_restarts == 1) ? "" : "s");
  if(s->has_v8 && s->m4_block_max_cycles)
  {
    double us = s->m4_block_max_cycles / (M4_STREAM_HZ / 1e6), period = block_period_us(s);

    printf(", slowest block move %.0f us", us);
    if(period > 0)
      printf(" (%.0f%% of the %.0f us between blocks)", 100.0 * us / period, period);
  }
  printf("\n");
}

static void print_raw(const device_t *d, const stats_t *s)
{
  printf("serial=%s version=%u flags=0x%x usb_block_bytes=%u stream_starts=%u "
         "dma_blocks=%u published_blocks=%u sent_blocks=%u skipped_blocks=%u "
         "late_blocks=%u overrun_blocks=%u adc_over_range=%u adc_under_range=%u "
         "adc_fifo_overflow=%u adc_dscr_error=%u dma_error=%u adc_hot_blocks=%u\n",
         d->serial, s->version, s->flags, s->usb_block_bytes, s->stream_starts,
         s->dma_blocks, s->published_blocks, s->sent_blocks, s->skipped_blocks,
         s->late_blocks, s->overrun_blocks, s->adc_over_range, s->adc_under_range,
         s->adc_fifo_overflow, s->adc_dscr_error, s->dma_error, s->adc_hot_blocks);
  if(s->has_v3)
  {
    char req[16];

    if(s->adc_crs_request == ADC_CRS_AUTO)
      snprintf(req, sizeof(req), "auto");
    else
      snprintf(req, sizeof(req), "%u", (unsigned)s->adc_crs_request);
    printf("serial=%s adc_crs_request=%s adc_crs_active=0x%x adc_rate_hz=%u\n",
           d->serial, req, s->adc_crs_active, s->adc_rate_hz);
  }
  if(s->has_v4)
    printf("serial=%s uptime_s=%u wdt_flags=0x%x wdt_resets=%u faults=%u fault_pc=0x%08x "
           "prev_uptime_s=%u m4_slow_blocks=%u\n", d->serial, s->uptime_s, s->wdt_flags,
           s->wdt_resets, s->faults, s->fault_pc, s->prev_uptime_s, s->m4_slow_blocks);
  if(s->has_v5)
    printf("serial=%s stream_restarts=%u\n", d->serial, s->stream_restarts);
  if(s->has_v6)
    printf("serial=%s skipped_at_stop=%u stream_stops=%u\n", d->serial, s->skipped_at_stop,
           s->stream_stops);
  if(s->has_v7)
    printf("serial=%s skipped_at_start=%u\n", d->serial, s->skipped_at_start);
  if(s->has_v8)
    printf("serial=%s m4_busy_us=%u m4_block_max_cycles=%u\n", d->serial, s->m4_busy_us,
           s->m4_block_max_cycles);
  if(s->has_v9)
  {
    int k;

    printf("serial=%s meter_slices=%u meter_skipped=%u meter_dc_sum=%d meter_hist=", d->serial,
           s->meter_slices, s->meter_skipped, (int32_t)s->meter_dc_sum);
    for(k = 0; k < METER_BINS; k++)
      printf("%s%u", k ? "," : "", s->meter_hist[k]);
    printf("\n");
  }
}

/* Open the Airspy whose serial is exactly this one; NULL if it is not there */
static libusb_device_handle *open_by_serial(const char *serial)
{
  libusb_device **list = NULL;
  libusb_device_handle *found = NULL;
  ssize_t n, i;

  n = libusb_get_device_list(usb_ctx, &list);
  if(n < 0)
    return NULL;
  for(i = 0; i < n && !found; i++)
  {
    struct libusb_device_descriptor desc;
    libusb_device_handle *h;
    char sn[64];

    if(libusb_get_device_descriptor(list[i], &desc) != 0)
      continue;
    if(desc.idVendor != AIRSPY_VID || desc.idProduct != AIRSPY_PID)
      continue;
    if(libusb_open(list[i], &h) != 0)
      continue;
    read_serial(h, list[i], sn, sizeof(sn));
    if(strcmp(sn, serial) == 0)
      found = h;
    else
      libusb_close(h);
  }
  libusb_free_device_list(list, 1);
  return found;
}

/* ---------- JSON output (-j) ----------
   Format 1. Written to PATH.tmp and renamed over PATH, so a reader never sees
   half a file. "device" holds the counters since the Airspy started, "interval"
   the changes over the last poll (null until there is one), and "polled" the
   totals since airspy_stats started, carried across device resets. */
static void json_counters(FILE *f, const char *name, const stats_t *a, const stats_t *b)
{
  fprintf(f, "\"%s\":{\"stream_starts\":%u,\"dma_blocks\":%u,\"sent\":%u,\"skipped\":%u,"
          "\"late\":%u,\"overrun\":%u,", name,
          b->stream_starts - a->stream_starts, b->dma_blocks - a->dma_blocks,
          b->sent_blocks - a->sent_blocks, b->skipped_blocks - a->skipped_blocks,
          b->late_blocks - a->late_blocks, b->overrun_blocks - a->overrun_blocks);
  if(b->version >= 2)
    fprintf(f, "\"hot\":%u,", b->adc_hot_blocks - a->adc_hot_blocks);
  else
    fprintf(f, "\"hot\":null,");
  fprintf(f, "\"clip_hi\":%u,\"clip_lo\":%u,\"fifo\":%u,\"dma_errors\":%u,\"dscr_errors\":%u,"
          "\"m4_slow\":%u",
          b->adc_over_range - a->adc_over_range, b->adc_under_range - a->adc_under_range,
          b->adc_fifo_overflow - a->adc_fifo_overflow, b->dma_error - a->dma_error,
          b->adc_dscr_error - a->adc_dscr_error, b->m4_slow_blocks - a->m4_slow_blocks);
  if(b->has_v5)
    fprintf(f, ",\"stall_restarts\":%u", b->stream_restarts - a->stream_restarts);
  else
    fprintf(f, ",\"stall_restarts\":null");
  if(b->has_v6)
    fprintf(f, ",\"skipped_at_stop\":%u,\"stream_stops\":%u",
            b->skipped_at_stop - a->skipped_at_stop, b->stream_stops - a->stream_stops);
  else
    fprintf(f, ",\"skipped_at_stop\":null,\"stream_stops\":null");
  if(b->has_v7)
    fprintf(f, ",\"skipped_at_start\":%u", b->skipped_at_start - a->skipped_at_start);
  else
    fprintf(f, ",\"skipped_at_start\":null");
}

/* "name":{...} for RF levels, or "name":null (no meter, or nothing measured yet) */
static void json_rf(FILE *f, const char *name, const stats_t *a, const stats_t *b)
{
  rf_t rf = rf_between(a, b);

  if(!b->has_v9)
  {
    fprintf(f, "\"%s\":null,", name);
    return;
  }
  fprintf(f, "\"%s\":{\"slices\":%u,\"skipped\":%u,", name, rf.slices, rf.skipped);
  if(rf.valid)
    fprintf(f, "\"floor_dbfs\":%.2f,\"median_dbfs\":%.2f,\"top_dbfs\":%.2f,\"dc_codes\":%.2f},",
            rf.floor_dbfs, rf.median_dbfs, rf.top_dbfs, rf.dc_codes);
  else
    fprintf(f, "\"floor_dbfs\":null,\"median_dbfs\":null,\"top_dbfs\":null,\"dc_codes\":null},");
}

static void json_device(FILE *f, const device_t *d, double now)
{
  static const stats_t zero;
  const stats_t *s = &d->prev;
  totals_t t = d->carried;
  int i;

  totals_add(&t, &d->first, &d->prev);

  fprintf(f, "{\"serial\":\"");
  for(i = 0; d->serial[i]; i++)          /* serials are hex digits; escape anything else */
    if(d->serial[i] == '"' || d->serial[i] == '\\' || (unsigned char)d->serial[i] < 0x20)
      fputc('_', f);
    else
      fputc(d->serial[i], f);
  if(!d->ok)                             /* stock firmware: nothing to report but that */
  {
    fprintf(f, "\",\"online\":%s,\"custom_firmware\":false}", d->online ? "true" : "false");
    return;
  }
  fprintf(f, "\",\"online\":%s,\"custom_firmware\":true,", d->online ? "true" : "false");
  if(d->online)
    fprintf(f, "\"offline_s\":null,");
  else
    fprintf(f, "\"offline_s\":%.0f,", now - d->lost_time);
  fprintf(f, "\"stats_version\":%u,\"streaming\":%s,\"packed\":%s,", s->version,
          (s->flags & FLAG_STREAMING) ? "true" : "false", (s->flags & FLAG_PACKING) ? "true" : "false");
  if(s->has_v3)
  {
    fprintf(f, "\"rate_hz\":%u,", s->adc_rate_hz);
    if((s->adc_crs_active & 0xFF) != ADC_CRS_NONE)
      fprintf(f, "\"crs\":%u,\"crs_forced\":%s,", (unsigned)(s->adc_crs_active & 0xFF),
              (s->adc_crs_active & ADC_CRS_FORCED) ? "true" : "false");
    else
      fprintf(f, "\"crs\":null,\"crs_forced\":false,");
  }
  else
    fprintf(f, "\"rate_hz\":null,\"crs\":null,\"crs_forced\":false,");
  if(s->has_v4)
    fprintf(f, "\"uptime_s\":%u,\"watchdog\":{\"enabled\":%s,\"guard\":%s,"
            "\"last_start_was_watchdog_reset\":%s,\"resets\":%u,\"faults\":%u,"
            "\"fault_core\":%s,\"fault_pc\":\"0x%08x\",\"prev_uptime_s\":%u,"
            "\"stall_reset\":%s},",
            s->uptime_s, (s->wdt_flags & WDT_ENABLED) ? "true" : "false",
            (s->wdt_flags & WDT_GUARD) ? "true" : "false",
            (s->wdt_flags & WDT_LAST_RESET) ? "true" : "false", s->wdt_resets, s->faults,
            !s->faults ? "null" : (s->wdt_flags & WDT_FAULT_M0) ? "\"M0\"" : "\"M4\"",
            s->fault_pc, s->prev_uptime_s, (s->wdt_flags & WDT_STALL) ? "true" : "false");
  else
    fprintf(f, "\"uptime_s\":null,\"watchdog\":null,");
  if(s->has_v8)
    fprintf(f, "\"m4_block_max_us\":%.1f,", s->m4_block_max_cycles / (M4_STREAM_HZ / 1e6));
  else
    fprintf(f, "\"m4_block_max_us\":null,");
  json_rf(f, "rf", &zero, s);

  json_counters(f, "device", &zero, s);
  fprintf(f, "},");

  if(d->have_interval)
  {
    double dt = d->prev_time - d->before_time;
    uint32_t dma = s->dma_blocks - d->before.dma_blocks;

    double load = m4_load_pct(&d->before, s, dt);

    fprintf(f, "\"interval\":{\"seconds\":%.1f,\"msps\":%.3f,", dt,
            dt > 0 ? dma * samples_per_dma_block(s) / dt / 1e6 : 0.0);
    if(load >= 0)
      fprintf(f, "\"m4_load_pct\":%.1f,", load);
    else
      fprintf(f, "\"m4_load_pct\":null,");
    json_rf(f, "rf", &d->before, s);
    json_counters(f, "counts", &d->before, s);
    fprintf(f, "}},");
  }
  else
    fprintf(f, "\"interval\":null,");

  fprintf(f, "\"polled\":{\"seconds\":%.0f,\"device_resets\":%d,\"stream_starts\":%llu,"
          "\"dma_blocks\":%llu,\"sent\":%llu,\"skipped\":%llu,\"late\":%llu,\"overrun\":%llu,"
          "\"hot\":%llu,\"clip_hi\":%llu,\"clip_lo\":%llu,\"fifo\":%llu,\"dma_errors\":%llu,"
          "\"dscr_errors\":%llu,",
          d->prev_time - d->first_time, d->resets_seen, (unsigned long long)t.starts,
          (unsigned long long)t.dma, (unsigned long long)t.sent, (unsigned long long)t.skipped,
          (unsigned long long)t.late, (unsigned long long)t.overrun, (unsigned long long)t.hot,
          (unsigned long long)t.over, (unsigned long long)t.under, (unsigned long long)t.fifo,
          (unsigned long long)t.dmaerr, (unsigned long long)t.dscr);
  if(s->has_v5)
    fprintf(f, "\"stall_restarts\":%llu,", (unsigned long long)t.stalls);
  else
    fprintf(f, "\"stall_restarts\":null,");
  if(s->has_v6)
    fprintf(f, "\"skipped_at_stop\":%llu,\"stream_stops\":%llu,",
            (unsigned long long)t.at_stop, (unsigned long long)t.stops);
  else
    fprintf(f, "\"skipped_at_stop\":null,\"stream_stops\":null,");
  if(s->has_v7)
    fprintf(f, "\"skipped_at_start\":%llu}}", (unsigned long long)t.at_start);
  else
    fprintf(f, "\"skipped_at_start\":null}}");
}

static void write_json(const char *path, const device_t *devs, int n_dev, double interval)
{
  static int warned = 0;
  char tmp[1024];
  struct timespec wall;
  FILE *f;
  int i, first = 1;

  if(snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
    return;
  f = fopen(tmp, "w");
  if(!f)
  {
    if(!warned)
      fprintf(stderr, "cannot write %s: %s (no JSON file until it can)\n", tmp, strerror(errno));
    warned = 1;
    return;
  }
  clock_gettime(CLOCK_REALTIME, &wall);
  fprintf(f, "{\"format\":1,\"tool\":\"airspy_stats\",\"time\":%.1f,\"interval_s\":%.1f,"
          "\"devices\":[", (double)wall.tv_sec + wall.tv_nsec / 1e9, interval);
  for(i = 0; i < n_dev; i++)
  {
    if(!devs[i].ok && !devs[i].stock)
      continue;
    if(!first)
      fputc(',', f);
    first = 0;
    json_device(f, &devs[i], now_seconds());
  }
  fprintf(f, "]}\n");
  if(fclose(f) != 0 || rename(tmp, path) != 0)
  {
    if(!warned)
      fprintf(stderr, "cannot write %s: %s\n", path, strerror(errno));
    warned = 1;
    remove(tmp);
    return;
  }
  warned = 0;
}

static void sleep_seconds(double seconds)
{
  struct timespec ts;

  ts.tv_sec = (time_t)seconds;
  ts.tv_nsec = (long)((seconds - (double)ts.tv_sec) * 1e9);
  while(nanosleep(&ts, &ts) != 0 && errno == EINTR && !stop_requested)
  {
  }
}

/*
  Start counting on a device: first good read sets the baselines. A newer
  version than this tool knows is fine: versions only add fields at the end.
*/
static int stats_usable(const stats_t *s)
{
  return !(s->version < 1 || s->size < STATS_SIZE ||
           (s->version >= 3 && !s->has_v3) || (s->version >= 4 && !s->has_v4) ||
           (s->version >= 5 && !s->has_v5) || (s->version >= 6 && !s->has_v6) || (s->version >= 7 && !s->has_v7));
}

/*
  With -j, a device without the counters (stock firmware) is checked again on every
  poll, so flashing the custom firmware is noticed without restarting the service.
*/
static void probe_stock(device_t *d, const char *clock)
{
  stats_t s;
  int r;

  if(!d->handle)
  {
    d->handle = open_by_serial(d->serial);
    if(!d->handle)
    {
      d->online = 0;
      return;
    }
  }
  r = read_stats(d->handle, &s);
  if(r == 0 && stats_usable(&s))
  {
    d->ok = 1;
    d->stock = 0;
    d->online = 1;
    d->have_interval = 0;
    d->first = d->prev = s;
    d->first_time = d->prev_time = now_seconds();
    printf("%s %s now answers the counters request (stats version %u)\n", clock, d->serial,
           s.version);
    print_health(d, &s);
  }
  else if(r == LIBUSB_ERROR_PIPE)
  {
    d->stock = 1;
    d->online = 1;
  }
  else if(r == LIBUSB_ERROR_NO_DEVICE || r == LIBUSB_ERROR_IO)
  {
    libusb_close(d->handle);
    d->handle = NULL;
    d->online = 0;
  }
}

static void usage(const char *prog)
{
  printf("Usage: %s [-s serial] [-i seconds] [-n count] [-j file [-Q]] [-r] [-c 0..4|auto] [-T test [-q]]\n"
         "  -s serial   only this device (full serial or its last digits)\n"
         "  -i seconds  polling interval (default 5)\n"
         "  -n count    stop after this many intervals (default: until Ctrl-C)\n"
         "  -j file     also write the counters to this JSON file after every poll\n"
         "              (for fa-funnel's Airspy health card)\n"
         "  -Q          don't print a line per interval (with -j, for a service)\n"
         "  -r          print raw counters once (key=value) and exit\n"
         "  -c value    set the ADC bias current (CRS 0..4, or auto) and exit;\n"
         "              it applies when streaming next starts (needs patch 0003)\n"
         "  -T test     crash the device on purpose to test the watchdog (patch 0004):\n"
         "              m0-hang, m4-hang, m4-fault or m4-stall. The device resets.\n"
         "              While streaming, stall the stream instead (patch 0008):\n"
         "              dma-stop or adc-stop (the firmware restarts the stream), or\n"
         "              stream-dead (it can't, so the watchdog resets the device).\n"
         "  -q          with -T: don't wait for %d s of uptime first (that wait keeps\n"
         "              back-to-back tests from tripping the boot-loop guard)\n",
         prog, WDT_QUICK_S);
}

/* Set the ADC bias current on one device and report what it will use */
static int do_set_crs(device_t *d, unsigned value)
{
  stats_t s;
  char a[32], b[32];
  int r;

  r = read_stats(d->handle, &s);
  if(r != 0)
  {
    fprintf(stderr, "%s: stats request failed: %s\n", d->serial, libusb_error_name(r));
    return 1;
  }
  if(!s.has_v3)
  {
    fprintf(stderr, "%s: firmware reports stats version %u: no ADC current control "
            "(flash a build that includes patch 0003)\n", d->serial, s.version);
    return 1;
  }

  r = set_adc_crs(d->handle, value);
  if(r != 0)
  {
    fprintf(stderr, "%s: setting the ADC current failed: %s\n", d->serial, libusb_error_name(r));
    return 1;
  }
  r = read_stats(d->handle, &s);
  if(r != 0)
  {
    fprintf(stderr, "%s: stats request failed: %s\n", d->serial, libusb_error_name(r));
    return 1;
  }

  printf("%s: ADC current set to %s; applies when streaming next starts "
         "(restart the decoder or capture).\n",
         d->serial, crs_request_text(s.adc_crs_request, a, sizeof(a)));
  printf("%s: last ADC start used %s at %.3f MSPS%s.\n",
         d->serial, crs_text(&s, b, sizeof(b)), s.adc_rate_hz / 1e6,
         (s.flags & FLAG_STREAMING) ? " (streaming now)" : "");
  return 0;
}

static const char *const test_names[] = { NULL, "m0-hang", "m4-hang", "m4-fault", "m4-stall",
                                          "dma-stop", "adc-stop", "stream-dead" };
#define TEST_COUNT       7
#define TEST_DMA_STOP    5   /* first stalled-stream test */
#define TEST_STREAM_DEAD 7

/*
  Watchdog test: crash the device, wait for it to drop off USB and come back,
  then check that it says why.
*/
static int do_test(device_t *d, unsigned test, int quick)
{
  stats_t before, after;
  double t0, t_gone = 0, t_back = 0, t_silent = 0;
  uint32_t restarts = 0;   /* stall restarts seen while waiting for the reset */
  int r, ok = 1;

  r = read_stats(d->handle, &before);
  if(r != 0)
  {
    fprintf(stderr, "%s: stats request failed: %s\n", d->serial, libusb_error_name(r));
    return 1;
  }
  if(!before.has_v4)
  {
    fprintf(stderr, "%s: firmware reports stats version %u: no watchdog "
            "(flash a build that includes patch 0004)\n", d->serial, before.version);
    return 1;
  }
  if(test == TEST_STREAM_DEAD && !before.has_v5)
  {
    fprintf(stderr, "%s: firmware reports stats version %u: no stalled-stream recovery "
            "(flash a build that includes patch 0008)\n", d->serial, before.version);
    return 1;
  }
  if(test == TEST_STREAM_DEAD && !(before.flags & FLAG_STREAMING))
  {
    fprintf(stderr, "%s: not streaming. Start a capture first, for example:\n"
            "  airspy_rx -r /dev/null -t 5 -a 20000000 -p 1\n", d->serial);
    return 1;
  }
  print_health(d, &before);
  fflush(stdout);
  if(!(before.wdt_flags & WDT_ENABLED))
  {
    fprintf(stderr, "%s: the watchdog is not armed, so this would hang the device for good. "
            "Unplug and replug it first.\n", d->serial);
    return 1;
  }
  if(!quick && before.uptime_s < WDT_QUICK_S)
  {
    unsigned wait = WDT_QUICK_S - before.uptime_s + 2;

    printf("Waiting %u s until the device has been up %d s, so this reset doesn't count "
           "toward the boot-loop guard (-q skips this)...\n", wait, WDT_QUICK_S);
    fflush(stdout);
    sleep_seconds(wait);
    if(stop_requested)
      return 1;
    r = read_stats(d->handle, &before);
    if(r != 0)
    {
      fprintf(stderr, "%s: stats request failed: %s\n", d->serial, libusb_error_name(r));
      return 1;
    }
  }

  if(test == TEST_STREAM_DEAD)
    printf("Triggering %s; the firmware should restart the stream %d times in about 1 s, "
           "then the watchdog should reset the device about %d s later.\n",
           test_names[test], STALL_RESTARTS_MAX, WDT_TIMEOUT_S);
  else
    printf("Triggering %s; the watchdog should reset the device about %d s later.\n",
           test_names[test], WDT_TIMEOUT_S);
  fflush(stdout);
  t0 = now_seconds();
  r = libusb_control_transfer(d->handle,
        LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
        AIRSPY_TEST_CRASH, AIRSPY_TEST_CRASH_KEY, (uint16_t)test, NULL, 0, USB_TIMEOUT_MS);
  if(r < 0 && r != LIBUSB_ERROR_TIMEOUT && r != LIBUSB_ERROR_IO && r != LIBUSB_ERROR_NO_DEVICE)
    printf("(request returned %s; carrying on)\n", libusb_error_name(r));

  /*
    Keep polling through the handle opened before the test. While the device
    hangs, the USB core either still answers (M4 tests) or times out
    (m0-hang). Once the chip resets, this handle is dead for good, even if
    the device is back on USB within a fraction of a second, which is too
    quick to catch by watching the device list.
  */
  while(!stop_requested && now_seconds() - t0 < 20.0)
  {
    stats_t now_stats;

    r = read_stats(d->handle, &now_stats);
    if(r == 0)
    {
      if(now_stats.has_v5 && now_stats.stream_restarts - before.stream_restarts > restarts)
        restarts = now_stats.stream_restarts - before.stream_restarts;
      /* Still the same connection: only a reset if the device says so */
      if(now_stats.has_v4 && (now_stats.uptime_s < before.uptime_s ||
                              now_stats.wdt_resets != before.wdt_resets))
      {
        t_gone = now_seconds();
        break;
      }
    }
    else if(r == LIBUSB_ERROR_TIMEOUT || r == LIBUSB_ERROR_OVERFLOW)
    {
      if(t_silent == 0)
        t_silent = now_seconds();
    }
    else
    {
      t_gone = now_seconds();
      break;
    }
    sleep_seconds(0.2);
  }
  libusb_close(d->handle);
  d->handle = NULL;

  if(t_gone == 0)
  {
    printf("FAIL: the device was still answering as before %.0f s later: the watchdog did "
           "not reset it.\n", now_seconds() - t0);
    if(test == 1 || test == 2)
      printf("It is probably hung now; unplug and replug it.\n");
    return 1;
  }
  if(t_silent > 0)
    printf("Stopped answering %.1f s after the trigger.\n", t_silent - t0);
  if(test == TEST_STREAM_DEAD)
    printf("The firmware restarted the stream %u time%s before the reset.\n", restarts,
           (restarts == 1) ? "" : "s");
  printf("Reset seen %.1f s after the trigger.\n", t_gone - t0);

  while(!stop_requested && now_seconds() - t_gone < 20.0)
  {
    d->handle = open_by_serial(d->serial);
    if(d->handle && read_stats(d->handle, &after) == 0)
    {
      t_back = now_seconds();
      break;
    }
    if(d->handle)
    {
      libusb_close(d->handle);
      d->handle = NULL;
    }
    sleep_seconds(0.25);
  }
  if(t_back == 0)
  {
    printf("FAIL: the device did not come back within 20 s. Unplug and replug it.\n");
    return 1;
  }
  printf("Back on USB %.1f s later.\n", t_back - t_gone);
  print_health(d, &after);

  if(!after.has_v4 || !(after.wdt_flags & WDT_LAST_RESET))
  {
    printf("FAIL: the device came back but does not report a watchdog reset.\n");
    ok = 0;
  }
  else if(after.wdt_resets != before.wdt_resets + 1)
  {
    printf("NOTE: watchdog reset count went from %u to %u (expected +1): the reset history "
           "did not survive in RAM, but the reset cause did.\n", before.wdt_resets, after.wdt_resets);
  }
  if(test == 3 && ok)
  {
    if(after.faults != before.faults + 1 || !(after.wdt_flags & WDT_FAULT_M4))
    {
      printf("FAIL: no M4 fault recorded.\n");
      ok = 0;
    }
  }
  if(test == TEST_STREAM_DEAD && ok)
  {
    if(!(after.wdt_flags & WDT_STALL))
    {
      printf("FAIL: the reset was not recorded as one for a stalled stream.\n");
      ok = 0;
    }
    else if(restarts < STALL_RESTARTS_MAX)
    {
      printf("FAIL: the watchdog reset came after %u stream restart%s (expected at least %d).\n",
             restarts, (restarts == 1) ? "" : "s", STALL_RESTARTS_MAX);
      ok = 0;
    }
  }
  if(ok)
    printf("PASS: %s was caught by the watchdog%s.\n", test_names[test],
           (test == 3) ? " and the fault was recorded" :
           (test == TEST_STREAM_DEAD) ? " after the restarts failed, and the reason was recorded" : "");
  if(test == TEST_STREAM_DEAD)
    printf("The capture lost the device with the reset: stop it (Ctrl-C) before the next test.\n");
  return ok ? 0 : 1;
}

/*
  Stalled-stream test (patch 0008): stop the DMA or the ADC while streaming,
  then check that the firmware restarts both in place, without a reset, and
  that the stream carries on.
*/
static int do_stream_test(device_t *d, unsigned test)
{
  stats_t before, s, at_restart, after;
  double t0, t1, t_restart = 0, t_flow = 0;
  int r, ok = 1;

  r = read_stats(d->handle, &before);
  if(r != 0)
  {
    fprintf(stderr, "%s: stats request failed: %s\n", d->serial, libusb_error_name(r));
    return 1;
  }
  if(!before.has_v5)
  {
    fprintf(stderr, "%s: firmware reports stats version %u: no stalled-stream recovery "
            "(flash a build that includes patch 0008)\n", d->serial, before.version);
    return 1;
  }
  if(!(before.flags & FLAG_STREAMING))
  {
    fprintf(stderr, "%s: not streaming. Start a capture first, for example:\n"
            "  airspy_rx -r /dev/null -t 5 -a 20000000 -p 1\n", d->serial);
    return 1;
  }
  sleep_seconds(0.3);
  r = read_stats(d->handle, &s);
  if(r != 0)
  {
    fprintf(stderr, "%s: stats request failed: %s\n", d->serial, libusb_error_name(r));
    return 1;
  }
  if(s.dma_blocks == before.dma_blocks)
  {
    fprintf(stderr, "%s: streaming, but no DMA blocks in 0.3 s: already stalled?\n", d->serial);
    return 1;
  }
  before = s;
  print_health(d, &before);
  printf("Triggering %s; the firmware should restart the stream within about 0.25 s, "
         "without a reset.\n", test_names[test]);
  fflush(stdout);

  t0 = now_seconds();
  r = libusb_control_transfer(d->handle,
        LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
        AIRSPY_TEST_CRASH, AIRSPY_TEST_CRASH_KEY, (uint16_t)test, NULL, 0, USB_TIMEOUT_MS);
  if(r < 0)
  {
    fprintf(stderr, "%s: test request failed: %s\n", d->serial, libusb_error_name(r));
    return 1;
  }

  /* Poll quickly: when does the restart show, and do blocks flow again after it? */
  memset(&at_restart, 0, sizeof(at_restart));
  while(!stop_requested && now_seconds() - t0 < 5.0)
  {
    r = read_stats(d->handle, &s);
    if(r != 0)
    {
      printf("FAIL: the device stopped answering (%s): it reset instead of restarting "
             "the stream.\n", libusb_error_name(r));
      return 1;
    }
    if(s.uptime_s < before.uptime_s || s.wdt_resets != before.wdt_resets)
    {
      printf("FAIL: the device reset instead of restarting the stream.\n");
      return 1;
    }
    if(!(s.flags & FLAG_STREAMING))
    {
      printf("FAIL: streaming stopped during the test (did the capture end?).\n");
      return 1;
    }
    if(!t_restart && s.stream_restarts != before.stream_restarts)
    {
      t_restart = now_seconds();
      at_restart = s;
    }
    else if(t_restart && s.dma_blocks != at_restart.dma_blocks)
    {
      t_flow = now_seconds();
      break;
    }
    sleep_seconds(0.005);
  }
  if(!t_restart)
  {
    printf("FAIL: no stream restart within 5 s.\n");
    return 1;
  }
  if(!t_flow)
  {
    printf("FAIL: the stream restarted %.2f s after the trigger, but no blocks came after it.\n",
           t_restart - t0);
    return 1;
  }
  printf("Stream restarted %.2f s after the trigger (expected 0.12 to 0.25 s); "
         "blocks flowing again %.3f s later.\n", t_restart - t0, t_flow - t_restart);

  /* One more second: still flowing at the full rate, without errors? */
  sleep_seconds(1.0);
  t1 = now_seconds();
  r = read_stats(d->handle, &after);
  if(r != 0)
  {
    printf("FAIL: the device stopped answering after the restart (%s).\n", libusb_error_name(r));
    return 1;
  }
  printf("After it: %.2f MSPS, sent %u, skipped %u, fifo %u, dma errors %u, dscr-err %u, "
         "restarts %u (from the trigger on)\n",
         (after.dma_blocks - at_restart.dma_blocks) * samples_per_dma_block(&after) /
           (t1 - t_restart) / 1e6,
         after.sent_blocks - before.sent_blocks, after.skipped_blocks - before.skipped_blocks,
         after.adc_fifo_overflow - before.adc_fifo_overflow, after.dma_error - before.dma_error,
         after.adc_dscr_error - before.adc_dscr_error,
         after.stream_restarts - before.stream_restarts);
  print_health(d, &after);

  if(after.stream_restarts - before.stream_restarts != 1)
  {
    printf("FAIL: expected exactly 1 restart.\n");
    ok = 0;
  }
  if(after.sent_blocks == at_restart.sent_blocks)
  {
    printf("FAIL: the USB core sent nothing after the restart (is the capture still reading?).\n");
    ok = 0;
  }
  if(after.uptime_s < before.uptime_s || after.wdt_resets != before.wdt_resets)
  {
    printf("FAIL: the device reset.\n");
    ok = 0;
  }
  if(ok)
    printf("PASS: %s stalled the stream, and the firmware restarted it without a reset.\n",
           test_names[test]);
  return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
  const char *filter = "";
  double interval = 5.0;
  long count = 0, done = 0;
  int raw = 0, opt, i, r, n_dev = 0, n_ok;
  int set_crs = 0, quick = 0, quiet = 0;
  const char *json_path = NULL;
  unsigned crs_value = ADC_CRS_AUTO, test = 0;
  libusb_device **list = NULL;
  ssize_t n_list;
  device_t devs[MAX_DEVICES];

  while((opt = getopt(argc, argv, "s:i:n:rc:T:qhj:Q")) != -1)
  {
    switch(opt)
    {
      case 's': filter = optarg; break;
      case 'i': interval = atof(optarg); break;
      case 'n': count = atol(optarg); break;
      case 'r': raw = 1; break;
      case 'q': quick = 1; break;
      case 'j': json_path = optarg; break;
      case 'Q': quiet = 1; break;
      case 'c':
        set_crs = 1;
        if(strcmp(optarg, "auto") == 0)
          crs_value = ADC_CRS_AUTO;
        else if(optarg[0] >= '0' && optarg[0] <= '0' + ADC_CRS_MAX && optarg[1] == 0)
          crs_value = (unsigned)(optarg[0] - '0');
        else
        {
          fprintf(stderr, "-c takes 0, 1, 2, 3, 4 or auto\n");
          return 1;
        }
        break;
      case 'T':
        for(test = 1; test <= TEST_COUNT; test++)
          if(strcmp(optarg, test_names[test]) == 0)
            break;
        if(test > TEST_COUNT)
        {
          fprintf(stderr, "-T takes m0-hang, m4-hang, m4-fault, m4-stall, dma-stop, adc-stop "
                  "or stream-dead\n");
          return 1;
        }
        break;
      default: usage(argv[0]); return (opt == 'h') ? 0 : 1;
    }
  }
  if(interval < 0.2)
    interval = 0.2;

  r = libusb_init(&usb_ctx);
  if(r != 0)
  {
    fprintf(stderr, "libusb_init failed: %s\n", libusb_error_name(r));
    return 1;
  }

  n_list = libusb_get_device_list(usb_ctx, &list);
  if(n_list < 0)
  {
    fprintf(stderr, "Cannot list USB devices: %s\n", libusb_error_name((int)n_list));
    libusb_exit(usb_ctx);
    return 1;
  }

  memset(devs, 0, sizeof(devs));
  for(i = 0; i < n_list && n_dev < MAX_DEVICES; i++)
  {
    struct libusb_device_descriptor desc;
    libusb_device_handle *h;

    if(libusb_get_device_descriptor(list[i], &desc) != 0)
      continue;
    if(desc.idVendor != AIRSPY_VID || desc.idProduct != AIRSPY_PID)
      continue;

    /* Opening does not claim the interface: a running decoder is not disturbed */
    r = libusb_open(list[i], &h);
    if(r != 0)
    {
      fprintf(stderr, "Found an Airspy but cannot open it: %s%s\n", libusb_error_name(r),
              (r == LIBUSB_ERROR_ACCESS) ? " (try sudo, or install the Airspy udev rules)" : "");
      continue;
    }

    read_serial(h, list[i], devs[n_dev].serial, sizeof(devs[n_dev].serial));
    if(!serial_matches(devs[n_dev].serial, filter))
    {
      libusb_close(h);
      continue;
    }
    devs[n_dev].handle = h;
    n_dev++;
  }
  libusb_free_device_list(list, 1);

  if(n_dev == 0)
  {
    fprintf(stderr, "No Airspy found%s%s\n", filter[0] ? " matching " : "", filter);
    libusb_exit(usb_ctx);
    return 1;
  }

  if(set_crs || test)
  {
    int rc = 1;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    if(n_dev > 1)
      fprintf(stderr, "%d Airspys found: pick one with -s first\n", n_dev);
    else if(set_crs)
      rc = do_set_crs(&devs[0], crs_value);
    else if(test >= TEST_DMA_STOP && test != TEST_STREAM_DEAD)
      rc = do_stream_test(&devs[0], test);
    else
      rc = do_test(&devs[0], test, quick);
    for(i = 0; i < n_dev; i++)
      if(devs[i].handle)
        libusb_close(devs[i].handle);
    libusb_exit(usb_ctx);
    return rc;
  }

  /* First read: check firmware support and set baselines */
  n_ok = 0;
  for(i = 0; i < n_dev; i++)
  {
    stats_t s;

    devs[i].online = 1;
    r = read_stats(devs[i].handle, &s);
    if(r == LIBUSB_ERROR_PIPE)
    {
      fprintf(stderr, "%s: firmware has no stats request (stock firmware?)%s\n", devs[i].serial,
              (json_path && !raw) ? "; checking again on every poll" : "");
      devs[i].stock = 1;
      continue;
    }
    if(r != 0)
    {
      fprintf(stderr, "%s: stats request failed: %s\n", devs[i].serial, libusb_error_name(r));
      continue;
    }
    if(!stats_usable(&s))
    {
      fprintf(stderr, "%s: unexpected stats reply (version %u, size %u)\n", devs[i].serial,
              s.version, s.size);
      continue;
    }
    if(s.version > AIRSPY_STATS_VERSION)
      fprintf(stderr, "%s: firmware stats version %u is newer than this airspy_stats (%d): "
              "showing the counters it knows\n", devs[i].serial, s.version, AIRSPY_STATS_VERSION);

    if(raw)
    {
      print_raw(&devs[i], &s);
      n_ok++;
      continue;
    }

    if(s.version < 2)
      fprintf(stderr, "%s: firmware reports stats version %u: no 'hot' counter "
              "(flash a build that includes patch 0002)\n", devs[i].serial, s.version);
    if(s.has_v3)
    {
      char a[32], b[32];

      printf("%s: ADC %.3f MSPS, current setting %s, last start used %s\n",
             devs[i].serial, s.adc_rate_hz / 1e6,
             crs_request_text(s.adc_crs_request, a, sizeof(a)), crs_text(&s, b, sizeof(b)));
    }
    print_health(&devs[i], &s);

    devs[i].ok = 1;
    devs[i].online = 1;
    devs[i].first = devs[i].prev = s;
    devs[i].first_time = devs[i].prev_time = now_seconds();
    n_ok++;
  }

  /* With -j, keep running for devices with stock firmware: they may be flashed later */
  if(raw || (n_ok == 0 && !(json_path && n_dev > 0)))
  {
    for(i = 0; i < n_dev; i++)
      libusb_close(devs[i].handle);
    libusb_exit(usb_ctx);
    return (n_ok > 0) ? 0 : 1;
  }

  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  if(!quiet)
    print_header();
  if(json_path)
    write_json(json_path, devs, n_dev, interval);

  while(!stop_requested && (count == 0 || done < count))
  {
    done++;
    sleep_seconds(interval);
    if(stop_requested)
      break;

    for(i = 0; i < n_dev; i++)
    {
      stats_t s;
      double t;
      char clock[16];
      time_t wall = time(NULL);

      strftime(clock, sizeof(clock), "%H:%M:%S", localtime(&wall));
      if(!devs[i].ok)
      {
        if(json_path && devs[i].stock)
          probe_stock(&devs[i], clock);
        continue;
      }

      /* Gone (reset or unplugged): look for it again by serial */
      if(!devs[i].handle)
      {
        devs[i].handle = open_by_serial(devs[i].serial);
        if(!devs[i].handle)
          continue;
        r = read_stats(devs[i].handle, &s);
        if(r == LIBUSB_ERROR_PIPE && json_path)
        {
          /* Back, but without the counters: flashed with stock firmware. Bank the totals. */
          printf("%s %s back on USB without the counters request (stock firmware?)\n", clock,
                 devs[i].serial);
          totals_add(&devs[i].carried, &devs[i].first, &devs[i].prev);
          devs[i].first = devs[i].prev;
          devs[i].ok = 0;
          devs[i].stock = 1;
          devs[i].online = 1;
          devs[i].have_interval = 0;
          continue;
        }
        if(r != 0)
        {
          libusb_close(devs[i].handle);
          devs[i].handle = NULL;
          continue;
        }
        t = now_seconds();
        devs[i].online = 1;
        devs[i].have_interval = 0;     /* the gap is not an interval */
        /* Did it reset? Then uptime (version 4) or the counters start over */
        if(s.has_v4 ? (s.uptime_s < devs[i].prev.uptime_s)
                    : (s.stream_starts < devs[i].prev.stream_starts ||
                       s.dma_blocks < devs[i].prev.dma_blocks))
        {
          devs[i].resets_seen++;
          printf("%s %s back on USB after %.0f s: it reset\n", clock, devs[i].serial,
                 t - devs[i].lost_time);
          print_health(&devs[i], &s);
          /* Counters restarted from zero: bank the old ones, new baseline */
          totals_add(&devs[i].carried, &devs[i].first, &devs[i].prev);
          devs[i].first = s;
        }
        else
          printf("%s %s back on USB after %.0f s, without a reset\n", clock, devs[i].serial,
                 t - devs[i].lost_time);
        devs[i].prev = s;
        devs[i].prev_time = t;
        continue;
      }

      r = read_stats(devs[i].handle, &s);
      t = now_seconds();
      if(r != 0)
      {
        if(r == LIBUSB_ERROR_NO_DEVICE || r == LIBUSB_ERROR_IO || r == LIBUSB_ERROR_PIPE)
        {
          printf("%s %s dropped off USB (%s); waiting for it to come back\n", clock,
                 devs[i].serial, libusb_error_name(r));
          libusb_close(devs[i].handle);
          devs[i].handle = NULL;
          devs[i].lost_time = t;
          devs[i].online = 0;
        }
        else
          fprintf(stderr, "%s: stats request failed: %s\n", devs[i].serial, libusb_error_name(r));
        continue;
      }

      if(!quiet)
        print_interval(&devs[i], &s, t);
      devs[i].before = devs[i].prev;
      devs[i].before_time = devs[i].prev_time;
      devs[i].have_interval = 1;
      devs[i].prev = s;
      devs[i].prev_time = t;
    }
    if(json_path)
      write_json(json_path, devs, n_dev, interval);
    fflush(stdout);
  }

  printf("\n");
  for(i = 0; i < n_dev; i++)
  {
    if(devs[i].first_time > 0)
      print_totals(&devs[i]);
    if(devs[i].handle)
      libusb_close(devs[i].handle);
  }
  libusb_exit(usb_ctx);
  return 0;
}
