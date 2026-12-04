/* An IOP that does not answer for a while (tests/ps2/k105_iopbusy.c): after
   half a second, a thread above every other one runs for 8 s without
   waiting, so no server of the IOP (files, the network, the console) gets
   to run; interrupts stay on. Then it ends. Stays resident: its thread's
   code. */
#include <irx.h>
#include <loadcore.h>
#include <thbase.h>

IRX_ID("iopbusy", 1, 0);

static u32 ticks(u32 us) {
  iop_sys_clock_t c;
  USec2SysClock(us, &c);
  return c.lo;
}
static u32 now(void) {
  iop_sys_clock_t c;
  GetSystemTime(&c);
  return c.lo;
}

static void busy(void *arg) {
  (void)arg;
  DelayThread(500000);
  u32 t0 = now(), len = ticks(8000000);
  while (now() - t0 < len)
    ;
}

int _start(int argc, char **argv) {
  (void)argc, (void)argv;
  iop_thread_t th = {TH_C, 0, busy, 0x400, 8};
  int tid = CreateThread(&th);
  if (tid < 0 || StartThread(tid, 0) < 0)
    return MODULE_NO_RESIDENT_END;
  return MODULE_RESIDENT_END;
}
