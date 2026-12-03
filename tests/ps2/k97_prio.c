/* The front first (kernel version 57, mx OS plan step 9, part 3a): a thread
   of a process not in front runs only when every thread of the one in front
   (and of the kernel) waits, whatever its priority, as Linux's SCHED_IDLE
   against real time.
     k97_prio.elf   (status 0 expected) this one (A) starts B in front, then
       counts beside it at priority 10 (before B's 64 by number) without
       sleeping. B counts 500 ms without sleeping, then sleeps 500 ms and
       ends. B's count never stops for long (A does not take its time); A's
       stops while B counts and goes on while B sleeps. */
#include "t.h"
#include "tspawn.h"
#include <mx/kernel.h>
#include <mx/proc.h>
#include <mx/string.h>
#include <mx/thread.h>

#define MS (MX_EE_HZ / 1000)

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 57);
  if (argc > 1 && !strcmp(argv[1], "front")) {
    /* B: its longest pause while it counts (only interrupts may take it),
       once in front (A gives it the front after the spawn) */
    t_front_wait();
    mx_sleep_us(100000); /* A's give returns and its measurement starts */
    u32 t0 = mx_count(), last = t0, gap = 0;
    while (mx_count() - t0 < 500 * MS) {
      u32 now = mx_count();
      if (now - last > gap)
        gap = now - last;
      last = now;
    }
    mx_printf("k97: B counted 500 ms, its longest pause %u us\n", gap / (MS / 1000));
    mx_sleep_us(500000);
    return gap < 5 * MS ? 0 : 1;
  }
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "front", 6);
  int b = t_spawn(2, args, n + 6, 0);
  CHECK(b > 0);
  mx_thread_set_prio(mx_thread_self(), 10);
  /* A beside, without sleeping: its longest pause, and how much it ran */
  u32 t0 = mx_count(), last = t0, gap = 0, loops = 0;
  int st = -1, r = 0;
  while (b > 0 && (r = mx_proc_wait(b, &st, 1)) == 0 && mx_count() - t0 < 5000 * MS) {
    u32 now = mx_count();
    if (now - last > gap)
      gap = now - last;
    last = now;
    loops++;
  }
  mx_printf("k97: A beside: longest pause %u ms, %u loops; B's status %d\n", gap / MS, loops, st);
  CHECK_EQ(r, 1);
  CHECK_EQ(st, 0);      /* B was never kept waiting */
  CHECK(gap >= 400 * MS); /* A waited while B counted */
  CHECK(loops > 100);   /* and ran while B slept */
  return t_done("k97");
}
