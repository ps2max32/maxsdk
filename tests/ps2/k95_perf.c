/* The sampling profiler (kernel version 54, <mx/perf.h>): a program with a
   known hot spot. Run with the runner's PERF= (MXPERF= on PCSX2), then
   libs/maxsdk/tools/mxperf-check.py on host:k95_perf.perf and this ELF: most
   samples of the cycle counter must be in k95_hot, few in k95_cold.
     PERF="e0=16 e1=1 p1=20000" k95_perf.elf      (status 0 expected)
   With "api" it starts and stops the sampling itself (mx_perf_start); with
   "icache" it runs through 64 KiB of code (k95_big_*), for PERF="e0=6 p0=100":
   instruction cache misses, about one for each 64 bytes. Built with
   -gline-tables-only -fdebug-info-for-profiling (the Makefile). */
#include "t.h"
#include <mx/kernel.h>
#include <mx/perf.h>
#include <mx/string.h>
#include <mx/thread.h>

__attribute__((noinline)) u32 k95_hot(u32 n) {
  u32 a = 1;
  for (u32 i = 0; i < n; i++) {
    a = a * 1664525u + 1013904223u;
    __asm__ volatile("" : "+r"(a)); /* one step at a time: not folded */
  }
  return a;
}
__attribute__((noinline)) u32 k95_cold(u32 n) {
  u32 a = 7;
  for (u32 i = 0; i < n; i++) {
    a ^= a << 3;
    __asm__ volatile("" : "+r"(a));
  }
  return a;
}

/* 64 functions of 1 KiB, 64 KiB of code, four times the instruction cache
   (16 KiB): each pass misses on every line (64 bytes) of them ("icache") */
#define BIG(i)                                                                             \
  __attribute__((noinline, aligned(64))) void k95_big_##i(void) {                         \
    __asm__ volatile(".rept 254\n\tnop\n\t.endr");                                       \
  }
#define BIG8(i) BIG(i##0) BIG(i##1) BIG(i##2) BIG(i##3) BIG(i##4) BIG(i##5) BIG(i##6) BIG(i##7)
BIG8(0) BIG8(1) BIG8(2) BIG8(3) BIG8(4) BIG8(5) BIG8(6) BIG8(7)
#define REF8(i)                                                                            \
  k95_big_##i##0, k95_big_##i##1, k95_big_##i##2, k95_big_##i##3, k95_big_##i##4, k95_big_##i##5, \
      k95_big_##i##6, k95_big_##i##7
static void (*const big[64])(void) = {REF8(0), REF8(1), REF8(2), REF8(3), REF8(4), REF8(5), REF8(6), REF8(7)};

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 54);
  if (argc > 1 && !strcmp(argv[1], "api")) {
    struct mx_perf_conf c = {MX_PERF0_NONE, 0, MX_PERF1_CYCLES, 20000, MX_PERF_DEFAULT, 64u << 10};
    CHECK_EQ(mx_perf_start(&c), 0);
    CHECK_EQ(mx_perf_start(&c), -1); /* in use */
  }
  if (argc > 1 && !strcmp(argv[1], "icache")) {
    u32 t0 = mx_count();
    for (int k = 0; k < 2000; k++)
      for (int i = 0; i < 64; i++)
        big[i]();
    mx_printf("k95: icache: 2000 passes over 64 KiB of code in %u ms; k95_big_00 %p\n",
              (mx_count() - t0) / (294912000u / 1000), (void *)k95_big_00);
    return t_done("k95");
  }
  u32 r = 0;
  u32 t0 = mx_count();
  for (int k = 0; k < 20; k++)
    r += k95_hot(4000000) + k95_cold(200000);
  u32 ms = (mx_count() - t0) / (294912000u / 1000);
  if (argc > 1 && !strcmp(argv[1], "api"))
    CHECK_EQ(mx_perf_stop(), 0);
  mx_printf("k95: %u ms of work (%08x); k95_hot %p, k95_cold %p\n", ms, r, (void *)k95_hot,
            (void *)k95_cold);
  return t_done("k95");
}
