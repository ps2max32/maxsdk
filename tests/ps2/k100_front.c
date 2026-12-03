/* The front's manager, and the front taken, claimed and given up (kernel
   version 60, mx OS plan step 9, part 3b: as Linux's logind and compositor;
   the one that loses the front goes on beside).
     k100_front.elf mgr     (status 0 expected) this one (A) is the manager:
       it starts B (in front), takes the front for itself and gives it to B
       (mx_front_take); B gives it up (to the manager); B, not the manager,
       can neither claim the front nor become the manager; A gives B the
       front (mx_front_give) and claims it back
     k100_front.elf nomgr   (status 0 expected) no manager: A, B's parent,
       claims the front from B; B cannot (not A's ancestor) and cannot give
       it up (not in front); after A gave B the front, B gives it up: the
       front is free (kernel version 61), and A claims it
   B serves A's commands on its port, its result and both states back. */
#include "t.h"
#include "tspawn.h"
#include <mx/kernel.h>
#include <mx/msg.h>
#include <mx/proc.h>
#include <mx/string.h>

enum { C_RELEASE = 1, C_CLAIM, C_MANAGER, C_EXIT };

static int state_of(int proc) {
  static struct mx_proc_info p[8];
  int n = mx_proc_list(p, 8);
  for (int i = 0; i < n && i < 8; i++)
    if (p[i].id == proc)
      return p[i].state;
  return 0;
}

static int b_port, a, b;

/* a command to B: its result */
static int cmd(int c) {
  s32 r[2] = {-9, 0};
  CHECK(mx_msg_send(b_port, &c, sizeof c, r, sizeof r) == (int)sizeof r);
  return r[0];
}

#define FRONT_IS(f, o)                                                                     \
  do {                                                                                     \
    CHECK_EQ(state_of(f), MX_PROC_FRONT);                                                  \
    CHECK_EQ(state_of(o), MX_PROC_BESIDE);                                                 \
  } while (0)

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 61);
  int me = mx_proc_self();
  if (argc > 1 && !strcmp(argv[1], "b")) {
    int port = mx_port_create("k100.b");
    CHECK(port > 0);
    int ap = mx_port_find("k100");
    u32 hello = 1, r;
    CHECK(mx_msg_send(ap, &hello, sizeof hello, &r, sizeof r) == (int)sizeof r);
    for (;;) {
      struct mx_msg m;
      int c = 0;
      int id = mx_msg_receive(port, &c, sizeof c, &m);
      if (id < 0)
        return 1;
      s32 res[2] = {-9, 0};
      res[0] = c == C_RELEASE ? mx_front_release()
               : c == C_CLAIM ? mx_front_claim()
               : c == C_MANAGER ? mx_front_manager()
                                : 0;
      res[1] = state_of(me);
      mx_msg_reply(id, res, sizeof res);
      if (c == C_EXIT)
        return t_fail ? 1 : 7;
    }
  }
  int mgr = argc > 1 && !strcmp(argv[1], "mgr");
  a = me;
  int port = mx_port_create("k100");
  CHECK(port > 0);
  CHECK_EQ(mx_proc_events(port), 0);
  if (mgr) {
    CHECK_EQ(mx_front_manager(), 0);
    CHECK_EQ(mx_front_manager(), 0); /* already */
  }
  static char args[64];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "b", 2);
  b = t_spawn(2, args, n + 2, 0);
  CHECK(b > 0);
  /* B's hello: its port is there */
  {
    struct mx_msg m;
    u32 h, r = 0;
    int id = mx_msg_receive(port, &h, sizeof h, &m);
    CHECK(id > 0 && m.from == b);
    mx_msg_reply(id, &r, sizeof r);
  }
  b_port = mx_port_find("k100.b");
  CHECK(b_port > 0);
  FRONT_IS(b, a);
  if (mgr) {
    CHECK_EQ(mx_front_take(a), 0);
    FRONT_IS(a, b);
    CHECK_EQ(mx_front_take(b), 0);
    FRONT_IS(b, a);
    CHECK_EQ(cmd(C_RELEASE), 0); /* to the manager */
    FRONT_IS(a, b);
    CHECK_EQ(cmd(C_CLAIM), -1);   /* not the manager */
    CHECK_EQ(cmd(C_MANAGER), -1); /* A is */
    CHECK_EQ(mx_front_give(b), 0);
    FRONT_IS(b, a);
    CHECK_EQ(mx_front_claim(), 0); /* the manager */
    FRONT_IS(a, b);
  } else {
    CHECK_EQ(mx_front_take(a), -1); /* no manager */
    CHECK_EQ(mx_front_claim(), 0);  /* B's ancestor */
    FRONT_IS(a, b);
    CHECK_EQ(cmd(C_CLAIM), -1);   /* not A's ancestor */
    CHECK_EQ(cmd(C_RELEASE), -1); /* not in front */
    CHECK_EQ(mx_front_give(b), 0);
    FRONT_IS(b, a);
    CHECK_EQ(cmd(C_RELEASE), 0); /* the front free (kernel version 61) */
    CHECK_EQ(state_of(b), MX_PROC_BESIDE);
    CHECK_EQ(state_of(a), MX_PROC_BESIDE);
    CHECK_EQ(mx_front_claim(), 0); /* a free front: anyone's */
    FRONT_IS(a, b);
  }
  CHECK_EQ(cmd(C_EXIT), 0);
  int st = -1;
  for (;;) {
    struct mx_msg m;
    struct mx_event e;
    if (mx_msg_receive(port, &e, sizeof e, &m) < 0)
      break;
    if (m.from == 0 && e.type == MX_EVENT_END && e.proc == b) {
      st = e.status;
      break;
    }
  }
  mx_printf("k100: %s: A (%d), B (%d) ended with %d\n", mgr ? "manager" : "no manager", a, b, st);
  CHECK_EQ(st, 7);
  CHECK_EQ(state_of(a), MX_PROC_FRONT);
  return t_done("k100");
}
