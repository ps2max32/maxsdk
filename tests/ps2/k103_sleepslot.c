/* A sleep after another process's end (kernel version 64): the kernel's
   timer slots keep a semaphore for their sleeps; one made in a child's sleep
   was the child's and went with its end, and a later sleep in that slot
   returned at once (a shell's frame loop spun, and the host link beside it
   never ran on the PS2). This program (A) does not sleep before it starts B;
   B sleeps once and ends; then each of A's sleeps must take its time.
     k103_sleepslot.elf     (status 0 expected) */
#include "t.h"
#include <mx/kernel.h>
#include <mx/proc.h>
#include <mx/string.h>
#include <mx/thread.h>

#define MS (MX_EE_HZ / 1000)

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 64);
  if (argc > 1 && !strcmp(argv[1], "b")) {
    mx_sleep_us(10000);
    return 4;
  }
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "b", 2);
  int b = mx_proc_spawn(2, args, n + 2, 0);
  CHECK(b > 0);
  int st = -1;
  CHECK_EQ(mx_proc_wait(b, &st, 0), 1);
  CHECK_EQ(st, 4);
  u32 shortest = ~0u;
  for (int i = 0; i < 20; i++) {
    u32 t0 = mx_count();
    mx_sleep_us(2000);
    u32 t = mx_count() - t0;
    if (t < shortest)
      shortest = t;
  }
  mx_printf("k103: after B's end, the shortest of 20 sleeps of 2 ms: %u us\n", shortest / (MS / 1000));
  CHECK(shortest >= 3 * MS / 2);
  return t_done("k103");
}
