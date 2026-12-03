/* Tests that start a program in front: since kernel version 63 (mx OS plan
   step 9, part 3c3) mx_proc_spawn starts it beside, and the caller, in
   front, gives it the front, as a shell (the manager) does. */
#ifndef TSPAWN_H
#define TSPAWN_H

#include <mx/proc.h>

static inline int t_spawn(int argc, const char *args, u32 len, const char *swap) {
  int id = mx_proc_spawn(argc, args, len, swap);
  if (id > 0)
    mx_front_give(id);
  return id;
}
static inline int t_spawn_in(const char *dir, int argc, const char *args, u32 len, const char *swap) {
  int id = mx_proc_spawn_in(dir, argc, args, len, swap);
  if (id > 0)
    mx_front_give(id);
  return id;
}

/* the child: until its parent gave it the front (at most 3 s) */
static inline void t_front_wait(void) {
  static struct mx_proc_info p[8];
  int me = mx_proc_self();
  for (int t = 0; t < 300; t++) {
    int n = mx_proc_list(p, 8);
    for (int i = 0; i < n && i < 8; i++)
      if (p[i].id == me && p[i].state == MX_PROC_FRONT)
        return;
    mx_sleep_us(10000);
  }
}

#endif
