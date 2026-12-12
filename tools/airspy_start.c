/*
 * airspy_start: time stream starts on an Airspy R2 with the custom firmware.
 *
 * Starts and stops streaming over and over without reading any samples,
 * and for each start reports:
 *   - how long the start request took (the USB core handles it in its
 *     interrupt: it starts the main core's ADC, then sets up the tuner,
 *     including an IF-filter calibration of up to five tries);
 *   - how many blocks the main core made in that time. Nothing is sent
 *     until the start request is done. Before patch 0010 the send ring
 *     kept only the newest 14 of them packed (6 unpacked), so a reading
 *     host lost anything beyond that at the start; from 0010 none of them
 *     is sent, and the firmware counts them in skipped_at_start (shown as
 *     "dev" when the firmware has it);
 *   - the hot, clip and descriptor flags seen by the end of the request
 *     (while the tuner was being set up), and over the rest of the first
 *     0.1 s.
 *
 * Needs a build with the counters request (patch 0001; uptime from 0004).
 * Nothing else may be using the Airspy: stop your decoder first.
 *
 * Build: cc -O2 -Wall -o airspy_start airspy_start.c $(pkg-config --cflags --libs libusb-1.0)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 */

#include <errno.h>
#include <getopt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <libusb.h>

#define AIRSPY_VID            0x1d50
#define AIRSPY_PID            0x60a1
#define AIRSPY_RECEIVER_MODE  1
#define AIRSPY_SET_SAMPLERATE 12
#define AIRSPY_SET_FREQ       13
#define AIRSPY_SET_PACKING    26
#define AIRSPY_GET_STATS      28
#define USB_TIMEOUT_MS        2000
#define FLAG_STREAMING        (1u << 0)
#define FLAG_PACKING          (1u << 1)

typedef struct
{
  unsigned version, flags, starts, published, over, under, dscr, hot, uptime, at_start;
  int has_uptime, has_at_start;
} snap_t;

static double now_seconds(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void sleep_seconds(double s)
{
  struct timespec ts;

  if(s <= 0)
    return;
  ts.tv_sec = (time_t)s;
  ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
  while(nanosleep(&ts, &ts) != 0 && errno == EINTR)
  {
  }
}

static unsigned rd32(const unsigned char *p)
{
  return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static int read_snap(libusb_device_handle *h, snap_t *s)
{
  unsigned char b[136];
  int r;

  memset(b, 0, sizeof(b));
  r = libusb_control_transfer(h, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR |
                              LIBUSB_RECIPIENT_DEVICE, AIRSPY_GET_STATS, 0, 0, b, sizeof(b),
                              USB_TIMEOUT_MS);
  if(r < 64)
    return r < 0 ? r : LIBUSB_ERROR_OVERFLOW;
  memset(s, 0, sizeof(*s));
  s->version = b[0] | (b[1] << 8);
  s->flags = rd32(b + 4);
  s->starts = rd32(b + 12);
  s->published = rd32(b + 20);
  s->over = rd32(b + 40);
  s->under = rd32(b + 44);
  s->dscr = rd32(b + 52);
  s->hot = rd32(b + 60);
  if(s->version >= 4 && r >= 80)
  {
    s->uptime = rd32(b + 76);
    s->has_uptime = 1;
  }
  if(s->version >= 7 && r >= 136)
  {
    s->at_start = rd32(b + 132);
    s->has_at_start = 1;
  }
  return 0;
}

static int vendor_out(libusb_device_handle *h, uint8_t req, uint16_t value, uint16_t index,
                      unsigned char *data, uint16_t len)
{
  int r = libusb_control_transfer(h, LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR |
                                  LIBUSB_RECIPIENT_DEVICE, req, value, index, data, len,
                                  USB_TIMEOUT_MS);
  return r < 0 ? r : 0;
}

static int vendor_in1(libusb_device_handle *h, uint8_t req, uint16_t index)
{
  unsigned char b[1];
  int r = libusb_control_transfer(h, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR |
                                  LIBUSB_RECIPIENT_DEVICE, req, 0, index, b, 1, USB_TIMEOUT_MS);
  return r < 0 ? r : 0;
}

/* Open the Airspy whose serial ends with filter ("" = the only one) */
static libusb_device_handle *open_airspy(libusb_context *ctx, const char *filter, char *sn_out)
{
  libusb_device **list = NULL;
  libusb_device_handle *found = NULL;
  ssize_t n, i;
  int count = 0;

  n = libusb_get_device_list(ctx, &list);
  for(i = 0; i < n; i++)
  {
    struct libusb_device_descriptor d;
    libusb_device_handle *h;
    unsigned char str[64];
    const char *sn;
    size_t ls, lf = strlen(filter);
    int r;

    if(libusb_get_device_descriptor(list[i], &d) != 0 || d.idVendor != AIRSPY_VID ||
       d.idProduct != AIRSPY_PID)
      continue;
    if(libusb_open(list[i], &h) != 0)
      continue;
    r = libusb_get_string_descriptor_ascii(h, d.iSerialNumber, str, sizeof(str) - 1);
    str[r > 0 ? r : 0] = 0;
    sn = (strncmp((char *)str, "AIRSPY SN:", 10) == 0) ? (char *)str + 10 : (char *)str;
    ls = strlen(sn);
    if(lf <= ls && strcasecmp(sn + ls - lf, filter) == 0)
    {
      count++;
      if(!found)
      {
        found = h;
        snprintf(sn_out, 64, "%s", sn);
        continue;
      }
    }
    libusb_close(h);
  }
  libusb_free_device_list(list, 1);
  if(count > 1)
  {
    fprintf(stderr, "%d Airspys found: pick one with -s\n", count);
    libusb_close(found);
    return NULL;
  }
  return found;
}

static int cmp_double(const void *a, const void *b)
{
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

static void usage(const char *prog)
{
  printf("Usage: %s [-s serial] [-n starts] [-w seconds] [-a rate] [-p 0|1] [-f MHz]\n"
         "  -s serial   only this device (its last digits are enough)\n"
         "  -n starts   how many starts (default 5)\n"
         "  -w seconds  pause between a stop and the next start (default 1)\n"
         "  -a rate     sample rate in Hz (default 20000000)\n"
         "  -p 0|1      packing (default 1, as airspy_adsb uses)\n"
         "  -f MHz      tuner frequency (default 1090)\n"
         "Stop your decoder first: this tool starts and stops the stream itself.\n", prog);
}

int main(int argc, char **argv)
{
  const char *filter = "";
  int n = 5, pack = 1, opt, i, r, rc = 0;
  double wait = 1.0, mhz = 1090.0, rate = 20e6;
  double *ms;
  unsigned *made;
  int flags_setup = 0, flags_after = 0, over14 = 0;
  char sn[64] = "";
  libusb_context *ctx = NULL;
  libusb_device_handle *h;
  snap_t b, s1, s2;
  unsigned char fb[4];
  uint32_t fhz;

  while((opt = getopt(argc, argv, "s:n:w:a:p:f:h")) != -1)
  {
    switch(opt)
    {
      case 's': filter = optarg; break;
      case 'n': n = atoi(optarg); break;
      case 'w': wait = atof(optarg); break;
      case 'a': rate = atof(optarg); break;
      case 'p': pack = atoi(optarg) ? 1 : 0; break;
      case 'f': mhz = atof(optarg); break;
      default: usage(argv[0]); return opt == 'h' ? 0 : 1;
    }
  }
  if(n < 1 || n > 1000)
    n = 5;
  ms = calloc((size_t)n, sizeof(double));
  made = calloc((size_t)n, sizeof(unsigned));
  if(!ms || !made)
    return 1;

  if(libusb_init(&ctx) != 0)
  {
    fprintf(stderr, "libusb_init failed\n");
    return 1;
  }
  h = open_airspy(ctx, filter, sn);
  if(!h)
  {
    fprintf(stderr, "No Airspy found%s%s (or it can't be opened: try sudo)\n",
            filter[0] ? " matching " : "", filter);
    libusb_exit(ctx);
    return 1;
  }
  r = read_snap(h, &b);
  if(r != 0)
  {
    fprintf(stderr, "%s: no counters request (%s): flash the custom firmware first\n", sn,
            libusb_error_name(r));
    rc = 1;
    goto out;
  }
  if(b.flags & FLAG_STREAMING)
  {
    fprintf(stderr, "%s: something is streaming from it. Stop your decoder first.\n", sn);
    rc = 1;
    goto out;
  }

  fhz = (uint32_t)(mhz * 1e6 + 0.5);
  fb[0] = (unsigned char)fhz; fb[1] = (unsigned char)(fhz >> 8);
  fb[2] = (unsigned char)(fhz >> 16); fb[3] = (unsigned char)(fhz >> 24);
  if((r = vendor_in1(h, AIRSPY_SET_SAMPLERATE, (uint16_t)(rate / 1000 + 0.5))) != 0 ||
     (r = vendor_in1(h, AIRSPY_SET_PACKING, (uint16_t)pack)) != 0 ||
     (r = vendor_out(h, AIRSPY_SET_FREQ, 0, 0, fb, 4)) != 0)
  {
    fprintf(stderr, "%s: setting rate, packing or frequency failed: %s\n", sn, libusb_error_name(r));
    rc = 1;
    goto out;
  }

  printf("%s: %d starts at %.3f MSPS%s, %.1f MHz, %.1f s apart. Ring keeps the newest %d blocks.\n"
         "Per start: request time, blocks made by its end (* = more than the ring keeps),\n"
         "flags by the end of the request (tuner setup) and over the rest of the first 0.1 s.\n",
         sn, n, rate / 1e6, pack ? " packed" : "", mhz, wait, pack ? 14 : 6);
  for(i = 0; i < n; i++)
  {
    double t0, t1;

    if(i > 0)
      sleep_seconds(wait);
    if((r = read_snap(h, &b)) != 0)
      break;
    t0 = now_seconds();
    r = vendor_out(h, AIRSPY_RECEIVER_MODE, 1, 0, NULL, 0);
    t1 = now_seconds();
    if(r != 0)
      break;
    if((r = read_snap(h, &s1)) != 0)
      break;
    sleep_seconds(0.1 - (now_seconds() - t0));
    if((r = read_snap(h, &s2)) != 0)
      break;
    if((r = vendor_out(h, AIRSPY_RECEIVER_MODE, 0, 0, NULL, 0)) != 0)
      break;

    ms[i] = (t1 - t0) * 1000.0;
    made[i] = s1.published - b.published;
    if(made[i] > (unsigned)(pack ? 14 : 6))
      over14++;
    if(s1.hot != b.hot || s1.over != b.over || s1.under != b.under || s1.dscr != b.dscr)
      flags_setup++;
    if(s2.hot != s1.hot || s2.over != s1.over || s2.under != s1.under || s2.dscr != s1.dscr)
      flags_after++;
    printf("start %2d", i + 1);
    if(s1.has_uptime)
      printf(" (up %4u s)", s1.uptime);
    printf(": %4.1f ms, %3u blocks%s", ms[i], made[i],
           (made[i] > (unsigned)(pack ? 14 : 6)) ? "*" : " ");
    if(s1.has_at_start)
      printf(" (dev %3u)", s1.at_start - b.at_start);
    printf(" | setup: hot %u clip %u/%u dscr %u | rest of 0.1 s: hot %u clip %u/%u dscr %u\n",
           s1.hot - b.hot, s1.over - b.over, s1.under - b.under, s1.dscr - b.dscr,
           s2.hot - s1.hot, s2.over - s1.over, s2.under - s1.under, s2.dscr - s1.dscr);
    fflush(stdout);
  }
  if(r != 0)
  {
    fprintf(stderr, "%s: USB request failed: %s\n", sn, libusb_error_name(r));
    vendor_out(h, AIRSPY_RECEIVER_MODE, 0, 0, NULL, 0);
    rc = 1;
  }
  else if(n > 1)
  {
    qsort(ms, (size_t)n, sizeof(double), cmp_double);
    printf("request time: min %.1f, median %.1f, max %.1f ms\n", ms[0], ms[n / 2], ms[n - 1]);
    printf("%d of %d starts made more blocks than the ring keeps (*); flags during setup in %d, "
           "in the rest of the first 0.1 s in %d\n", over14, n, flags_setup, flags_after);
  }

out:
  libusb_close(h);
  libusb_exit(ctx);
  free(ms);
  free(made);
  return rc;
}
