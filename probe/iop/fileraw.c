/* What the file system driver gives to one read on the IOP, by size of the read:
   the test file of package-games.sh (each 32-bit word its own byte offset), by
   ioman, as mxio's reads do. Reads only. Run by probe/p31_usbfile.c, as the
   last module, or with a file as its argument (probe/p25_iop.c, under the
   kernel too): that file, its contents not checked. */

#include <irx.h>
#include <intrman.h>
#include <loadcore.h>
#include <stdio.h>
#include <thbase.h>
#include <timrman.h>
#include <ioman.h>
#include <sysclib.h>
#include <sysmem.h>
#include <thsemap.h>

IRX_ID("fileraw_probe", 1, 0);

#define KB 1024u
#define BYTES (2048 * KB)
#define TICKS_MS 36864u

static int done;
static const char *path = "usb0:/PS2MAX/test/pattern.bin";
static int check = 1;
static int skip_fa = -1; /* "skip=N": the bulk EDs of USB address N skipped while reading */

/* The OHCI's bulk list (HcBulkHeadED): each ED's address, endpoint,
   direction, max packet, and whether TDs wait on it. With skip, set or clear
   the sKip bit of those of address skip_fa (OHCI: the HC passes them by). */
#define OHCI ((volatile u32 *)0xBF801600)
static void bulk_list(int skip) {
  u32 ed = OHCI[10] & ~15u;
  for (int n = 0; ed && n < 16; n++) {
    volatile u32 *e = (volatile u32 *)(0xA0000000u | ed);
    u32 d0 = e[0], fa = d0 & 0x7f;
    if (skip >= 0 && (int)fa == skip_fa)
      e[0] = skip ? d0 | 1u << 14 : d0 & ~(1u << 14);
    printf("fileraw: bulk ED %x: address %u endpoint %u dir %u mps %u skip %u, TDs %s\n", ed, fa, d0 >> 7 & 15,
           d0 >> 11 & 3, d0 >> 16 & 0x7ff, e[0] >> 14 & 1, (e[2] & ~15u) != (e[1] & ~15u) ? "waiting" : "none");
    ed = e[3] & ~15u;
  }
}

static void worker(void *arg) {
  (void)arg;
  static const u32 sizes[] = {16 * KB, 32 * KB, 64 * KB, 128 * KB};
  int timer = AllocHardTimer(1, 32, 1);
  u32 *buf = AllocSysMemory(0, 128 * KB, 0);
  printf("fileraw: %s\n", path);
  bulk_list(-1);

  if (timer < 0 || !buf) {
    SignalSema(done);
    ExitDeleteThread();
  }
  SetTimerMode(timer, 0);
  printf("fileraw: IOP memory free %u KiB, largest block %u KiB (buffer of 128 KiB taken)\n",
         QueryTotalFreeMemSize() / KB, QueryMaxFreeMemSize() / KB);
  for (u32 s = 0; s < 4; s++) {
    int fd = open(path, 1);
    u32 at = 0, wrong = 0, t = 0;
    if (fd < 0) {
      printf("fileraw: open %d\n", fd);
      break;
    }
    while (at < BYTES) {
      u32 t0 = (u32)GetTimerCounter(timer);
      int got = read(fd, buf, (int)sizes[s]);
      t += (u32)GetTimerCounter(timer) - t0;
      if (got != (int)sizes[s]) {
        printf("fileraw: read %d\n", got);
        break;
      }
      for (u32 i = 0; check && i < sizes[s] / 4; i++)
        wrong += buf[i] != at + i * 4;
      at += sizes[s];
    }
    close(fd);
    if (skip_fa >= 0 && s == 1) { /* 16 and 32 KiB as they are, 64 and 128 with skip */
      bulk_list(1);
    }
    u32 ms = t / TICKS_MS + 1;
    printf("fileraw: %u KiB a read: %u KiB/s, wrong words %u\n", sizes[s] / KB, at / KB * 1000u / ms,
           wrong);
  }
  if (skip_fa >= 0)
    bulk_list(0);
  SignalSema(done);
  ExitDeleteThread();
}

/* the file system needs more stack than the thread that starts modules has */
int _start(int argc, char **argv) {
  if (argc > 1)
    path = argv[1], check = 0;
  if (argc > 2 && !strncmp(argv[2], "skip=", 5))
    skip_fa = (int)strtol(argv[2] + 5, 0, 10);
  iop_sema_t s = {0, 0, 0, 1};
  iop_thread_t t = {TH_C, 0, worker, 0x4000, 0x40};

  done = CreateSema(&s);
  StartThread(CreateThread(&t), 0);
  WaitSema(done);
  return MODULE_RESIDENT_END;
}
