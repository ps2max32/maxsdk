/* The home button is the manager's event (kernel version 64, mx OS plan step
   9, part 3c3): this program (A) is the front's manager and starts itself as
   B, given the front. B calls the kernel's home run at its frame boundary as
   maxsdk's frame code does at a press (mx__home_poll): A gets MX_EVENT_HOME
   for B, takes the front (B waits at its frame boundary, beside), gives it
   back (mx_front_take), and B goes on, then ends with 5.
     k102_homemgr.elf     (status 0 expected) */
#include "t.h"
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
  int me = mx_proc_self();
  if (argc > 1 && !strcmp(argv[1], "b")) {
    for (int t = 0; t < 300 && state_of(me) != MX_PROC_FRONT; t++)
      mx_sleep_us(10000);
    CHECK_EQ(state_of(me), MX_PROC_FRONT);
    mx_sleep_us(100000);
    u32 t0 = mx_count();
    int end = mx__kernel->home_run(~0u, 1); /* the press, at a frame boundary */
    u32 ms = (mx_count() - t0) / (MX_EE_HZ / 1000);
    mx_printf("k102: B back from the home button after %u ms (%d)\n", ms, end);
    CHECK_EQ(end, 0);
    CHECK_EQ(state_of(me), MX_PROC_FRONT);
    CHECK(ms >= 150); /* it waited while A had the front */
    return t_fail ? 1 : 5;
  }
  int a = me;
  int port = mx_port_create("k102");
  CHECK(port > 0);
  CHECK_EQ(mx_proc_events(port), 0);
  CHECK_EQ(mx_front_manager(), 0);
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "b", 2);
  int b = mx_proc_spawn(2, args, n + 2, 0);
  CHECK(b > 0);
  CHECK_EQ(mx_front_take(b), 0);
  int homes = 0, st = -1;
  for (;;) {
    struct mx_msg m;
    struct mx_event e;
    memset(&e, 0, sizeof e);
    if (mx_msg_receive(port, &e, sizeof e, &m) < 0 || m.from != 0)
      continue;
    if (e.type == MX_EVENT_HOME && e.proc == b) {
      homes++;
      CHECK_EQ(state_of(b), MX_PROC_FRONT); /* the manager decides */
      CHECK_EQ(mx_front_take(a), 0);
      CHECK_EQ(state_of(a), MX_PROC_FRONT);
      CHECK_EQ(state_of(b), MX_PROC_BESIDE);
      mx_sleep_us(200000);
      CHECK_EQ(state_of(b), MX_PROC_BESIDE); /* waits at its frame boundary */
      CHECK_EQ(mx_front_take(b), 0);
    } else if (e.type == MX_EVENT_END && e.proc == b) {
      st = e.status;
      break;
    }
  }
  mx_printf("k102: A (%d) the manager, B (%d): %d home events, B ended with %d\n", a, b, homes, st);
  CHECK_EQ(homes, 1);
  CHECK_EQ(st, 5);
  CHECK_EQ(mx_front_claim(), 0); /* the front free after B's end: the manager's */
  CHECK_EQ(state_of(a), MX_PROC_FRONT);
  return t_done("k102");
}
