/* How fast a block device reads, below any file system: bdm's first device
   whose name starts with the argument ("usb": mxumass), its whole disk,
   read by its read function as a CD/DVD driver would: in 2048-byte sectors,
   requests of 1 to 64 of them, one after the other (sequential) and at places
   spread over the first GiB (random). Reads only. Run by probe/p50_iopstack.c
   after the device's modules:

     ... host:bdread.irx -- usb [seconds a size, default 2] [work]

   Prints, for each request size: KiB/s, the time of a request (average,
   least, most). With work (microseconds a KiB), it sleeps that long after
   each read, as a program that does something with the data, and KiB/s is
   over reads and work: does the device go on meanwhile? */

#include <irx.h>
#include <bdm.h>
#include <loadcore.h>
#include <stdio.h>
#include <sysclib.h>
#include <sysmem.h>
#include <thbase.h>
#include <thsemap.h>
#include <timrman.h>

IRX_ID("bdread_probe", 1, 0);

#define KB 1024u
/* the timer's ticks (36.864 MHz) in us */
#define US(t) ((u32)((u64)(t) * 1000u / 36864u))
#define MOST (128 * KB)

static int done;
static const char *want = "usb";
static u32 secs = 2, work;

/* the sum of a region read in requests of size: every size must give the
   same, so the reads came back in the right places (a cache inside the
   driver, say) */
#define CHECK (4096 * KB)
static int sum_of(struct block_device *bd, u8 *buf, u32 size, u32 *sum) {
  u32 count = size / bd->sectorSize, s = 0, k = 0;
  for (u32 at = 0; at < CHECK / bd->sectorSize; at += count) {
    u32 n = at + count > CHECK / bd->sectorSize ? CHECK / bd->sectorSize - at : count;
    if (bd->read(bd, 0x20000 + at, buf, (u16)n) != (int)n)
      return -1;
    for (u32 i = 0; i < n * bd->sectorSize; i += 4, k++)
      s += *(u32 *)(buf + i) * (k | 1);
  }
  *sum = s;
  return 0;
}

static void run(struct block_device *bd, int timer, u8 *buf) {
  static const u32 sizes[] = {2 * KB, 4 * KB, 8 * KB, 16 * KB, 32 * KB, 64 * KB, 128 * KB};
  u32 per = bd->sectorSize ? 2048 / bd->sectorSize : 4;
  u64 span = bd->sectorCount < (1u << 21) ? bd->sectorCount : (1u << 21); /* 1 GiB of 512 */
  printf("bdread: %s%u, %u bytes a sector, %u sectors\n", bd->name, bd->devNr, bd->sectorSize,
         (u32)bd->sectorCount);
  static const u32 check[] = {2 * KB, 6 * KB, 128 * KB, 2 * KB};
  u32 first = 0;
  for (u32 c = 0; c < sizeof check / sizeof *check; c++) {
    u32 sum;
    if (sum_of(bd, buf, check[c], &sum) < 0) {
      printf("bdread: check read failed\n");
      return;
    }
    if (c == 0)
      first = sum;
    printf("bdread: check %u KiB: %08x %s\n", check[c] / KB, sum, sum == first ? "ok" : "DIFFERENT");
  }
  for (int random = 0; random < 2; random++)
    for (u32 s = 0; s < sizeof sizes / sizeof *sizes; s++) {
      u32 count = sizes[s] / bd->sectorSize, n = 0, t_sum = 0, t_min = ~0u, t_max = 0;
      u32 lba = 0x10000, seed = 12345 + s;
      u32 t_end = secs * 36864000u, t_all = 0;
      while (t_all < t_end) {
        if (random) {
          seed = seed * 1103515245u + 12345u;
          lba = (u32)((seed >> 4) % (u32)(span - count)) / per * per;
        }
        u32 t0 = GetTimerCounter(timer);
        int r = bd->read(bd, lba, buf, (u16)count);
        u32 t = GetTimerCounter(timer) - t0;
        if (r < 0 || (r > 0 && (u32)r != count)) {
          printf("bdread: read %u at %u: %d\n", count, lba, r);
          return;
        }
        if (work)
          DelayThread((int)(work * (sizes[s] / KB)));
        u32 t_wall = GetTimerCounter(timer) - t0;
        t_sum += t, t_all += t_wall, n++;
        t_min = t < t_min ? t : t_min, t_max = t > t_max ? t : t_max;
        if (!random)
          lba += count;
      }
      u32 us = US(t_sum), wall = US(t_all);
      printf("bdread: %s %3u KiB: %4u KiB/s, %u reads, %u us a read (%u .. %u)\n", random ? "random" : "seq   ",
             sizes[s] / KB, (u32)((u64)n * sizes[s] / KB * 1000000u / (wall ? wall : 1)), n, us / n,
             US(t_min), US(t_max));
    }
}

static void worker(void *arg) {
  (void)arg;
  int timer = AllocHardTimer(1, 32, 1);
  u8 *buf = AllocSysMemory(0, MOST, 0);
  struct block_device *bds[16] = {0};
  if (timer < 0 || !buf) {
    printf("bdread: no timer or memory\n");
    SignalSema(done);
    ExitDeleteThread();
  }
  SetTimerMode(timer, 0);
  bdm_get_bd(bds, 16);
  struct block_device *bd = 0;
  for (int i = 0; i < 16 && !bd; i++)
    if (bds[i] && bds[i]->parNr == 0 && !strncmp(bds[i]->name, want, strlen(want)))
      bd = bds[i];
  if (!bd)
    printf("bdread: no %s device\n", want);
  else
    run(bd, timer, buf);
  FreeSysMemory(buf);
  FreeHardTimer(timer);
  SignalSema(done);
  ExitDeleteThread();
}

int _start(int argc, char **argv) {
  if (argc > 1)
    want = argv[1];
  if (argc > 2)
    secs = (u32)strtol(argv[2], 0, 10);
  if (argc > 3)
    work = (u32)strtol(argv[3], 0, 10);
  iop_sema_t s = {0, 0, 0, 1};
  iop_thread_t t = {TH_C, 0, worker, 0x1000, 0x40};
  done = CreateSema(&s);
  StartThread(CreateThread(&t), 0);
  WaitSema(done);
  return MODULE_NO_RESIDENT_END;
}
