/* Optional MaxSDK getentropy for provisioned consoles. See docs/entropy.md.
   No allocation or libc RNG calls: picolibc can call this before main. */
#include <mx/cpu.h>
#include <mx/debug.h>
#include <mx/iop.h>
#include <mx/mx.h>
#include <mx/sif.h>
#include <mx/thread.h>

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

#define DIR "mc0:/MXRNG"
#define LOCK DIR "/busy"
#define SEED_BYTES 48
#define CALL_LIMIT 4096

struct record {
  unsigned char magic[8];
  uint64_t generation;
  unsigned char seed[SEED_BYTES];
  unsigned char checksum[32];
};
_Static_assert(sizeof(struct record) == 96, "seed record layout");
static const char *const paths[] = {DIR "/A", DIR "/B"};
static const struct record blank;
static mbedtls_ctr_drbg_context rng;
static unsigned calls;
static int busy;

static int card_ready(void) {
  /* MXOS normally supplies MCSERV. Standalone loaders and PCSX2 may not. */
  static struct mx_sif_client mc MX_IRQ_DATA;
  if (mx_sif_init() < 0)
    return 0;
  if (mx_sif_bind_tries(&mc, 0x80000400u, 2) != 0 || !mc.server) {
    if (mx_iop_load_module("rom0:SIO2MAN") < 0 || mx_iop_load_module("rom0:MCMAN") < 0 ||
        mx_iop_load_module("rom0:MCSERV") < 0)
      return 0;
  }
  for (int i = 0; i < 20; ++i) {
    int fd = mx_fio_dopen(DIR);
    if (fd >= 0)
      return mx_fio_dclose(fd) >= 0;
    mx_sleep_us(100000);
  }
  return 0;
}

static int read_slot(int slot, struct record *r) {
  int fd = mx_fio_open(paths[slot], MX_FIO_RDONLY);
  if (fd < 0)
    return 0;
  int ok = mx_fio_lseek(fd, 0, MX_FIO_SEEK_END) == sizeof *r &&
           mx_fio_lseek(fd, 0, MX_FIO_SEEK_SET) == 0 &&
           mx_fio_read(fd, r, sizeof *r) == sizeof *r;
  return mx_fio_close(fd) >= 0 && ok;
}

static int store_slot(int slot, const struct record *r) {
  /* Both files already exist. Never create or truncate a missing slot. */
  int fd = mx_fio_open(paths[slot], MX_FIO_WRONLY);
  if (fd < 0)
    return 0;
  int ok = mx_fio_write(fd, r, sizeof *r) == 0;
  struct record check;
  ok = mx_fio_close(fd) >= 0 && ok && read_slot(slot, &check) && !memcmp(r, &check, sizeof *r);
  mbedtls_platform_zeroize(&check, sizeof check);
  return ok;
}

static int checksum(const struct record *r, unsigned char *out) {
  return mbedtls_sha256((const unsigned char *)r, offsetof(struct record, checksum), out, 0);
}

static int valid(const struct record *r) {
  unsigned char digest[32];
  return !memcmp(r->magic, "MXRNGv1", 8) && r->generation &&
         memcmp(r->seed, blank.seed, SEED_BYTES) && !checksum(r, digest) &&
         !memcmp(r->checksum, digest, sizeof digest);
}

/* Only used synchronously by ctr_drbg_seed. A later reseed must rotate the
   card again, never feed the same bytes to the generator a second time. */
static const unsigned char *pending;
static int supply(void *unused, unsigned char *dst, size_t n) {
  if (!pending || n != SEED_BYTES)
    return -1;
  memcpy(dst, pending, n);
  pending = NULL;
  return 0;
}

static int advance(struct record slots[2]) {
  if (!read_slot(0, slots) || !read_slot(1, slots + 1))
    return 0;
  int old = slots[1].generation > slots[0].generation;
  struct record *current = &slots[old], *next = &slots[1 - old];
  if (!valid(current) || current->generation == UINT64_MAX)
    return 0;
  /* Two adjacent valid records can remain if interrupted before retirement.
     Do not silently roll back to an older generation on corruption. */
  if (memcmp(next, &blank, sizeof blank) &&
      (!valid(next) || current->generation - next->generation != 1))
    return 0;
  mbedtls_ctr_drbg_init(&rng);
  mbedtls_ctr_drbg_set_entropy_len(&rng, SEED_BYTES);
  mbedtls_ctr_drbg_set_reseed_interval(&rng, CALL_LIMIT + 1);
  pending = current->seed;
  int result = mbedtls_ctr_drbg_seed(&rng, supply, NULL, (const unsigned char *)current, 16);
  pending = NULL;
  if (result)
    return 0;
  memcpy(next->magic, current->magic, sizeof next->magic);
  next->generation = current->generation + 1;
  if (mbedtls_ctr_drbg_random(&rng, next->seed, SEED_BYTES) || checksum(next, next->checksum))
    return 0;
  return store_slot(1 - old, next) && store_slot(old, &blank);
}

static int rotate(void) {
  /* Serialize the read/replace transaction across MXOS processes. Never
     steal a lock left by an interrupted writer. */
  for (int i = 0; i < 30; ++i) {
    if (mx_fio_mkdir(LOCK, 0777) >= 0) {
      struct record slots[2] __attribute__((aligned(64)));
      int ok = advance(slots);
      mbedtls_platform_zeroize(slots, sizeof slots);
      return mx_fio_rmdir(LOCK) >= 0 && ok;
    }
    mx_sleep_us(100000);
  }
  return 0;
}

/* picolibc's guard constructor does not check the getentropy return value.
   A failed startup must stop before that constructor executes. */
__attribute__((constructor(101))) static void start_entropy(void) {
  if (!card_ready() || !rotate()) {
    mx_printf("MaxSDK: cannot initialize entropy at " DIR "\n");
    mx_exit(70);
  }
  calls = CALL_LIMIT;
}

int getentropy(void *dst, size_t n) {
  if (!n)
    return 0;
  if (n > 256 || !dst) {
    errno = n > 256 ? EIO : EFAULT;
    return -1;
  }
  while (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE))
    mx_sleep_us(1000);
  if (!calls) {
    mbedtls_ctr_drbg_free(&rng);
    if (rotate())
      calls = CALL_LIMIT;
  }
  unsigned char buf[256];
  int ok = calls && !mbedtls_ctr_drbg_random(&rng, buf, n);
  if (ok) {
    memcpy(dst, buf, n);
    --calls;
  }
  mbedtls_platform_zeroize(buf, sizeof buf);
  __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
  if (!ok)
    errno = EIO;
  return ok ? 0 : -1;
}
