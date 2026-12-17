/* A program's start leaves the kernel's exception handlers alone (fixed
   2026-12-17). Until then each start set them to the crash report's and then
   the VM's in front of them again, with interrupts on: a TLB miss of any
   thread in between went to the crash report. Here one thread does what a
   start does (mx_exception_init) again and again, while one of a higher
   priority, woken by the timer, reads more pages of VM than the TLB holds,
   so it misses wherever it wakes. An MXOS program:
     k111_excinit.elf     (status 0 expected; before the fix a crash, 255) */
#include <mx/cpu.h>
#include <mx/debug.h>
#include <mx/thread.h>
#include <mx/timer.h>
#include "t.h"

#define PAGE (32u << 10)
#define NPAGES 96
static u32 pages[NPAGES][PAGE / 4]; /* in VM */
static u8 stack[8192] MX_ALIGNED(16) MX_IRQ_BSS; /* a thread's stack: core */
static volatile u32 rounds, wrong;
static volatile int stop;

static void toucher(void *arg) {
  (void)arg;
  while (!stop) {
    for (u32 i = 0; i < NPAGES; i++)
      wrong += pages[i][i] != i + 1;
    rounds++;
    mx_sleep_us(150);
  }
}

int main(void) {
  for (u32 i = 0; i < NPAGES; i++)
    pages[i][i] = i + 1;
  int t = mx_thread_start(toucher, 0, stack, sizeof stack, MX_PRIO_MAIN - 1);
  CHECK(t > 0);
  u32 n = 0, t0 = mx_count();
  while (mx_count() - t0 < 2 * MX_EE_HZ) {
    mx_exception_init();
    n++;
  }
  stop = 1;
  mx_thread_join(t);
  mx_printf("k111: %u times set up, %u rounds of %u pages meanwhile\n", n, rounds, NPAGES);
  CHECK(n > 100 && rounds > 100);
  CHECK_EQ(wrong, 0);
  return t_done("k111");
}
