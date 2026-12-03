/* mx OS plan step 4c: a process beside the one in front ends alone. A (libmxk
   without VM, its core at a run of its own) starts the other in front
   (spawn) and then ends, by returning (exit) or by a crash (crash): the
   other goes on. Started by mxlink:
     k47_sideend.elf exit host:vm32_side.elf     (status 0 expected)
     k47_sideend.elf crash host:vm32_side.elf    (status 0 expected)
   Before step 4c A's end ended the other. Since 2026-12-01 a run's status is
   its program's own (as a shell's $?), so this one (T) is the run's program:
   it starts A, and is told of A's end (3, or 255 for the crash) and then of
   the other's (0: A's orphan is T's child), by its event port. */
#include "t.h"
#include "tspawn.h"
#include <mx/kernel.h>
#include <mx/loader.h>
#include <mx/msg.h>
#include <mx/proc.h>
#include <mx/string.h>

MX_CORE_HEAP(512 << 10);

/* the next END on port: its process and status */
static void end_of(int port, int *proc, int *status) {
  for (;;) {
    struct mx_event e;
    struct mx_msg m;
    if (mx_msg_receive(port, &e, sizeof e, &m) < 0) {
      *proc = -1, *status = -1;
      return;
    }
    if (m.from == 0 && e.type == MX_EVENT_END) {
      *proc = e.proc, *status = e.status;
      return;
    }
  }
}

int main(int argc, char **argv) {
  if (argc < 3) {
    mx_printf("k47: usage: k47_sideend.elf exit|crash <program> [args]\n");
    return t_done("k47");
  }
  static char args[256];
  u32 n = 0;
  int inner = !strncmp(argv[1], "inner-", 6);
  if (!inner) {
    /* T: A is this ELF again, "inner-" before the mode */
    CHECK(mx__kernel && mx__kernel->version >= 55);
    u32 l = (u32)strlen(argv[0]) + 1;
    memcpy(args, argv[0], l);
    n = l;
    n += (u32)mx_snprintf(args + n, sizeof args - n, "inner-%s", argv[1]) + 1;
  }
  for (int i = 2; i < argc; i++) {
    u32 l = (u32)strlen(argv[i]) + 1;
    if (n + l > sizeof args)
      break;
    memcpy(args + n, argv[i], l);
    n += l;
  }
  if (!inner) {
    int port = mx_port_create("k47.events");
    CHECK(port >= 0);
    CHECK_EQ(mx_proc_events(port), 0);
    int a = t_spawn(argc, args, n, 0);
    CHECK(a > 0);
    int p1, s1, p2, s2;
    end_of(port, &p1, &s1);
    end_of(port, &p2, &s2);
    mx_printf("k47: A (%d) ended with %d, then %d with %d\n", p1, s1, p2, s2);
    CHECK_EQ(p1, a);
    CHECK_EQ(s1, strcmp(argv[1], "crash") ? 3 : 255);
    CHECK(p2 > 0 && p2 != a);
    CHECK_EQ(s2, 0);
    return t_done("k47");
  }
  /* in front first: T gives it the front after its spawn (kernel version
     63: a spawn runs beside), and only the one in front starts one */
  t_front_wait();
  int id = t_spawn(argc - 2, args, n, 0);
  mx_printf("k47: %s started as process %d; this one (%d) ends now: %s\n", argv[2], id,
            mx_proc_self(), argv[1]);
  if (id <= 0)
    return 1;
  if (!strcmp(argv[1], "inner-crash"))
    *(volatile u32 *)4 = 1; /* address 4: nothing there */
  return 3;
}
