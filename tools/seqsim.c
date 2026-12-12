/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Bit-exact model of the send-ring protocol between the M4 (publish), the M0
 * (send loop) and the bulk IN completion handler, old (16-bit sequence +
 * offset) and new (32-bit sequence, slot = seq mod slots) logic, against
 * ground truth. The firmware expressions are copied verbatim, with the shared
 * words as struct fields.
 *
 * Time is in ticks, P ticks per block period. The USB moves no data during a
 * host stall. Checks (new logic): every block sent is the block the M0 meant
 * (slot contents), in strictly increasing order; skipped, late and overrun
 * equal the truth; every published block is sent, skipped, dropped by a
 * restart or still pending; and the M0 never idles while a block is waiting.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef RING_SIZE
#define RING_SIZE 0x10000u   /* -DRING_SIZE=0x20000u: patch 0006's 128 KiB ring */
#endif
#define RING_WORD(stride, slots) ((((uint32_t)(slots)) << 16) | ((uint32_t)(stride) & 0xFFFFUL))
#define RING_STRIDE(w) (((uint32_t)(w)) & 0xFFFFUL)
#define RING_SLOTS(w) (((uint32_t)(w)) >> 16)
#define VALID_NEW (1UL)
#define VALID_OLD (1UL << 16)
#define P 16

typedef struct { int64_t start, len; } stall_t;

typedef struct {
  int newlogic, packed;
  /* shared words and counters (32-bit, as on the chip) */
  uint32_t PUBLISH, LAST_SENT, INFLIGHT, RING;
  uint32_t sent, skipped, late, overrun;
  /* M4 */
  uint32_t seq32; uint16_t seq16; uint32_t send_off;
  /* USB */
  int busy; int64_t work;
  /* truth */
  int64_t pub_count, slot_content[16], last_true, inflight_true;
  int64_t t_skipped, t_late, t_over, abandoned, idle_ticks, errors;
  uint64_t rng;
} S;

static uint32_t rnd(S *s) { s->rng = s->rng * 6364136223846793005ULL + 1442695040888963407ULL; return (uint32_t)(s->rng >> 33); }

static void fail(S *s, const char *what, int64_t a, int64_t b)
{
  if(s->errors++ < 5) printf("    ERROR %s (%lld vs %lld)\n", what, (long long)a, (long long)b);
}

/* ---- M4 ---- */
static void m4_restart(S *s)
{
  uint32_t stride = s->packed ? 0x2000 : 0x4000;
  uint32_t slots = RING_SIZE / stride;
  if(s->newlogic) {                                  /* clr_usb_buffer_offset(), new */
#ifdef MUT
    s->send_off = ((s->seq32 + 1) & (slots - 1)) * stride;
#else
    s->send_off = (s->seq32 & (slots - 1)) * stride;
#endif
    s->RING = RING_WORD(stride, slots);
    s->PUBLISH = s->seq32;
    s->LAST_SENT = s->seq32;
    s->INFLIGHT = 0;
  } else {                                           /* old */
    s->send_off = RING_SIZE - stride;
    s->RING = RING_WORD(stride, slots);
    s->PUBLISH = (((uint32_t)s->seq16) << 16) | (s->send_off & 0xFFFFUL);
    s->LAST_SENT = s->seq16;
    s->INFLIGHT = 0;
  }
  for(int i = 0; i < 16; i++) s->slot_content[i] = -1;
}

static void m4_publish(S *s)
{
  uint32_t stride = RING_STRIDE(s->RING);
  uint32_t dst = (s->send_off + stride) & (RING_SIZE - 1);   /* inc_mask_usb_buffer_offset */
  s->pub_count++;
  s->slot_content[dst / stride] = s->pub_count;               /* copy_block into the send ring */
  s->send_off = dst;                                          /* publish_usb_block() */
  if(s->newlogic) { s->seq32++; s->PUBLISH = s->seq32; }
  else { s->seq16++; s->PUBLISH = (((uint32_t)s->seq16) << 16) | (dst & 0xFFFFUL); }
}

/* ---- M0 send loop body (called when the bulk IN queue is free) ---- */
static int m0_send(S *s)
{
  uint32_t offset, slots_now = RING_SLOTS(s->RING);
  int64_t claimed;
  if(s->newlogic) {
    uint32_t publish = s->PUBLISH;
    int32_t backlog = (int32_t)(publish - s->LAST_SENT);
    if(backlog <= 0)
      return 0;
    {
      uint32_t ring = s->RING;
      uint32_t slots = RING_SLOTS(ring);
      int32_t depth = (int32_t)slots - 2;
      uint32_t seq;
      if(depth < 1)
        depth = 1;
      if(backlog > depth) {
        s->skipped += (uint32_t)(backlog - depth);
        backlog = depth;
      }
      seq = publish - (uint32_t)(backlog - 1);
      s->sent++;
      s->LAST_SENT = seq;
      s->INFLIGHT = VALID_NEW;
      offset = (seq & (slots - 1)) * RING_STRIDE(ring);
      claimed = s->pub_count - (int64_t)(uint32_t)(publish - seq);
    }
  } else {
    uint32_t publish = s->PUBLISH;
    int32_t backlog = (int16_t)((uint16_t)(publish >> 16) - (uint16_t)s->LAST_SENT);
    if(backlog <= 0)
      return 0;
    {
      uint32_t ring = s->RING;
      int32_t depth = (int32_t)RING_SLOTS(ring) - 2;
      uint16_t seq;
      if(depth < 1)
        depth = 1;
      if(backlog > depth) {
        s->skipped += (uint32_t)(backlog - depth);
        backlog = depth;
      }
      backlog--;
      seq = (uint16_t)((uint16_t)(publish >> 16) - backlog);
      offset = ((publish & 0xFFFFUL) - (uint32_t)backlog * RING_STRIDE(ring)) & (RING_SIZE - 1);
      s->sent++;
      s->LAST_SENT = seq;
      s->INFLIGHT = VALID_OLD | seq;
      claimed = -2;
    }
  }
  /* truth: the block physically in that slot */
  {
    int64_t phys = s->slot_content[offset / RING_STRIDE(s->RING)];
    (void)slots_now;
    if(claimed != -2 && phys != claimed) fail(s, "sent the wrong block", phys, claimed);
    if(phys <= s->last_true) fail(s, "out of order or duplicate", phys, s->last_true);
    else s->t_skipped += phys - s->last_true - 1;
    s->last_true = phys > s->last_true ? phys : s->last_true;
    s->inflight_true = phys;
  }
  return 1;
}

/* ---- bulk IN completion (usb_bulk_in_transfer_complete) ---- */
static void m0_complete(S *s)
{
  uint32_t inflight = s->INFLIGHT;
  int64_t age_t = s->pub_count - s->inflight_true;
  uint32_t slots_t = RING_SLOTS(s->RING);
  s->busy = 0;
  if(s->newlogic) {
    if(inflight & VALID_NEW) {
      uint32_t slots = RING_SLOTS(s->RING);
      uint32_t age;
      s->INFLIGHT = 0;
      age = s->PUBLISH - s->LAST_SENT;
      if(age >= slots - 1) s->late++;
      if(age >= slots) s->overrun++;
    }
  } else {
    if(inflight & VALID_OLD) {
      uint16_t slots = (uint16_t)RING_SLOTS(s->RING);
      uint16_t age;
      s->INFLIGHT = 0;
      age = (uint16_t)((uint16_t)(s->PUBLISH >> 16) - (uint16_t)inflight);
      if(age >= slots - 1) s->late++;
      if(age >= slots) s->overrun++;
    }
  }
  s->t_late += age_t >= (int64_t)slots_t - 1;
  s->t_over += age_t >= (int64_t)slots_t;
}

/* ---- one run ---- */
typedef struct { int64_t blocks; int xfer_min, xfer_max; stall_t *stalls; int nstalls;
                 int64_t *restarts; int nrestarts; int packed; uint32_t seq0; uint64_t seed; } cfg_t;

static void run(S *s, const cfg_t *c, int newlogic)
{
  memset(s, 0, sizeof(*s));
  s->newlogic = newlogic; s->packed = c->packed; s->rng = c->seed;
  s->seq32 = c->seq0; s->seq16 = (uint16_t)c->seq0;
  s->inflight_true = -1;
  m4_restart(s);
  int si = 0, ri = 0;
  int64_t end = c->blocks * P;
  for(int64_t t = 1; t < end; ) {
    while(si < c->nstalls && c->stalls[si].start + c->stalls[si].len <= t) si++;
    int stalled = si < c->nstalls && c->stalls[si].start <= t;
    /* fast-forward a long stall with a transfer stuck in flight */
    if(stalled && s->busy) {
      int64_t until = c->stalls[si].start + c->stalls[si].len;
      if(ri < c->nrestarts && c->restarts[ri] < until) until = c->restarts[ri];
      if(until > end) until = end;
      if(until > t + 1) {
        for(int64_t k = (t + P - 1) / P; k * P < until; k++) m4_publish(s);
        t = until; continue;
      }
    }
    if(t % P == 0) m4_publish(s);
    while(ri < c->nrestarts && c->restarts[ri] <= t) {
      ri++;
      s->busy = 0;                                    /* transfer cancelled, no completion */
      s->abandoned += s->pub_count - s->last_true;
      s->last_true = s->pub_count;
      s->inflight_true = -1;
      if(rnd(s) & 1) s->packed ^= 1;
      m4_restart(s);
    }
    if(s->busy && !stalled && --s->work == 0) m0_complete(s);
    if(!s->busy && m0_send(s)) {
      s->busy = 1;
      s->work = c->xfer_min + (int64_t)(rnd(s) % (uint32_t)(c->xfer_max - c->xfer_min + 1));
    }
    if(!s->busy && s->pub_count > s->last_true) s->idle_ticks++;
    t++;
  }
}

static int check(S *s)
{
  int64_t pending = s->pub_count - s->last_true;
  if((int64_t)s->skipped != s->t_skipped) fail(s, "skipped != truth", s->skipped, s->t_skipped);
  if((int64_t)s->late != s->t_late) fail(s, "late != truth", s->late, s->t_late);
  if((int64_t)s->overrun != s->t_over) fail(s, "overrun != truth", s->overrun, s->t_over);
  if((int64_t)s->sent + (int64_t)s->skipped + s->abandoned + pending != s->pub_count)
    fail(s, "blocks unaccounted", (int64_t)s->sent + s->skipped + s->abandoned + pending, s->pub_count);
  if(s->idle_ticks) fail(s, "idle while blocks waited (ticks)", s->idle_ticks, 0);
  return s->errors == 0;
}

int main(void)
{
  static S s;
  /* 1. One long stall in steady streaming: old vs new (old has a 16-bit offset field: 64 KiB rings only) */
  if(RING_SIZE <= 0x10000u) {
  printf("One host stall at block 1000, then 6000 blocks more (P = %d ticks):\n", P);
  printf("  %-8s %-7s | %-44s | %s\n", "stall", "mode", "old: skipped reported / true, idle after", "new");
  int64_t lens[] = {1000, 32767, 32768, 40000, 65535, 65536, 70000, 200000};
  for(int m = 0; m < 2; m++)
    for(unsigned i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
      stall_t st = {1000 * P + 3, lens[i] * P};
      cfg_t c = {1000 + lens[i] + 6000, 9, 13, &st, 1, NULL, 0, m, 0, 7 + i};
      S o; run(&o, &c, 0);
      run(&s, &c, 1);
      int ok = check(&s);
      printf("  %-8lld %-7s | %8u / %-8lld idle %7.0f blocks        | skipped %u = true %lld, idle 0: %s\n",
             (long long)lens[i], m ? "packed" : "16-bit", o.skipped, (long long)o.t_skipped,
             o.idle_ticks / (double)P, s.skipped, (long long)s.t_skipped, ok ? "OK" : "FAIL");
    }
  }
  printf("Ring %u KiB: %u slots unpacked, %u packed\n", RING_SIZE / 1024, RING_SIZE / 0x4000, RING_SIZE / 0x2000);

  /* 2. Random stress, new logic: stalls (some huge), restarts, mode changes,
     slow USB phases, sequence numbers wrapping past 2^32 */
  int bad = 0, n = 300, wraps = 0, restarts = 0, huge = 0;
  uint64_t r = 12345;
  for(int k = 0; k < n; k++) {
    stall_t st[40]; int64_t rs[10]; int ns = 0, nr = 0;
    r = r * 6364136223846793005ULL + 1; int64_t blocks = 20000 + (int64_t)((r >> 33) % 30000);
    int64_t t = 50 * P;
    while(ns < 40) {
      r = r * 6364136223846793005ULL + 1; t += (int64_t)((r >> 33) % (2000 * P));
      r = r * 6364136223846793005ULL + 1;
      int64_t len = ((r >> 40) % 10 == 0) ? (int64_t)((r >> 33) % 150000) * P : (int64_t)((r >> 33) % (40 * P));
      if(t >= blocks * P) break;
      st[ns].start = t; st[ns].len = len; ns++; t += len + 1;
      blocks += len / P;
    }
    while(nr < 10) {
      r = r * 6364136223846793005ULL + 1;
      if((r >> 60) < 6) break;
      rs[nr++] = (int64_t)((r >> 20) % (uint64_t)(blocks * P - 10)) + 5;
    }
    for(int i = 1; i < nr; i++) for(int j = i; j > 0 && rs[j - 1] > rs[j]; j--) { int64_t x = rs[j]; rs[j] = rs[j - 1]; rs[j - 1] = x; }
    r = r * 6364136223846793005ULL + 1;
    int slow = (r >> 33) % 4 == 0;
    cfg_t c = {blocks, slow ? 14 : 8, slow ? 21 : 14, st, ns, rs, nr, (int)((r >> 40) & 1),
               0xFFFFFFFFu - (uint32_t)((r >> 33) % 200000), r};
#ifdef STRESS_OLD
    run(&s, &c, 0);
#else
    run(&s, &c, 1);
#endif
    wraps += (uint64_t)c.seq0 + (uint64_t)s.pub_count > 0xFFFFFFFFull;
    restarts += nr; for(int i = 0; i < ns; i++) huge += st[i].len > 65536 * P;
    if(!check(&s)) { bad++; if(bad <= 3) printf("  case %d failed\n", k); }
  }
  printf("Random stress, new logic: %d cases (long stalls up to 150000 blocks, restarts,\n"
         "mode changes, slow USB, 32-bit wrap): %s\n", n, bad ? "FAILURES" : "all checks OK");
  printf("  coverage: %d cases crossed 2^32, %d restarts, %d stalls over 65536 blocks; %d failed\n",
         wraps, restarts, huge, bad);
  return bad != 0;
}
