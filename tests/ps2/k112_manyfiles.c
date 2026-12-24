/* More files open at once than the IOP's ioman has (16 for everything on it):
   mxio closes there those that were used the longest ago and opens them again
   at their next use (iop/fs/mxio, park_one). This one opens its argument, a
   file on a drive, 24 times, reads it through each descriptor in turn at
   another place, three rounds, and compares
   each piece with one read through a descriptor of its own; a directory opens
   meanwhile too. Reads only.
     k112_manyfiles.elf usb0:/<file of 1 MiB or more>   (status 0 expected; on
     the PS2) */
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/timer.h>
#include "t.h"

#define N 24
#define PIECE 16384u
static u8 want[N][PIECE] MX_ALIGNED(64), got[PIECE] MX_ALIGNED(64);

int main(int argc, char **argv) {
  if (argc < 2) {
    mx_printf("k112: usage: k112_manyfiles.elf usb0:/<file>\n");
    return t_done("k112");
  }
  int fd = mx_fio_open(argv[1], MX_FIO_RDONLY), fds[N];
  CHECK(fd >= 0);
  int size = fd >= 0 ? mx_fio_lseek(fd, 0, MX_FIO_SEEK_END) : 0;
  CHECK(size >= (int)(N * PIECE));
  if (t_fail)
    return t_done("k112");
  u32 step = ((u32)size - PIECE) / N & ~63u;
  for (u32 i = 0; i < N; i++) {
    CHECK(mx_fio_lseek(fd, (int)(i * step), MX_FIO_SEEK_SET) == (int)(i * step));
    CHECK(mx_fio_read(fd, want[i], PIECE) == (int)PIECE);
  }
  mx_fio_close(fd);
  for (u32 i = 0; i < N; i++) {
    fds[i] = mx_fio_open(argv[1], MX_FIO_RDONLY);
    CHECK(fds[i] >= 0);
  }
  char dir[128];
  u32 n = (u32)strlen(argv[1]);
  while (n && argv[1][n - 1] != '/')
    n--;
  memcpy(dir, argv[1], n);
  dir[n] = 0;
  u32 t0 = mx_count(), bad = 0;
  for (u32 round = 0; round < 3 && !t_fail; round++)
    for (u32 i = 0; i < N; i++) {
      u32 at = (i + round) % N;
      if (round == 1)
        CHECK_EQ(mx_fio_lseek(fds[i], 0, MX_FIO_SEEK_END), size);
      mx_fio_lseek(fds[i], (int)(at * step), MX_FIO_SEEK_SET);
      CHECK_EQ(mx_fio_read(fds[i], got, PIECE), PIECE);
      bad += memcmp(got, want[at], PIECE) != 0;
    }
  mx_printf("k112: %u descriptors, 3 rounds: %u ms a read of %u KiB\n", N,
            (mx_count() - t0) / (MX_EE_HZ / 1000) / (3 * N), PIECE >> 10);
  CHECK_EQ(bad, 0);
  int d = mx_fio_dopen(dir);
  CHECK(d >= 0);
  if (d >= 0)
    mx_fio_dclose(d);
  for (u32 i = 0; i < N; i++)
    CHECK(mx_fio_close(fds[i]) >= 0);
  return t_done("k112");
}
