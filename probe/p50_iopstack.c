/* Loads IOP modules one after the other, for a stack put together to try it
   (USB mass storage with another file system driver, say) on a PS2 that has
   none of them yet: the standalone mxlink. A module's arguments follow it
   after a "--" each:

     p50_iopstack mc0:/MXOS/usbd.irx mc0:/MXOS/bdm.irx host:bdmfs_fatfs.irx \
                  mc0:/MXOS/mxumass.irx host:fileraw.irx -- usb0:/file

   Waits 3 s before the last module (the device found and mounted). The
   program's end resets the IOP. */

#include <mx/iop.h>
#include <mx/mx.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/thread.h>

static u8 irx[256 * 1024] MX_ALIGNED(64);

static int load(const char *path, const char *args, u32 len, int *res) {
  int fd = mx_fio_open(path, MX_FIO_RDONLY);
  if (fd < 0)
    return fd;
  int n = mx_fio_read(fd, irx, sizeof irx);
  mx_fio_close(fd);
  return n <= 0 ? -1 : mx_iop_load_module_buffer(irx, (u32)n, args, len, res);
}

int main(int argc, char **argv) {
  if (mx_sif_init() < 0) {
    MX_TEST_END(1);
    return 1;
  }
  int bad = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--"))
      continue;
    /* its arguments: up to the next "--" or module */
    char args[256];
    u32 len = 0;
    int j = i + 1;
    if (j < argc && !strcmp(argv[j], "--"))
      for (j++; j < argc && strcmp(argv[j], "--"); j++) {
        u32 l = (u32)strlen(argv[j]) + 1;
        if (len + l > sizeof args)
          break;
        memcpy(args + len, argv[j], l);
        len += l;
      }
    int last = 1;
    for (int k = j; k < argc; k++)
      if (strcmp(argv[k], "--"))
        last = 0;
    if (last)
      mx_sleep_us(3000000);
    int res = 0, id = load(argv[i], len ? args : 0, len, &res);
    mx_printf("p50: %s: id %d, result %d\n", argv[i], id, res);
    if (id < 0)
      bad = 1;
    i = j - 1;
  }
  MX_TEST_END(bad);
  return bad;
}
