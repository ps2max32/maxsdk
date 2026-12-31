/* Run on a provisioned test card. Never log seed or generator output. */
#include <mx/debug.h>
#include <mx/sif.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int early;
__attribute__((constructor(200))) static void check_early(void) {
  unsigned char b;
  early = getentropy(&b, 1) == 0;
}

int main(void) {
  unsigned char a[257], b[256];
  if (!early || getentropy(a, 0) || getentropy(a, 256) || getentropy(b, 256) ||
      !memcmp(a, b, 256))
    return 1;
  errno = 0;
  if (getentropy(a, 257) != -1 || errno != EIO)
    return 2;
  arc4random_buf(a, sizeof a);
  if (!memcmp(a, b, 256))
    return 3;
  const char *test_lock = "mc0:/MXRNG/testlock";
  if (mx_fio_mkdir(test_lock, 0777) < 0)
    return 4;
  int second = mx_fio_mkdir(test_lock, 0777);
  if (mx_fio_rmdir(test_lock) < 0 || second >= 0)
    return 5;

  const char *paths[] = {"mc0:/MXRNG/A", "mc0:/MXRNG/B"};
  unsigned active = 0;
  for (int i = 0; i < 2; ++i) {
    uint64_t header[2];
    int fd = mx_fio_open(paths[i], MX_FIO_RDONLY);
    if (fd < 0)
      return 6;
    int n = mx_fio_read(fd, header, sizeof header);
    if (mx_fio_close(fd) < 0 || n != sizeof header)
      return 7;
    if (header[1]) {
      ++active;
      mx_printf("ENTROPY generation %u in slot %d\n", (unsigned)header[1], i);
    }
  }
  if (active != 1)
    return 8;
  mx_printf("ENTROPY PASS: constructor, 0/1/256/257 bytes and arc4random\n");
  return 0;
}
