/* An IOP that does not answer when a program ends: this program loads
   tests/iop/iopbusy (embedded), whose thread keeps every server of the IOP
   from running for 8 s, half a second after its start, and ends a second
   later, silent (its output would wait for the IOP).
   The kernel's cleanup gets no answer ("the IOP did not answer: reset"), and
   the program changed the IOP: the kernel resets it and loads its modules
   again. The run's end marker may not come (the host link's module is reset
   with the IOP); the check is that the kernel comes back, ready for the next
   run, without a reset of the PS2.
   OPEN (2026-12): it does not yet. SIF1 takes nothing more after the
   kernel's restart (probably its handover of the SIF1 ring, which stops a
   transfer the busy IOP has not taken), no reset reaches the IOP, and the
   screen says "starting - failed" (before, "IOP modules: reading" for good).
   The PS2 must be reset after this test: not in the regular runs.
     k105_iopbusy.elf     (status 0, or no marker; then the next run must work) */
#include "t.h"
#include <mx/iop.h>
#include <mx/loader.h>
#include <mx/string.h>
#include <mx/thread.h>

MX_CORE_HEAP(256 << 10);

static const u8 irx[] MX_ALIGNED(64) = {
#embed <iopbusy.irx>
};

int main(void) {
  int res = -1;
  int id = mx_iop_load_module_buffer(irx, sizeof irx, 0, 0, &res);
  mx_printf("k105: iopbusy loaded: %d, %d; the IOP is busy for 8 s from now\n", id, res);
  CHECK(id >= 0);
  mx_printf("k105: %s\n", t_fail ? "FAILED" : "passed");
  mx_sleep_us(1000000);
  return t_fail ? 1 : 0;
}
