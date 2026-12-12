/* The same end for every process (kernel version 55, mx OS plan step 9,
   part 2): a process's end goes to its parent (MX_EVENT_END), by its id,
   whatever the parent does (here: it runs beside); one whose parent ended
   before it is the grandparent's child (mx_proc_info.parent); one beside
   can be ended by mx_proc_kill.
     k96_ends.elf tell     (status 0 expected) this one (A) starts B in
       front, which starts C in front and ends at once, beside it: A is
       told of B's end (4), C is A's child now, and A is told of C's end (5)
       and comes in front again (the front history: C's giver B is gone)
     k96_ends.elf kill     (status 0 expected) this one (T) starts A, which
       starts B in front and sleeps beside it; B ends A (mx_proc_kill of one
       beside), is T's child then, and ends: T is told of A's end (7) and
       then of B's (0; a run's status is its program's own, so T checks)
     k96_ends.elf zombie   (status 0 expected) zombies (kernel version 56, step 9, part 3):
       without an event port, children that ended stay in the table until
       this one has their status (mx_proc_wait); when it is full a start
       fails, and one mx_proc_wait makes room again
     k96_ends.elf told     (status 0 expected) with an event port, twelve
       children one after another: told of each end, the table never fills
     k96_ends.elf orphan   (status 3 expected) this one starts B in front and
       ends at once with status 3, beside it; B ends 300 ms later with 0: a
       host's run (the host link's service) ends at B's end, with this one's
       status, not B's
   On the PS2 the zombie test's parent starts the next child at once, while
   the kernel still cleans up after the last one: before version 56 that
   start went into the cleanup and the PS2 hung. */
#include "t.h"
#include "tspawn.h"
#include <mx/kernel.h>
#include <mx/msg.h>
#include <mx/proc.h>
#include <mx/string.h>
#include <mx/thread.h>

static struct mx_proc_info procs[8];

static int num(const char *s) {
  int n = 0;
  while (*s >= '0' && *s <= '9')
    n = n * 10 + (*s++ - '0');
  return n;
}

/* proc's entry: 1, or 0 if it is not there (ended) */
static int entry(int proc, struct mx_proc_info *out) {
  int n = mx_proc_list(procs, 8);
  for (int i = 0; i < n && i < 8; i++)
    if (procs[i].id == proc) {
      if (out)
        *out = procs[i];
      return 1;
    }
  return 0;
}

static int spawn(const char *self, const char *mode, int arg) {
  static char args[256];
  u32 n = (u32)strlen(self) + 1;
  memcpy(args, self, n);
  u32 m = (u32)strlen(mode) + 1;
  memcpy(args + n, mode, m);
  n += m;
  char num[12];
  mx_snprintf(num, sizeof num, "%d", arg);
  m = (u32)strlen(num) + 1;
  memcpy(args + n, num, m);
  n += m;
  return t_spawn(3, args, n, 0);
}

/* the next END on port: its process and status */
static void end_of(int port, int *proc, int *status) {
  for (;;) {
    struct mx_event e;
    struct mx_msg m;
    CHECK(mx_msg_receive(port, &e, sizeof e, &m) >= 0);
    if (m.from == 0 && e.type == MX_EVENT_END) {
      *proc = e.proc, *status = e.status;
      return;
    }
  }
}

int main(int argc, char **argv) {
  CHECK(mx__kernel && mx__kernel->version >= 55);
  int me = mx_proc_self();
  struct mx_proc_info self;
  CHECK(entry(me, &self));
  if (argc > 2 && !strcmp(argv[1], "middle")) {
    /* B: C in front, then its own end beside it. First in front itself:
       since kernel version 67 a spawn starts beside and its parent gives it
       the front after (a start from beside is refused) */
    t_front_wait();
    int c = spawn(argv[0], "leaf", me);
    CHECK(c > 0);
    mx_printf("k96: B (%d) started C (%d); B ends beside it\n", me, c);
    return 4;
  }
  if (argc > 2 && !strcmp(argv[1], "leaf")) {
    /* C: its parent B ends meanwhile; then A is its parent */
    int b = num(argv[2]);
    for (int w = 0; w < 300 && entry(b, 0); w++)
      mx_sleep_us(10000);
    CHECK(!entry(b, 0));
    CHECK(entry(me, &self));
    mx_printf("k96: C (%d): B ended; C's parent now %d\n", me, (int)self.parent);
    CHECK(self.parent > 0 && self.parent != b);
    return 5;
  }
  if (argc > 2 && !strcmp(argv[1], "killer")) {
    /* B: ends A, which runs beside it */
    int a = num(argv[2]);
    struct mx_proc_info pa;
    CHECK(entry(a, &pa));
    CHECK_EQ(self.parent, a);
    CHECK_EQ(mx_proc_kill(a, 7), 0);
    for (int w = 0; w < 300 && entry(a, 0); w++)
      mx_sleep_us(10000);
    CHECK(!entry(a, 0));
    CHECK(entry(me, &self));
    mx_printf("k96: B (%d) ended A (%d, beside); B's parent now %d (A's was %d)\n", me, a,
              (int)self.parent, (int)pa.parent);
    CHECK_EQ(self.parent, pa.parent);
    CHECK_EQ(mx_proc_kill(a, 7), -1); /* gone */
    return t_done("k96");
  }
  if (argc > 1 && !strcmp(argv[1], "victim")) {
    t_front_wait(); /* as B in middle: in front before its own start */
    int b = spawn(argv[0], "killer", me);
    CHECK(b > 0);
    for (;;) /* beside it, until B ends this one */
      mx_sleep_us(100000);
  }
  if (argc > 1 && !strcmp(argv[1], "kill")) {
    int port = mx_port_create("k96.events");
    CHECK(port >= 0);
    CHECK_EQ(mx_proc_events(port), 0);
    int a = spawn(argv[0], "victim", me);
    CHECK(a > 0);
    int p1, s1, p2, s2;
    end_of(port, &p1, &s1);
    end_of(port, &p2, &s2);
    mx_printf("k96: T (%d): A (%d) ended with %d, then %d with %d\n", me, p1, s1, p2, s2);
    CHECK_EQ(p1, a);
    CHECK_EQ(s1, 7);
    CHECK(p2 > 0 && p2 != a);
    CHECK_EQ(s2, 0);
    return t_done("k96");
  }
  if (argc > 2 && !strcmp(argv[1], "late")) {
    mx_sleep_us(300000);
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "orphan")) {
    CHECK(spawn(argv[0], "late", 0) > 0);
    return 3;
  }
  if (argc > 2 && !strcmp(argv[1], "quick"))
    return num(argv[2]); /* a child that ends at once */
  if (argc > 1 && !strcmp(argv[1], "zombie")) {
    CHECK(mx__kernel->version >= 56);
    int ids[16], n = 0;
    for (; n < 16; n++) {
      ids[n] = spawn(argv[0], "quick", 10 + n);
      if (ids[n] <= 0)
        break;
      for (int w = 0; w < 300 && entry(ids[n], 0); w++) /* its end, without asking its status */
        mx_sleep_us(10000);
    }
    mx_printf("k96: %d children started before the table was full\n", n);
    CHECK(n >= 2 && n < 16);
    /* the first one's status: room again */
    int st = -1;
    CHECK_EQ(mx_proc_wait(ids[0], &st, 1), 1);
    CHECK_EQ(st, 10);
    int again = spawn(argv[0], "quick", 99);
    CHECK(again > 0);
    CHECK_EQ(mx_proc_wait(again, &st, 0), 1);
    CHECK_EQ(st, 99);
    for (int i = 1; i < n; i++) {
      CHECK_EQ(mx_proc_wait(ids[i], &st, 1), 1);
      CHECK_EQ(st, 10 + i);
    }
    return t_done("k96");
  }
  if (argc > 1 && !strcmp(argv[1], "told")) {
    CHECK(mx__kernel->version >= 56);
    int port = mx_port_create("k96.events");
    CHECK(port >= 0);
    CHECK_EQ(mx_proc_events(port), 0);
    for (int i = 0; i < 12; i++) {
      int c = spawn(argv[0], "quick", 20 + i);
      CHECK(c > 0);
      int p, st;
      end_of(port, &p, &st);
      CHECK_EQ(p, c);
      CHECK_EQ(st, 20 + i);
    }
    mx_printf("k96: 12 children, each end told\n");
    return t_done("k96");
  }
  if (argc > 1 && !strcmp(argv[1], "tell")) {
    int port = mx_port_create("k96.events");
    CHECK(port >= 0);
    CHECK_EQ(mx_proc_events(port), 0);
    int b = spawn(argv[0], "middle", me);
    CHECK(b > 0);
    int p1, s1, p2, s2;
    end_of(port, &p1, &s1);
    mx_printf("k96: A (%d): the end of %d, status %d\n", me, p1, s1);
    end_of(port, &p2, &s2);
    mx_printf("k96: A (%d): the end of %d, status %d\n", me, p2, s2);
    CHECK_EQ(p1, b);
    CHECK_EQ(s1, 4);
    CHECK(p2 > 0 && p2 != b);
    CHECK_EQ(s2, 5);
    /* in front again */
    struct mx_proc_info f;
    CHECK(mx_proc_list(&f, 1) >= 1);
    CHECK_EQ(f.id, me);
    return t_done("k96");
  }
  mx_printf("k96: usage: k96_ends.elf tell|kill|zombie|told|orphan\n");
  return 1;
}
