/* A spawn runs beside, and a program takes the front when it opens the
   screen (kernel version 63, mx OS plan step 9, part 3c3: as a job takes its
   shell's terminal; with a manager only when it is given).
     k101_spawnfront.elf nomgr   (status 0 expected) A spawns B: B runs beside,
       A stays in front; B opens the screen (mx_gs_init) and has the front
       from A, its ancestor; after B's end A is in front again
     k101_spawnfront.elf mgr     (status 0 expected) A is the manager: B's
       screen waits (B beside, A in front) until A gives it the front
       (mx_front_take); after B's end the front is free and A claims it
   B tells A when its screen is open, then ends with A's command. */
#include "t.h"
#include <mx/gs.h>
#include <mx/kernel.h>
#include <mx/msg.h>
#include <mx/proc.h>
#include <mx/string.h>

enum { M_HELLO = 1, M_OPEN, C_EXIT };

static int state_of(int proc) {
  static struct mx_proc_info p[8];
  int n = mx_proc_list(p, 8);
  for (int i = 0; i < n && i < 8; i++)
    if (p[i].id == proc)
      return p[i].state;
  return 0;
}

#define FRONT_IS(f, o)                                                                     \
  do {                                                                                     \
    CHECK_EQ(state_of(f), MX_PROC_FRONT);                                                  \
    CHECK_EQ(state_of(o), MX_PROC_BESIDE);                                                 \
  } while (0)

/* B: a message to A */
static void tell(int ap, u32 what) {
  u32 r;
  CHECK(mx_msg_send(ap, &what, sizeof what, &r, sizeof r) == (int)sizeof r);
}

/* A: B's next message (or its end: 0x100 + status) */
static u32 from_b(int port, int b) {
  for (;;) {
    struct mx_msg m;
    union {
      u32 what;
      struct mx_event e;
    } u;
    memset(&u, 0, sizeof u);
    int id = mx_msg_receive(port, &u, sizeof u, &m);
    if (id < 0)
      return 0;
    if (m.from == 0 && u.e.type == MX_EVENT_END && u.e.proc == b)
      return 0x100 + (u32)u.e.status;
    if (m.from == b) {
      u32 r = 0;
      mx_msg_reply(id, &r, sizeof r);
      return u.what;
    }
  }
}

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 63);
  int me = mx_proc_self();
  if (argc > 1 && !strcmp(argv[1], "b")) {
    int port = mx_port_create("k101.b");
    CHECK(port > 0);
    int ap = mx_port_find("k101");
    tell(ap, M_HELLO);
    mx_gs_init(640, 448); /* the front: from A, or when A gives it */
    CHECK_EQ(state_of(me), MX_PROC_FRONT);
    tell(ap, M_OPEN);
    struct mx_msg m;
    u32 c = 0;
    int id = mx_msg_receive(port, &c, sizeof c, &m);
    if (id > 0)
      mx_msg_reply(id, &c, sizeof c);
    return t_fail ? 1 : 7;
  }
  int mgr = argc > 1 && !strcmp(argv[1], "mgr");
  int a = me;
  int port = mx_port_create("k101");
  CHECK(port > 0);
  CHECK_EQ(mx_proc_events(port), 0);
  if (mgr)
    CHECK_EQ(mx_front_manager(), 0);
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "b", 2);
  int b = mx_proc_spawn(2, args, n + 2, 0);
  CHECK(b > 0);
  CHECK_EQ(from_b(port, b), M_HELLO);
  if (mgr) {
    /* B's screen waits for the manager */
    mx_sleep_us(500000);
    FRONT_IS(a, b);
    CHECK_EQ(mx_front_take(b), 0);
  }
  CHECK_EQ(from_b(port, b), M_OPEN);
  FRONT_IS(b, a);
  int bp = mx_port_find("k101.b");
  CHECK(bp > 0);
  u32 c = C_EXIT, r;
  CHECK(mx_msg_send(bp, &c, sizeof c, &r, sizeof r) == (int)sizeof r);
  u32 end = from_b(port, b);
  mx_printf("k101: %s: A (%d), B (%d) ended with %d\n", mgr ? "manager" : "no manager", a, b,
            (int)end - 0x100);
  CHECK_EQ(end, 0x100 + 7);
  if (mgr) {
    /* the owner's end frees the front; the manager decides */
    CHECK_EQ(state_of(a), MX_PROC_BESIDE);
    CHECK_EQ(mx_front_claim(), 0);
  }
  CHECK_EQ(state_of(a), MX_PROC_FRONT);
  return t_done("k101");
}
