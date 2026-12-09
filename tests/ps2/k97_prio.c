/* Priorities chosen by the programs (kernel version 66, mx OS plan step 11):
   the number alone orders the threads of every process, in front or not;
   0-15 are the kernel's, 16-31 the service's and the shell's.
     k97_prio.elf   (status 0 expected) this one (A) is refused 10 and 20,
       starts B in front, puts its main thread at 100 (background) and a
       ticker at 40 that sleeps 20 ms at a time. B counts 1000 ms without
       sleeping, then sleeps 500 ms and ends. The ticker wakes on time while
       B counts (it comes before B's 64); B's count never stops for long
       (the ticker only wakes); A's main waits while B counts and runs while
       B sleeps. Wakes in B's last 50 ms are not judged: B's end is the
       kernel's work (its command thread, 8). */
#include "t.h"
#include "tspawn.h"
#include <mx/kernel.h>
#include <mx/proc.h>
#include <mx/string.h>
#include <mx/thread.h>

#define MS (MX_EE_HZ / 1000)

static u8 tstack[8192] MX_ALIGNED(16) MX_IRQ_BSS; /* thread stacks: core */
static volatile int stop;
static volatile u32 wakes, late_max;
static u32 wake_at[256], wake_late[256]; /* each wake: when, how late */

/* A's ticker beside B: every 20 ms, how late it woke */
static void ticker(void *arg) {
  (void)arg;
  while (!stop) {
    u32 t0 = mx_count();
    mx_sleep_us(20000);
    u32 late = mx_count() - t0 - 20 * MS;
    if ((s32)late < 0)
      late = 0;
    if (wakes < 256) {
      wake_at[wakes] = mx_count();
      wake_late[wakes] = late;
    }
    wakes++;
  }
}

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 66);
  if (argc > 1 && !strcmp(argv[1], "front")) {
    /* B: its longest pause while it counts, once in front */
    t_front_wait();
    mx_sleep_us(100000); /* A's give returns and its measurement starts */
    u32 t0 = mx_count(), last = t0, gap = 0;
    while (mx_count() - t0 < 1000 * MS) {
      u32 now = mx_count();
      if (now - last > gap)
        gap = now - last;
      last = now;
    }
    mx_printf("k97: B counted 1000 ms, its longest pause %u us\n", gap / (MS / 1000));
    mx_sleep_us(500000);
    return gap < 5 * MS ? 0 : 1;
  }
  /* the right: the kernel's band and the handlers' are not a program's */
  int self = mx_thread_self();
  CHECK(mx_thread_set_prio(self, 10) < 0);
  CHECK(mx_thread_set_prio(self, MX_PRIO_HANDLER + 4) < 0);
  CHECK(mx_thread_set_prio(self, MX_PRIO_LAST + 1) < 0);
  CHECK(mx_thread_start(ticker, 0, tstack, sizeof tstack, MX_PRIO_HANDLER + 4) < 0);
  CHECK_EQ(mx_thread_prio(self), MX_PRIO_MAIN);

  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "front", 6);
  int b = t_spawn(2, args, n + 6, 0);
  CHECK(b > 0);
  CHECK_EQ(mx_thread_set_prio(self, 100), MX_PRIO_MAIN);
  int tk = mx_thread_start(ticker, 0, tstack, sizeof tstack, 40);
  CHECK(tk > 0);
  /* A's main beside, without sleeping: its longest pause, and how much it ran */
  u32 t0 = mx_count(), last = t0, gap = 0, loops = 0;
  int st = -1, r = 0;
  while (b > 0 && (r = mx_proc_wait(b, &st, 1)) == 0 && mx_count() - t0 < 5000 * MS) {
    u32 now = mx_count();
    if (now - last > gap)
      gap = now - last;
    last = now;
    loops++;
  }
  u32 t_end = mx_count(), ms = (t_end - t0) / MS;
  stop = 1;
  if (tk > 0)
    mx_thread_join(tk);
  /* the longest delay while B ran; B's end (the kernel's work, 0-15) not counted */
  for (u32 i = 0; i < n; i++) {
    u32 before = t_end - wake_at[i];
    if ((s32)before > 0 && before < 50 * MS)
      continue;
    if (wake_late[i] > late_max)
      late_max = wake_late[i];
  }
  for (u32 i = 0; i < n; i++)
    if (wake_late[i] > 2 * MS)
      mx_printf("k97: wake %u %u ms after the start, %u ms before B's end: %u us late\n", i,
                (wake_at[i] - t0) / MS, (s32)(t_end - wake_at[i]) / (s32)MS,
                wake_late[i] / (MS / 1000));
  mx_printf("k97: A beside: main's longest pause %u ms, %u loops; ticker %u wakes in %u ms, "
            "at most %u us late; B's status %d\n",
            gap / MS, loops, wakes, ms, late_max / (MS / 1000), st);
  CHECK_EQ(r, 1);
  CHECK_EQ(st, 0);            /* B was never kept waiting long */
  CHECK(gap >= 800 * MS);     /* A's main (100) waited while B (64) counted */
  CHECK(loops > 100);         /* and ran while B slept */
  CHECK(wakes >= ms / 20 * 8 / 10); /* the ticker (40) woke all along */
  CHECK(late_max < 5 * MS);
  return t_done("k97");
}
