/* Programs run one after another in front, as the host link runs them
   (kernel version 67: mx_loader_launch, a run in front that starts beside and
   gets the front before its main), in one boot: each argument is a program,
   started with no arguments of its own; this one waits for each and prints
   its status. The kernel's log says after each end how many address spaces
   are in use (a space that one of them leaves behind fills the VM's table:
   k102_homemgr's child found none on the PS2 after four host runs).
     k109_seq.elf host:k97_prio.elf host:k101_spawnfront.elf ...
   With "give" first, as the host link's service does it (mxlink's execee):
   mx_proc_spawn, mx_front_give, mx_proc_wait; run as the service
   (PCSX2: MXSERVICE="host:k109_seq.elf give host:..."), it prints the
   marker itself.
   (status 0 expected: each program's 0) */
#include "t.h"
#include <mx/kernel.h>
#include <mx/loader.h>
#include <mx/proc.h>
#include <mx/string.h>

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 67);
  CHECK(argc > 1);
  if (!strcmp(argv[1], "noop")) /* PCSX2: the boot's program beside the service, gone at once */
    return 0;
  int give = !strcmp(argv[1], "give");
  for (int i = 1 + give; i < argc; i++) {
    u32 n = (u32)strlen(argv[i]) + 1;
    int st = -1;
    if (give) {
      mx_sleep_us(500000); /* the front free (the boot's program, if any, gone) */
      int id = mx_proc_spawn(1, argv[i], n, 0);
      CHECK(id > 0);
      if (id > 0) {
        mx_front_give(id);
        CHECK_EQ(mx_proc_wait(id, &st, 0), 1);
      }
    } else
      st = mx_loader_launch(1, argv[i], n, 0);
    mx_printf("k109: %s ended with %d\n", argv[i], st);
    CHECK_EQ(st, 0);
  }
  if (give) /* a service: the kernel prints no marker at its end */
    mx_printf("@@PS2TEST_END@@ status=%d\n", t_fail ? 1 : 0);
  return t_fail ? 1 : 0;
}
