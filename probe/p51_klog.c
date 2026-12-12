/* The kernel's log (<mx/log.h>): its own lines (process 0) that contain one of
   the arguments, or all of them without arguments. With -a first: every
   process's pieces, each after its process number. An MXOS program. */

#include <mx/log.h>
#include <mx/mx.h>
#include <mx/string.h>

static char *find_char(char *s, char c) {
  for (; *s; s++)
    if (*s == c)
      return s;
  return 0;
}

static int has(const char *s, const char *w) {
  u32 n = (u32)strlen(w);
  for (; *s; s++)
    if (!memcmp(s, w, n))
      return 1;
  return 0;
}

static char text[32 * 1024 + 1];

int main(int argc, char **argv) {
  u32 pos = 0, n = 0;
  char piece[64];
  int proc, len, all = argc > 1 && !strcmp(argv[1], "-a");
  if (all)
    argc--, argv++;
  /* all of it first: what this program prints goes into the log too */
  while ((len = mx_log_read(&pos, piece, sizeof piece, &proc, 0)) > 0)
    if ((all || proc == 0) && n + (u32)len + 8 < sizeof text - 1) {
      if (all && proc)
        n += (u32)mx_snprintf(text + n, 8, "[%d]", proc);
      memcpy(text + n, piece, (u32)len);
      n += (u32)len;
    }
  text[n] = 0;
  for (char *line = text, *end; *line; line = end) {
    end = find_char(line, '\n');
    end = end ? end + 1 : line + strlen(line);
    char keep = *end;
    *end = 0;
    int want = argc < 2;
    for (int i = 1; i < argc && !want; i++)
      want = has(line, argv[i]);
    if (want)
      mx_printf("%s", line);
    *end = keep;
  }
  MX_TEST_END(0);
  return 0;
}
