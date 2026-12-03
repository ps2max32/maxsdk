/* A core's fast part as pages while its process is not in front (mx OS plan
   step 6, part 5): this program fills 256 KiB of its core's fast part
   (MX_FAST_BSS) and starts itself as a child in front, beside which it runs.
   The child touches more VM than there are frames, so the pager takes the
   oldest pages: the parent's fast part first, to the swap file. Meanwhile the
   parent reads its buffer again every half second (its pages come back by
   faults, beside), and once more when the child ended and its core is whole
   again where it was (since kernel version 61 after its claim of the free
   front). Needs a swap file.
     k94_coreout.elf     (status 0 expected; PCSX2: MXSWAPCFG="host:t.swp 64",
                          the PS2: HOSTSWAP="host:t.swp 64") */
#include "t.h"
#include "tspawn.h"
#include <mx/kernel.h>
#include <mx/loader.h>
#include <mx/proc.h>
#include <mx/string.h>
#include <mx/thread.h>
#include <mx/vm.h>

MX_CORE_HEAP(64 << 10);

#define N (64u << 10) /* words: 256 KiB */
static u32 fast_buf[N] MX_FAST_BSS;
static volatile u8 big[31u << 20]; /* VM: the program's .bss */

static u32 word(u32 i) { return i * 2654435761u ^ 0x5A5A1234u; }

static u32 check(void) {
  u32 bad = 0;
  for (u32 i = 0; i < N; i++)
    bad += fast_buf[i] != word(i);
  return bad;
}

static struct mx_proc_mem self_mem(void) {
  static struct mx_proc_mem m[9];
  struct mx_proc_mem r = {0};
  int n = mx_proc_memory(m, 9), me = mx_proc_self();
  for (int i = 0; i < n && i < 9; i++)
    if (m[i].id == me)
      r = m[i];
  return r;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "child")) {
    u32 sum = 0;
    for (u32 i = 0; i < sizeof big; i += 4096)
      big[i] = (u8)(i >> 12);
    for (u32 i = 0; i < sizeof big; i += 4096)
      sum += big[i];
    struct mx_vm_stats v;
    mx_vm_stats(&v);
    mx_printf("k94: child touched %u KiB (sum %u); %u frames, %u free\n", (u32)(sizeof big >> 10), sum,
              v.frames, v.free_frames);
    mx_sleep_us(1000000);
    return 5;
  }
  CHECK(mx__kernel && mx__kernel->version >= 53);
  for (u32 i = 0; i < N; i++)
    fast_buf[i] = word(i);
  static char args[256];
  u32 n = (u32)strlen(argv[0]) + 1;
  memcpy(args, argv[0], n);
  memcpy(args + n, "child", 6);
  int id = t_spawn(2, args, n + 6, 0);
  CHECK(id > 0);
  mx_sleep_us(200000);
  struct mx_proc_mem m = self_mem();
  mx_printf("k94: beside: core %u (fast %u) pinned %u paged %u\n", m.core, m.fast, m.pinned, m.paged);
  CHECK_EQ(m.fast, 0); /* its fast part is pages */
  u32 bad = 0, rounds = 0, least = ~0u;
  int st = -1;
  while (mx_proc_wait(id, &st, 1) == 0) {
    mx_sleep_us(500000);
    m = self_mem();
    least = m.paged < least ? m.paged : least;
    bad += check();
    rounds++;
  }
  CHECK_EQ(st, 5);
  struct mx_vm_stats v;
  mx_vm_stats(&v);
  mx_printf("k94: %u reads beside, %u words wrong; its fewest pages resident %u; swap ins %u outs %u\n",
            rounds, bad, least, v.swap_ins, v.swap_outs);
  CHECK_EQ(bad, 0);
  CHECK(rounds >= 1);
  /* the front free after its end (kernel version 61): this one claims it */
  CHECK_EQ(mx_front_claim(), 0);
  u32 after = check();
  m = self_mem();
  mx_printf("k94: in front again: %u words wrong; core %u (fast %u)\n", after, m.core, m.fast);
  CHECK_EQ(after, 0);
  CHECK(m.fast > 0);
  return t_done("k94");
}
