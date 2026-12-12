/* How fast a program reads a file from USB mass storage under the kernel
   (mx_fio on the kernel's mxio, bdm, mxumass, usbd): the whole file, in
   reads of each size, timed. Reads only. An MXOS program.

     p49_usbread <file> [MiB]
     p49_usbread <directory>/      lists it (names, sizes)

   Reads at most MiB of it (default 8) for each size; prints KiB/s. */

#include <mx/mx.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/timer.h>

#define KB 1024u

static u8 buf[1024 * KB] MX_ALIGNED(64);

static u32 number(const char *s) {
  u32 n = 0;
  while (*s >= '0' && *s <= '9')
    n = n * 10 + (u32)(*s++ - '0');
  return n;
}

int main(int argc, char **argv) {
  static const u32 sizes[] = {4 * KB, 16 * KB, 64 * KB, 256 * KB, 1024 * KB};
  if (argc < 2) {
    MX_TEST_END(64);
    return 64;
  }
  u32 len = 0;
  while (argv[1][len])
    len++;
  if (len && argv[1][len - 1] == '/') {
    int d = mx_fio_dopen(argv[1]);
    char name[256];
    u32 size;
    while (d >= 0 && mx_fio_dread(d, name, sizeof name, &size) > 0)
      mx_printf("p49: %10u %s\n", size, name);
    if (d >= 0)
      mx_fio_dclose(d);
    MX_TEST_END(d < 0);
    return d < 0;
  }
  u32 most = (argc > 2 ? number(argv[2]) : 8) * 1024 * KB;
  memset(buf, 0, sizeof buf); /* its pages there before the timing */
  int bad = 0;
  for (u32 s = 0; s < sizeof sizes / sizeof *sizes; s++) {
    int fd = mx_fio_open(argv[1], MX_FIO_RDONLY);
    if (fd < 0) {
      mx_printf("p49: %s: %d\n", argv[1], fd);
      MX_TEST_END(3);
      return 3;
    }
    u32 total = 0, calls = 0, t0 = mx_count();
    while (total < most) {
      u32 n = most - total < sizes[s] ? most - total : sizes[s];
      int r = mx_fio_read(fd, buf, n);
      if (r < 0) {
        mx_printf("p49: read %u at %u: %d\n", n, total, r);
        bad = 1;
        break;
      }
      total += (u32)r, calls++;
      if ((u32)r < n)
        break;
    }
    u32 us = (mx_count() - t0) / (MX_EE_HZ / 1000000);
    mx_fio_close(fd);
    if (!us)
      us = 1;
    mx_printf("p49: %4u KiB reads: %u KiB in %u ms: %u KiB/s, %u us a read\n", sizes[s] / KB, total / KB,
              us / 1000, (u32)((u64)total * 1000000 / KB / us), us / (calls ? calls : 1));
  }
  MX_TEST_END(bad);
  return bad;
}
