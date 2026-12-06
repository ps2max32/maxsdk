/* Probe: MPEG-4 part 2 video through <mx/mpeg.h> (m4v.c), no display.

     p45_m4dec.elf host:<clip.m4v> [pictures, 0: all] [dump every n] [out]

   Decodes the elementary stream from memory with mx_mpeg_refs, the time a
   VOP by type, and every n-th picture given out (in the order of display)
   written to host:<out> (default host:p45.vpic) as its frame in columns
   (<mx/vpic.h>), for a comparison on the PC with ffmpeg's pictures. */

#include <mx/ipu.h>
#include <mx/mem.h>
#include <mx/mpeg.h>
#include <mx/mx.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/timer.h>
#include <mx/vpic.h>

static u32 num(const char *s) {
  u32 n = 0;
  for (; *s >= '0' && *s <= '9'; s++)
    n = n * 10 + (u32)(*s - '0');
  return n;
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "host:clip.m4v";
  u32 max = argc > 2 ? num(argv[2]) : 0, every = argc > 3 ? num(argv[3]) : 0;
  const char *outp = argc > 4 ? argv[4] : "host:p45.vpic";
  int fd = mx_fio_open(path, MX_FIO_RDONLY);
  if (fd < 0 || mx_ipu_init() < 0) {
    mx_printf("p45: cannot open %s\n", path);
    MX_TEST_END(1);
    return 1;
  }
  u32 size = (u32)mx_fio_lseek(fd, 0, MX_FIO_SEEK_END);
  mx_fio_lseek(fd, 0, MX_FIO_SEEK_SET);
  u8 *buf = mx_dma_alloc(size + 64 + MX_MPEG_AHEAD);
  if (!buf || mx_fio_read(fd, buf, size) != (int)size) {
    mx_printf("p45: no memory, or the file not read\n");
    MX_TEST_END(1);
    return 1;
  }
  mx_fio_close(fd);
  /* the end: visual_object_sequence_end_code, then zeros */
  memset(buf + size, 0, 64 + MX_MPEG_AHEAD);
  buf[size + 2] = 1, buf[size + 3] = 0xB1;
  u32 total = size + 4 + MX_MPEG_AHEAD;
  mx_dcache_writeback(buf, total);

  static struct mx_mpeg m;
  mx_mpeg_init(&m, 0);
  u32 pos = 0;
  int r = mx_mpeg_headers(&m, buf, total, &pos);
  if (r != MX_MPEG_PICTURE || !m.m4) {
    mx_printf("p45: no MPEG-4 VOP found (%d)\n", r);
    MX_TEST_END(1);
    return 1;
  }
  u32 fbytes = MX_VPIC_BYTES(m.mbw, m.mbh);
  void *frames = mx_dma_alloc(MX_MPEG_REF_BYTES(m.mbw, m.mbh, MX_MPEG_FRAMES));
  if (!frames) {
    mx_printf("p45: no memory for the frames\n");
    MX_TEST_END(1);
    return 1;
  }
  mx_mpeg_refs(&m, frames, MX_MPEG_FRAMES);
  mx_printf("p45: %s: %u x %u (%u x %u macroblocks), %u/%u a second\n", path, m.width, m.height, m.mbw,
            m.mbh, m.rate_num, m.rate_den);
  int out = every ? mx_fio_open(outp, MX_FIO_WRONLY | MX_FIO_CREAT | MX_FIO_TRUNC) : -1;
  u8 *copy = every ? mx_heap_alloc(mx_heap_paged, fbytes, 64) : 0;
  u64 t[4] = {0};
  u32 n[4] = {0}, shown = 0, dumped = 0, errors = 0, decoded = 0;
  u32 longest[4] = {0};
  for (;;) {
    if (r == MX_MPEG_END)
      break;
    u32 ty = m.type;
    u32 t0 = mx_count();
    r = mx_mpeg_picture(&m, buf, total, &pos, 0);
    u32 dt = mx_count() - t0;
    if (r == MX_MPEG_MORE) {
      mx_printf("p45: picture %u: more wanted at %u of %u\n", decoded, pos, total);
      break;
    }
    if (r == MX_MPEG_PICTURE || r == MX_MPEG_NONE) {
      t[ty & 3] += dt, n[ty & 3]++;
      if (dt > longest[ty & 3])
        longest[ty & 3] = dt;
      errors += m.errors;
      decoded++;
      if (decoded <= 3 || (m.errors && errors < 5 * 4))
        mx_printf("p45: VOP %u (type %u): %u us, errors %u\n", decoded, ty, (u32)((u64)dt * 1000000 / MX_EE_HZ), m.errors);
    }
    if (r == MX_MPEG_PICTURE) {
      if (every && shown % every == 0) {
        memcpy(copy, mx_mpeg_shown(&m), fbytes); /* in no cache line: mx_mpeg_refs */
        mx_fio_write(out, copy, (int)fbytes);
        dumped++;
      }
      shown++;
    }
    if (max && decoded >= max)
      break;
    r = mx_mpeg_headers(&m, buf, total, &pos);
    if (r != MX_MPEG_PICTURE && r != MX_MPEG_END) {
      mx_printf("p45: headers: %d at %u\n", r, pos);
      break;
    }
  }
  if (r == MX_MPEG_END && mx_mpeg_flush(&m, 0) == MX_MPEG_PICTURE) {
    if (every && shown % every == 0) {
      memcpy(copy, mx_mpeg_shown(&m), fbytes);
      mx_fio_write(out, copy, (int)fbytes);
      dumped++;
    }
    shown++;
  }
  if (out >= 0)
    mx_fio_close(out);
  static const char tn[4] = {'?', 'I', 'P', 'B'};
  for (int k = 1; k < 4; k++)
    if (n[k])
      mx_printf("p45 %c: %u VOPs, %u us each, the longest %u us\n", tn[k], n[k],
                (u32)(t[k] * 1000000 / MX_EE_HZ / n[k]), (u32)((u64)longest[k] * 1000000 / MX_EE_HZ));
#ifdef MX_MPEG_PROF /* built with EXTRA_CFLAGS=-DMX_MPEG_PROF */
  extern u64 mx__m4v_prof[3][3];
  for (int k = 0; k < 3; k++)
    if (n[k + 1])
      mx_printf("p45 %c: reading %u us, writing for the IPU %u us, bands (prediction, BDEC) %u us\n", tn[k + 1],
                (u32)(mx__m4v_prof[k][0] * 1000000 / MX_EE_HZ / n[k + 1]), (u32)(mx__m4v_prof[k][1] * 1000000 / MX_EE_HZ / n[k + 1]),
                (u32)(mx__m4v_prof[k][2] * 1000000 / MX_EE_HZ / n[k + 1]));
#endif
  u64 all = t[1] + t[2] + t[3];
  mx_printf("p45: %u VOPs decoded, %u given out, %u dumped, %u with errors; %u us a VOP\n", decoded, shown,
            dumped, errors, decoded ? (u32)(all * 1000000 / MX_EE_HZ / decoded) : 0);
  mx_mpeg_free(&m);
  MX_TEST_END(errors ? 1 : 0);
  return 0;
}
