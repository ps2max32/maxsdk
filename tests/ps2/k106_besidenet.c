/* An IOP call of a process beside the front, with a client of its own
   (kernel version 64): the SIF handler writes an answer from the front's
   address space. Before, a program's client was named by its own address,
   so a process beside never saw its answer (mx_net_init of a shell's
   downloader hung) and the front's memory at that address was written.
   This program (A) stays in front, starts itself as B beside (no front
   given), and waits for B's end: B opens a UDP socket (mx_net_init binds
   mxsock with net.c's own client), closes it and ends with 5. A never makes
   such a call: its copy of that client must stay untouched.
     k106_besidenet.elf     (status 0 expected; on the PS2, with the network) */
#include "t.h"
#include <mx/kernel.h>
#include <mx/net.h>
#include <mx/proc.h>
#include <mx/string.h>
#include <mx/thread.h>

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 64);
  if (argc > 1 && !strcmp(argv[1], "b")) {
    int s = mx_net_socket(MX_NET_UDP);
    mx_printf("k106: B beside: socket %d\n", s);
    if (s < 0)
      return 9;
    mx_net_close(s);
    return 5;
  }
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "b", 2);
  int b = mx_proc_spawn(2, args, n + 2, 0); /* beside: no front given */
  CHECK(b > 0);
  if (b <= 0)
    return t_done("k106");
  int st = -1, waited = 0;
  while (mx_proc_wait(b, &st, 1) != 1) {
    if (++waited > 200) { /* 10 s */
      mx_printf("k106: B did not end within 10 s (its IOP call beside the front)\n");
      mx_proc_kill(b, 1);
      mx_proc_wait(b, &st, 0);
      st = -1;
      break;
    }
    mx_sleep_us(50000);
  }
  mx_printf("k106: B (%d) beside ended with %d\n", b, st);
  CHECK(st == 5 || st == 9); /* 9: a PS2 without a network */
  return t_done("k106");
}
