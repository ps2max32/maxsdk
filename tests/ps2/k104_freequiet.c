/* The status while the front is free and a program runs beside (state=free):
   this program (A) is the front's manager and starts itself as B, given the
   front; B ends at once. The front stays free (the manager decides), A goes
   on beside, silent for 8 s, then ends. The kernel's status says free, not
   ready, in that time: ps2client (execee -e) waited for the end marker of
   the run only 2 s + 5 s after a return while the status said ready, and
   took B's end for A's.
     k104_freequiet.elf     (status 0 expected, through ps2client) */
#include "t.h"
#include "tspawn.h"
#include <mx/kernel.h>
#include <mx/msg.h>
#include <mx/proc.h>
#include <mx/string.h>

static int state_of(int proc) {
  static struct mx_proc_info p[8];
  int n = mx_proc_list(p, 8);
  for (int i = 0; i < n && i < 8; i++)
    if (p[i].id == proc)
      return p[i].state;
  return 0;
}

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 64);
  if (argc > 1 && !strcmp(argv[1], "b")) {
    t_front_wait(); /* started beside (version 67): ends once A gave it the front */
    return 4;
  }
  int a = mx_proc_self();
  int port = mx_port_create("k104");
  CHECK(port > 0);
  CHECK_EQ(mx_proc_events(port), 0);
  CHECK_EQ(mx_front_manager(), 0);
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "b", 2);
  int b = mx_proc_spawn(2, args, n + 2, 0);
  CHECK(b > 0);
  if (b <= 0) /* no B: no end of it to wait for */
    return t_done("k104");
  CHECK_EQ(mx_front_take(b), 0);
  int st = -1;
  for (;;) {
    struct mx_msg m;
    struct mx_event e;
    memset(&e, 0, sizeof e);
    if (mx_msg_receive(port, &e, sizeof e, &m) < 0 || m.from != 0)
      continue;
    if (e.type == MX_EVENT_END && e.proc == b) {
      st = e.status;
      break;
    }
  }
  CHECK_EQ(st, 4);
  CHECK(state_of(a) != MX_PROC_FRONT); /* the front free: A beside */
  mx_printf("k104: B (%d) ended with %d; A (%d) beside, silent for 8 s\n", b, st, a);
  mx_sleep_us(8000000);
  return t_done("k104");
}
