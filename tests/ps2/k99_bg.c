/* A start in the background (kernel version 59, mx OS plan step 9, part 3b:
   mx_proc_spawn_bg).
     k99_bg.elf   (status 0 expected) this one (A) starts B in the
       background: A is in front again at once, B's main runs beside it from
       its first line (it tells A its state then), sends A ten counts 50 ms
       apart and ends with 6. */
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
  CHECK(mx__kernel && mx__kernel->version >= 59);
  int me = mx_proc_self();
  if (argc > 1 && !strcmp(argv[1], "b")) {
    u32 first = (u32)state_of(me) << 16 | 0xFFFF; /* its state at main's first line */
    int port = mx_port_find("k99");
    CHECK(port > 0);
    u32 r;
    CHECK(mx_msg_send(port, &first, sizeof first, &r, sizeof r) == (int)sizeof r);
    for (u32 i = 1; i <= 10; i++) {
      CHECK(mx_msg_send(port, &i, sizeof i, &r, sizeof r) == (int)sizeof r);
      mx_sleep_us(50000);
    }
    return t_fail ? 1 : 6;
  }
  int port = mx_port_create("k99");
  CHECK(port > 0);
  CHECK_EQ(mx_proc_events(port), 0);
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "b", 2);
  int b = mx_proc_spawn_bg(0, 2, args, n + 2, 0);
  CHECK(b > 0);
  int w = 0;
  for (; w < 200 && state_of(me) != MX_PROC_FRONT; w++)
    mx_sleep_us(10000);
  mx_printf("k99: A (%d) in front again after %d ms; B (%d) %d\n", me, w * 10, b, state_of(b));
  CHECK_EQ(state_of(me), MX_PROC_FRONT);
  u32 counts = 0, first = 0;
  int ended = 0, st = -1;
  while (!ended) {
    struct mx_msg m;
    union {
      struct mx_event e;
      u32 v;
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
    if ((u.v & 0xFFFF) == 0xFFFF)
      first = u.v >> 16;
    else
      counts++;
    CHECK_EQ(state_of(me), MX_PROC_FRONT);
    mx_msg_reply(id, &counts, sizeof counts);
  }
  mx_printf("k99: B's state at its main %u, %u counts, its end %d\n", first, counts, st);
  CHECK_EQ(first, MX_PROC_BESIDE);
  CHECK_EQ(counts, 10);
  CHECK_EQ(st, 6);
  return t_done("k99");
}
