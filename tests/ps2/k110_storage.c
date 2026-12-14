/* A storage device by name (kernel version 68: MMCE's mmce0:/mmce1: and
   MX4SIO's mx4sio0: on the SIO2, beside the memory cards): the device list,
   then the device's root listed; with "write" a test folder (<dev>/MXTEST)
   with files of 0 bytes to 1 MiB written, read back and compared, the speed
   printed, and all removed again. Nothing else on the device is written.
     k110_storage.elf                 the device list only     (status 0)
     k110_storage.elf mmce1:          the list, mmce1: there, its root
     k110_storage.elf mmce1: write    and the test folder
     k110_storage.elf mmce1: speed <file>   <file> (on the device, at least
                                      2 MiB) read with calls of 4 KiB to
                                      1 MiB: the speed of each (read only)
     k110_storage.elf mmce1: list <path>    a folder below the root
     k110_storage.elf mmce1: cat <path>     a small text file (2 KiB)
   The device is waited for at most 5 s (mxio looks once a second). */
#include <mx/dev.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/thread.h>
#include <mx/timer.h>
#include "t.h"

#define NF 5
static const u32 sizes[NF] = {0, 1, 4097, 100000, 1 << 20};
static u8 buf[1 << 20] MX_ALIGNED(64), got[1 << 20] MX_ALIGNED(64);
static char dev[16], dir[40];

static u8 pat(u32 file, u32 i) { return (u8)(i * 7 + file * 13 + (i >> 9)); }
static void name(char *to, u32 i) { mx_snprintf(to, 48, "%s/F%u.BIN", dir, i); }
static u32 ms_since(u32 t0) { return (mx_count() - t0) / (MX_EE_HZ / 1000); }
static u32 kbs(u32 bytes, u32 ms) { return ms ? bytes / ms * 1000 / 1024 : 0; }

static const char *kind(u32 k) {
  static const char *const n[] = {"?", "memory card", "USB", "MX4SIO", "HDD", "host", "MMCE"};
  return k < sizeof n / sizeof n[0] ? n[k] : "?";
}

/* the list printed; 1 when dev is in it */
static int list(int quiet) {
  struct mx_dev_info d[16];
  int n = mx_dev_list(d, 16), found = 0;
  for (int i = 0; i < n && i < 16; i++) {
    if (!quiet)
      mx_printf("k110: %-8s %-11s %s size %llu free %llu\n", d[i].name, kind(d[i].kind),
                d[i].present ? "there" : "gone", d[i].size, d[i].free);
    found |= dev[0] && d[i].present && !strcmp(d[i].name, dev);
  }
  return found;
}

static void check(u32 f, u32 n) {
  char p[48];
  name(p, f);
  int fd = mx_fio_open(p, MX_FIO_RDONLY);
  CHECK(fd >= 0);
  if (fd < 0)
    return;
  int size = mx_fio_lseek(fd, 0, MX_FIO_SEEK_END);
  mx_fio_lseek(fd, 0, MX_FIO_SEEK_SET);
  CHECK_EQ(size, n);
  memset(got, 0xAA, n);
  u32 t0 = mx_count();
  int r = n ? mx_fio_read(fd, got, n) : 0;
  u32 ms = ms_since(t0);
  mx_fio_close(fd);
  CHECK_EQ(r, n);
  u32 bad = 0;
  for (u32 i = 0; i < n; i++)
    bad += got[i] != pat(f, i);
  if (bad)
    mx_printf("k110: %s: %u bytes differ\n", p, bad);
  CHECK_EQ(bad, 0);
  if (n >= 100000)
    mx_printf("k110: %u bytes read in %u ms (%u KiB/s)\n", n, ms, kbs(n, ms));
}

static void clean(void) {
  char p[48];
  for (u32 i = 0; i < NF; i++) {
    name(p, i);
    mx_fio_remove(p);
  }
  mx_fio_rmdir(dir);
}

static void write_test(void) {
  char p[48];
  clean(); /* a run that ended early */
  CHECK_EQ(mx_fio_mkdir(dir, 0777), 0);
  for (u32 f = 0; f < NF; f++) {
    name(p, f);
    for (u32 i = 0; i < sizes[f]; i++)
      buf[i] = pat(f, i);
    u32 t0 = mx_count();
    int fd = mx_fio_open(p, MX_FIO_WRONLY | MX_FIO_CREAT | MX_FIO_TRUNC);
    CHECK(fd >= 0);
    if (fd < 0)
      continue;
    CHECK_EQ(mx_fio_write(fd, buf, sizes[f]), 0);
    CHECK(mx_fio_close(fd) >= 0);
    u32 ms = ms_since(t0);
    if (sizes[f] >= 100000)
      mx_printf("k110: %u bytes written in %u ms (%u KiB/s)\n", sizes[f], ms, kbs(sizes[f], ms));
  }
  for (u32 f = 0; f < NF; f++)
    check(f, sizes[f]);
  /* the folder lists its files */
  int d = mx_fio_dopen(dir);
  CHECK(d >= 0);
  u32 files = 0;
  char e[64];
  while (d >= 0 && mx_fio_dread(d, e, sizeof e, 0) > 0)
    files += e[0] != '.';
  if (d >= 0)
    mx_fio_dclose(d);
  CHECK_EQ(files, NF);
  clean();
  CHECK(mx_fio_dopen(dir) < 0);
}

int main(int argc, char **argv) {
  if (argc > 1)
    mx_snprintf(dev, sizeof dev, "%s", argv[1]);
  int found = list(0);
  for (int i = 0; dev[0] && !found && i < 10; i++) {
    mx_sleep_us(500000);
    found = list(1);
  }
  if (!dev[0])
    return t_done("k110");
  if (!found)
    list(0);
  CHECK(found);
  if (!found)
    return t_done("k110");
  /* the root */
  char root[20];
  mx_snprintf(root, sizeof root, "%s/", dev);
  int d = mx_fio_dopen(root);
  CHECK(d >= 0);
  char e[64];
  u32 size;
  for (int n = 0; d >= 0 && mx_fio_dread(d, e, sizeof e, &size) > 0;)
    if (n++ < 12)
      mx_printf("k110: %s%s (%u bytes)\n", root, e, size);
  if (d >= 0)
    mx_fio_dclose(d);
  if (argc > 3 && !strcmp(argv[2], "list")) {
    /* a folder below the root: <dev> list <path> */
    char p[96];
    mx_snprintf(p, sizeof p, "%s/%s", dev, argv[3]);
    d = mx_fio_dopen(p);
    CHECK(d >= 0);
    for (int n = 0; d >= 0 && mx_fio_dread(d, e, sizeof e, &size) > 0;)
      if (n++ < 40)
        mx_printf("k110: %s/%s (%u bytes)\n", p, e, size);
    if (d >= 0)
      mx_fio_dclose(d);
  }
  if (argc > 3 && !strcmp(argv[2], "cat")) {
    /* a small text file below the root: <dev> cat <path> (its first 2 KiB) */
    char p[96];
    static char text[2049];
    mx_snprintf(p, sizeof p, "%s/%s", dev, argv[3]);
    int fd = mx_fio_open(p, MX_FIO_RDONLY);
    CHECK(fd >= 0);
    int n = fd >= 0 ? mx_fio_read(fd, text, sizeof text - 1) : 0;
    if (fd >= 0)
      mx_fio_close(fd);
    text[n > 0 ? n : 0] = 0;
    mx_printf("k110: %s (%d bytes):\n%s\n", p, n, text);
  }
  if (argc > 3 && !strcmp(argv[2], "speed")) {
    char p[64];
    mx_snprintf(p, sizeof p, "%s/%s", dev, argv[3]);
    static const u32 chunk[] = {4096, 16384, 65536, 262144, 1 << 20};
    for (u32 c = 0; c < sizeof chunk / sizeof chunk[0]; c++) {
      int fd = mx_fio_open(p, MX_FIO_RDONLY);
      CHECK(fd >= 0);
      if (fd < 0)
        break;
      u32 t0 = mx_count(), done = 0;
      while (done < (2u << 20)) {
        int r = mx_fio_read(fd, buf, chunk[c]);
        if (r <= 0)
          break;
        done += (u32)r;
      }
      u32 ms = ms_since(t0);
      mx_fio_close(fd);
      CHECK_EQ(done, 2u << 20);
      mx_printf("k110: %s: calls of %u bytes: %u bytes in %u ms (%u KiB/s)\n", p, chunk[c], done, ms,
                kbs(done, ms));
    }
  }
  if (argc > 2 && !strcmp(argv[2], "write")) {
    mx_snprintf(dir, sizeof dir, "%s/MXTEST", dev);
    write_test();
  }
  return t_done("k110");
}
