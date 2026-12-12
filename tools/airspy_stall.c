/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * airspy_stall - stream from an Airspy and make the host pause on purpose,
 * to measure how much of a USB stall the firmware rides out.
 *
 * It streams with libusb directly (not libairspy), so it can stop asking
 * the device for data: during a pause every transfer is held back, the
 * host stops polling the endpoint, and the samples pile up in the
 * Airspy's own ring. For each pause length it then reads the firmware's
 * counters (AIRSPY_GET_STATS, patches 0001+) and reports blocks lost
 * (skipped) and blocks sent while being overwritten (late / overrun).
 *
 * Needs firmware with the stats request. Nothing else may use the Airspy.
 *
 * Build:  cc -O2 -Wall -o airspy_stall airspy_stall.c $(pkg-config --cflags --libs libusb-1.0)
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

#define AIRSPY_VID            0x1d50
#define AIRSPY_PID            0x60a1
#define AIRSPY_RECEIVER_MODE  1
#define AIRSPY_SET_SAMPLERATE 12
#define AIRSPY_SET_PACKING    26
#define AIRSPY_GET_STATS      28
#define BULK_EP               (LIBUSB_ENDPOINT_IN | 1)
#define NUM_XFERS             4
#define CTRL_TIMEOUT_MS       1000
#define MAX_PAUSES            16

typedef struct
{
  uint16_t version;
  uint32_t dma_blocks, published, sent, skipped, late, overrun, fifo;
  uint32_t m4_slow;   /* version 4, patch 0005 and later; 0 otherwise */
} stats_t;

static volatile sig_atomic_t stop_requested = 0;
static libusb_device_handle *dev = NULL;
static struct libusb_transfer *xfers[NUM_XFERS];
static int inflight = 0;      /* transfers submitted and not yet completed */
static int holding = 0;       /* pause: don't resubmit completed transfers */
static struct libusb_transfer *held[NUM_XFERS];
static int n_held = 0;
static uint64_t bytes_in = 0;
static int xfer_errors = 0;

static void on_signal(int sig)
{
  (void)sig;
  stop_requested = 1;
}

static double now_s(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static uint32_t rd32(const unsigned char *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int read_stats(stats_t *s)
{
  unsigned char b[104];
  int r;

  memset(b, 0, sizeof(b));
  r = libusb_control_transfer(dev,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
            AIRSPY_GET_STATS, 0, 0, b, sizeof(b), CTRL_TIMEOUT_MS);
  if(r < 64)
    return (r < 0) ? r : LIBUSB_ERROR_OVERFLOW;
  s->m4_slow = (r >= 104 && b[0] >= 4) ? rd32(b + 100) : 0;
  s->version = (uint16_t)(b[0] | (b[1] << 8));
  s->dma_blocks = rd32(b + 16);
  s->published = rd32(b + 20);
  s->sent = rd32(b + 24);
  s->skipped = rd32(b + 28);
  s->late = rd32(b + 32);
  s->overrun = rd32(b + 36);
  s->fifo = rd32(b + 48);
  return 0;
}

static int vendor_in(uint8_t request, uint16_t value, uint16_t index)
{
  unsigned char b[1];
  int r = libusb_control_transfer(dev,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
            request, value, index, b, 1, CTRL_TIMEOUT_MS);
  return (r < 0) ? r : 0;
}

static int vendor_out(uint8_t request, uint16_t value, uint16_t index)
{
  int r = libusb_control_transfer(dev,
            LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
            request, value, index, NULL, 0, CTRL_TIMEOUT_MS);
  return (r < 0) ? r : 0;
}

static void LIBUSB_CALL on_transfer(struct libusb_transfer *t)
{
  inflight--;
  if(t->status == LIBUSB_TRANSFER_COMPLETED)
    bytes_in += (uint64_t)t->actual_length;
  else if(t->status != LIBUSB_TRANSFER_CANCELLED)
    xfer_errors++;

  if(stop_requested || t->status == LIBUSB_TRANSFER_CANCELLED || t->status == LIBUSB_TRANSFER_NO_DEVICE)
    return;
  if(holding)
  {
    held[n_held++] = t;
    return;
  }
  if(libusb_submit_transfer(t) == 0)
    inflight++;
  else
    xfer_errors++;
}

static void pump(double seconds)
{
  double end = now_s() + seconds;
  while(!stop_requested && now_s() < end)
  {
    struct timeval tv = { 0, 1000 };
    libusb_handle_events_timeout_completed(NULL, &tv, NULL);
  }
}

/*
  One pause: hold back every transfer as it completes. When none is left
  in flight the host has stopped polling the endpoint: wait pause_ms from
  there (busy-waiting, for precision), then resubmit them all.
*/
static int do_pause(double pause_ms)
{
  double t0;
  int i;

  holding = 1;
  while(!stop_requested && inflight > 0)
  {
    struct timeval tv = { 0, 1000 };
    libusb_handle_events_timeout_completed(NULL, &tv, NULL);
  }
  t0 = now_s();
  while(!stop_requested && (now_s() - t0) * 1000.0 < pause_ms)
  {
  }
  holding = 0;
  for(i = 0; i < n_held; i++)
  {
    if(libusb_submit_transfer(held[i]) == 0)
      inflight++;
    else
      xfer_errors++;
  }
  n_held = 0;
  return 0;
}

static void usage(const char *prog)
{
  printf("Usage: %s [-a rate_hz] [-p 0|1] [-k pauses] [-g gap_ms] [-l \"0 0.3 0.6 1 1.5 2 2.5 3\"]\n"
         "  -a  ADC sample rate in Hz (default 20000000)\n"
         "  -p  packing 0 or 1 (default 0)\n"
         "  -k  pauses per length (default 50)\n"
         "  -g  normal streaming between pauses, ms (default 60)\n"
         "  -l  pause lengths in ms (default \"0 0.3 0.6 1 1.5 2 2.5 3\")\n", prog);
}

int main(int argc, char **argv)
{
  uint32_t rate = 20000000;
  int packing = 0, pauses = 50, opt, r, i, n_len = 0;
  double gap_ms = 60.0, lens[MAX_PAUSES];
  const char *len_list = "0 0.3 0.6 1 1.5 2 2.5 3";
  int xfer_size;
  uint32_t total_fifo = 0;
  stats_t s0, a, b;
  char *p, *endp, buf[256];

  while((opt = getopt(argc, argv, "a:p:k:g:l:h")) != -1)
  {
    switch(opt)
    {
      case 'a': rate = (uint32_t)strtoul(optarg, NULL, 10); break;
      case 'p': packing = atoi(optarg) ? 1 : 0; break;
      case 'k': pauses = atoi(optarg); break;
      case 'g': gap_ms = atof(optarg); break;
      case 'l': len_list = optarg; break;
      default: usage(argv[0]); return (opt == 'h') ? 0 : 1;
    }
  }
  snprintf(buf, sizeof(buf), "%s", len_list);
  for(p = buf; n_len < MAX_PAUSES; p = endp)
  {
    double v = strtod(p, &endp);
    if(endp == p)
      break;
    lens[n_len++] = v;
  }
  if(n_len == 0 || pauses < 1 || rate < 1000000)
  {
    usage(argv[0]);
    return 1;
  }

  /* Several device blocks per transfer: 16 KiB unpacked, 6 KiB packed */
  xfer_size = packing ? 6144 * 8 : 16384 * 4;

  if(libusb_init(NULL) != 0)
  {
    fprintf(stderr, "libusb_init failed\n");
    return 1;
  }
  dev = libusb_open_device_with_vid_pid(NULL, AIRSPY_VID, AIRSPY_PID);
  if(!dev)
  {
    fprintf(stderr, "No Airspy found (or no permission: try sudo)\n");
    return 1;
  }
  libusb_set_configuration(dev, 1);
  r = libusb_claim_interface(dev, 0);
  if(r != 0)
  {
    fprintf(stderr, "Cannot claim the Airspy: %s (is another program using it?)\n", libusb_error_name(r));
    return 1;
  }
  if(read_stats(&s0) != 0)
  {
    fprintf(stderr, "Firmware has no stats request: flash a build with patch 0001 or later\n");
    return 1;
  }

  vendor_out(AIRSPY_RECEIVER_MODE, 0, 0);
  if(vendor_in(AIRSPY_SET_SAMPLERATE, 0, (uint16_t)(rate / 1000)) != 0)
  {
    fprintf(stderr, "Sample rate %u not supported by the firmware\n", rate);
    return 1;
  }
  if(vendor_in(AIRSPY_SET_PACKING, 0, (uint16_t)packing) != 0)
  {
    fprintf(stderr, "Setting packing failed\n");
    return 1;
  }
  libusb_clear_halt(dev, BULK_EP);

  for(i = 0; i < NUM_XFERS; i++)
  {
    xfers[i] = libusb_alloc_transfer(0);
    libusb_fill_bulk_transfer(xfers[i], dev, BULK_EP, malloc((size_t)xfer_size), xfer_size,
                              on_transfer, NULL, 0);
  }
  vendor_out(AIRSPY_RECEIVER_MODE, 1, 0);
  for(i = 0; i < NUM_XFERS; i++)
  {
    if(libusb_submit_transfer(xfers[i]) == 0)
      inflight++;
  }

  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);

  printf("Streaming %.3f MSPS %s, %d pauses per length, %.0f ms apart.\n",
         rate / 1e6, packing ? "packed" : "16-bit", pauses, gap_ms);
  printf("lost = blocks the Airspy never sent; corrupt = blocks sent while being overwritten;\n"
         "ADC ovf = DMA blocks where the ADC's FIFO overflowed (samples dropped before USB:\n"
         "should be 0 at every pause length); M4 slow = blocks the main core was still\n"
         "reading when the DMA moved on; M4 behind = ADC blocks the main core never\n"
         "handed to USB (patch 0005 firmware; both should be 0, M4 behind can read +-1).\n\n");
  printf("  pause ms | blocks made | lost  | corrupt (late) | of which overwritten | ADC ovf | M4 slow | M4 behind | rate MSPS\n");

  pump(1.0); /* settle */

  for(i = 0; i < n_len && !stop_requested; i++)
  {
    double t_start, t_end;
    uint64_t bytes0;
    int k;

    if(read_stats(&a) != 0)
      break;
    t_start = now_s();
    bytes0 = bytes_in;
    for(k = 0; k < pauses && !stop_requested; k++)
    {
      pump(gap_ms / 1000.0);
      if(lens[i] > 0)
        do_pause(lens[i]);
    }
    pump(0.2); /* let any backlog drain */
    t_end = now_s();
    if(read_stats(&b) != 0)
      break;
    (void)bytes0;

    printf("  %8.2f | %11u | %5u | %14u | %20u | %7u | %7u | %9d | %8.3f\n", lens[i],
           b.published - a.published, b.skipped - a.skipped, b.late - a.late,
           b.overrun - a.overrun, b.fifo - a.fifo, b.m4_slow - a.m4_slow,
           (int)(int32_t)((b.dma_blocks - a.dma_blocks) - (b.published - a.published)),
           (b.dma_blocks - a.dma_blocks) * (packing ? 4096.0 : 8192.0) / (t_end - t_start) / 1e6);
    total_fifo += b.fifo - a.fifo;
    fflush(stdout);
  }

  stop_requested = 1;
  vendor_out(AIRSPY_RECEIVER_MODE, 0, 0);
  for(i = 0; i < NUM_XFERS; i++)
    libusb_cancel_transfer(xfers[i]);
  pump(0.0);
  {
    double end = now_s() + 0.5;
    while(inflight > 0 && now_s() < end)
    {
      struct timeval tv = { 0, 10000 };
      libusb_handle_events_timeout_completed(NULL, &tv, NULL);
    }
  }
  if(total_fifo)
    printf("\nWARNING: the ADC's FIFO overflowed in %u DMA blocks: samples were dropped inside\n"
           "the Airspy before USB. This firmware build has a problem.\n", total_fifo);
  if(xfer_errors)
    printf("\n(%d USB transfer errors on the host side; one is normal, from stopping)\n", xfer_errors);
  libusb_release_interface(dev, 0);
  libusb_close(dev);
  libusb_exit(NULL);
  return 0;
}
