/* The front given, the giver going on beside (kernel version 58, mx OS plan
   step 9, part 3b: mx_front_give, as Linux's DRM master given up).
     k98_give.elf   (status 0 expected) this one (A) starts B in front; B
       gives the front back to A and goes on beside it: for a second it sends
       A its count every 50 ms, then ends with 5. A is in front again, B
       beside; A gets B's messages while it waits for them (B runs), then
       B's end. One beside cannot give the front, nor the one in front to
       itself. */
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
  CHECK(mx__kernel && mx__kernel->version >= 58);
  int me = mx_proc_self();
  if (argc > 2 && !strcmp(argv[1], "b")) {
    int a = 0;
    for (const char *c = argv[2]; *c >= '0' && *c <= '9'; c++)
      a = a * 10 + (*c - '0');
    /* it runs beside from its start (kernel version 66: the threads of all
       processes by their priority alone): in front once A gave it that */
    t_front_wait();
    CHECK_EQ(state_of(me), MX_PROC_FRONT);
    CHECK_EQ(mx_front_give(a), 0);
    /* beside now, running */
    CHECK_EQ(state_of(me), MX_PROC_BESIDE);
    CHECK_EQ(state_of(a), MX_PROC_FRONT);
    CHECK_EQ(mx_front_give(a), -1); /* not in front */
    int port = mx_port_find("k98");
    CHECK(port > 0);
    for (u32 i = 1; i <= 20; i++) {
      u32 r;
      CHECK(mx_msg_send(port, &i, sizeof i, &r, sizeof r) == (int)sizeof r);
      mx_sleep_us(50000);
    }
    mx_printf("k98: B (%d) sent 20 counts beside A (%d)\n", me, a);
    return t_fail ? 1 : 5;
  }
  int port = mx_port_create("k98");
  CHECK(port > 0);
  CHECK_EQ(mx_proc_events(port), 0);
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "b", 2);
  n += 2;
  n += (u32)mx_snprintf(args + n, sizeof args - n, "%d", me) + 1;
  int b = t_spawn(3, args, n, 0);
  CHECK(b > 0);
  /* B gives the front back: then this one is in front, B beside */
  u32 counts = 0, last = 0;
  int ended = 0, st = -1;
  while (!ended) {
    struct mx_msg m;
    union {
      struct mx_event e;
      u32 count;
    } u;
    int id = mx_msg_receive(port, &u, sizeof u, &m);
    CHECK(id >= 0);
    if (id < 0)
      break;
    if (m.from == 0) {
      if (u.e.type == MX_EVENT_END && u.e.proc == b)
        ended = 1, st = u.e.status;
      continue;
    }
    if (counts == 0) {
      CHECK_EQ(state_of(me), MX_PROC_FRONT);
      CHECK_EQ(state_of(b), MX_PROC_BESIDE);
      CHECK_EQ(mx_front_give(me), -1); /* to itself */
    }
    counts++, last = u.count;
    mx_msg_reply(id, &counts, sizeof counts);
  }
  mx_printf("k98: A (%d) in front got %u counts (the last %u) from B (%d), then its end: %d\n", me,
            counts, last, b, st);
  CHECK_EQ(counts, 20);
  CHECK_EQ(last, 20);
  CHECK_EQ(st, 5);
  CHECK_EQ(state_of(me), MX_PROC_FRONT);
  return t_done("k98");
}
