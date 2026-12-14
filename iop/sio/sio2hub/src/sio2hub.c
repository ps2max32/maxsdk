/* sio2hub: one owner of the SIO2 beside sio2man (common/include/sio2hub.h,
   docs/sio2hub.md).

   Every library called "sio2man" is hooked, one of each major version
   (ps2sdk's sio2man registers itself twice, 2.x and 1.x for older modules):
   one loaded already when sio2hub starts, and one registered later (loadcore's
   RegisterLibraryEntries is hooked; a refused registration is unhooked again).
   The entries, by major version (ps2sdk's xsio2man.h and rsio2man.h):

     both  23 pad_transfer_init, 24 mc_transfer_init, 25 transfer,
           26 transfer_reset, 46 pad_transfer_init2, 47 mc_transfer_init2,
           48 mtap_transfer_init
     1.x   49 transfer2, 50 transfer_reset2
     2.x   49 rm_transfer_init, 50 imode_transfer_init, 51 transfer2,
           52 transfer_reset2

   A table shorter than an entry has not got it (old sio2man 1.1 has none of
   46 and up).

   The lock: each init first takes the semaphore lock, each reset gives it
   back, so a driver's session (init to reset) and sio2hub_lock exclude each
   other. sio2hub_lock then takes sio2man's own lock too (2.x: 50, the init
   no driver uses; 1.x: 24), so sio2man's thread and state stay as they are.

   Priority inheritance: the holder is the thread whose init took the lock
   (owner). SignalSema hands the semaphore to a waiting init before that
   thread runs and sets owner; until then the holder is the one in the list
   of waiting inits that no longer waits (status RUN or READY). */
#include <irx.h>
#include <intrman.h>
#include <kerr.h>
#include <loadcore.h>
#include <sio2man.h>
#include <stdio.h>
#include <sysclib.h>
#include <thbase.h>
#include <thevent.h>
#include <thsemap.h>
#include <sio2hub.h>

IRX_ID("sio2hub", 1, 3);

extern struct irx_export_table _exp_sio2hub;

#define SIO2_STAT (*(volatile u32 *)0xbf808280)

typedef void init_fn(void);
typedef int xfer_fn(sio2_transfer_data_t *td);
typedef void reset_fn(void);

/* ------------------------------------------------------------------ lock */

static int lock = -1;   /* the semaphore: a session of sio2man's, or sio2hub_lock */
static int owner = -1;  /* the thread whose init holds it, or -1 */
static int client = -1; /* the thread in sio2hub_lock, or -1 */
static int boosted = -1, boosted_prio; /* the holder raised to a waiter's priority, and its own */
#define NWAIT 8
static int waiting[NWAIT] = {-1, -1, -1, -1, -1, -1, -1, -1}; /* threads in an init, waiting */
static init_fn *session_init; /* the owner's init (sio2man's), and its sio2man's major version index */
static int session_v;

/* an emulator's call (hooked_xfer): the thread, inside its session; the
   session suspended by sio2hub_lock, resumed when the emulator returns */
static int emu_tid = -1, emu_suspended, emu_v;
static init_fn *emu_init;

static void hooked_init(init_fn *f, int v)
{
  int s, self = GetThreadId(), i;

  CpuSuspendIntr(&s);
  for (i = 0; i < NWAIT && waiting[i] >= 0; i++)
    ;
  if (i < NWAIT)
    waiting[i] = self;
  CpuResumeIntr(s);
  WaitSema(lock);
  CpuSuspendIntr(&s);
  if (i < NWAIT)
    waiting[i] = -1;
  owner = self;
  session_init = f;
  session_v = v;
  CpuResumeIntr(s);
  f();
}

static void hooked_reset(reset_fn *f)
{
  int s, held, tid = -1, prio = 0;

  f();
  CpuSuspendIntr(&s);
  /* a reset without an init (some drivers reset when they start) releases nothing */
  held = owner >= 0;
  owner = -1;
  if (held && boosted >= 0) {
    tid = boosted;
    prio = boosted_prio;
    boosted = -1;
  }
  CpuResumeIntr(s);
  if (held) {
    /* release first: the waiter runs at once, before the holder drops back */
    SignalSema(lock);
    if (tid >= 0)
      ChangeThreadPriority(tid, prio);
  }
}

/* the thread holding the lock, or -1 */
static int holder(void)
{
  iop_thread_info_t t;
  int s, tid, w[NWAIT], i;

  CpuSuspendIntr(&s);
  tid = owner >= 0 ? owner : client;
  for (i = 0; i < NWAIT; i++)
    w[i] = waiting[i];
  CpuResumeIntr(s);
  if (tid >= 0)
    return tid;
  for (i = 0; i < NWAIT; i++)
    if (w[i] >= 0 && ReferThreadStatus(w[i], &t) == 0 && (t.status & (THS_RUN | THS_READY)))
      return w[i];
  return -1;
}

static void take_lock(void)
{
  iop_thread_info_t me, h;
  int s, tid;

  if (PollSema(lock) == 0)
    return;
  tid = holder();
  if (tid >= 0 && ReferThreadStatus(TH_SELF, &me) == 0 && ReferThreadStatus(tid, &h) == 0 &&
      h.currentPriority > me.currentPriority) {
    CpuSuspendIntr(&s);
    if (boosted != tid) {
      boosted = tid;
      boosted_prio = h.currentPriority;
    }
    CpuResumeIntr(s);
    ChangeThreadPriority(tid, me.currentPriority);
  }
  WaitSema(lock);
}

/* ----------------------------------------------------------- port claims */

static u8 claimed[4], hidden[4];
static sio2_transfer_data_t null_td; /* no transfers: regdata[0] is 0 */
static struct {
  sio2hub_emu_fn *fn;
  void *arg;
} emu[4];
static void *orig[2][53];

static int hooked_xfer(xfer_fn *f, sio2_transfer_data_t *td)
{
  int i;

  /* a transfer to an emulated port: the emulator answers it, inside the
     caller's session. Only when the emulator's own device takes the SIO2
     (sio2hub_lock) is the session suspended, and it is resumed when the
     emulator returns: a transfer the emulator passes on, or answers without
     its device, keeps the session as sio2man's transfer would */
  if (td->regdata[0] != 0 && emu[td->regdata[0] & 3].fn != NULL) {
    int port = td->regdata[0] & 3, self = GetThreadId(), s, held, r;

    CpuSuspendIntr(&s);
    held = owner == self && emu_tid < 0;
    if (held) {
      emu_tid = self;
      emu_suspended = 0;
      emu_init = session_init;
      emu_v = session_v;
    }
    CpuResumeIntr(s);
    r = emu[port].fn(td, emu[port].arg);
    if (held) {
      emu_tid = -1;
      if (emu_suspended)
        hooked_init(emu_init, emu_v);
    }
    if (r)
      return 1;
  }

  /* a transfer to a hidden port does nothing (sio2man's no-op, so its reset
     behaves as for any transfer) */
  for (i = 0; i < 16 && td->regdata[i] != 0; i++)
    if (hidden[td->regdata[i] & 3])
      return f(&null_td);
  return f(td);
}

int sio2hub_claim(int port, int flags)
{
  int s, r = -1;

  if (port < 0 || port > 3)
    return -1;
  CpuSuspendIntr(&s);
  if (!claimed[port]) {
    claimed[port] = 1;
    hidden[port] = (flags & SIO2HUB_HIDE) != 0;
    r = 0;
  }
  CpuResumeIntr(s);
  return r;
}

void sio2hub_unclaim(int port)
{
  int s;

  if (port < 0 || port > 3)
    return;
  CpuSuspendIntr(&s);
  claimed[port] = hidden[port] = 0;
  emu[port].fn = NULL;
  CpuResumeIntr(s);
}

int sio2hub_emulate(int port, sio2hub_emu_fn *fn, void *arg)
{
  int s;

  if (fn == NULL || sio2hub_claim(port, 0) != 0)
    return -1;
  CpuSuspendIntr(&s);
  emu[port].arg = arg;
  emu[port].fn = fn;
  CpuResumeIntr(s);
  return 0;
}

/* ---------------------------------------------------------------- hooks */

static iop_library_t *hooked[2];

#define INIT(v, n)  static void init_##v##_##n(void) { hooked_init((init_fn *)orig[v][n], v); }
#define XFER(v, n)  static int xfer_##v##_##n(sio2_transfer_data_t *td) { return hooked_xfer((xfer_fn *)orig[v][n], td); }
#define RESET(v, n) static void reset_##v##_##n(void) { hooked_reset((reset_fn *)orig[v][n]); }
INIT(0, 23) INIT(0, 24) XFER(0, 25) RESET(0, 26) INIT(0, 46) INIT(0, 47) INIT(0, 48) XFER(0, 49) RESET(0, 50)
INIT(1, 23) INIT(1, 24) XFER(1, 25) RESET(1, 26) INIT(1, 46) INIT(1, 47) INIT(1, 48) INIT(1, 49) INIT(1, 50)
XFER(1, 51) RESET(1, 52)

struct hook {
  u8 nr;
  void *f;
};
static const struct hook hooks[2][12] = {
  {{23, init_0_23}, {24, init_0_24}, {25, xfer_0_25}, {26, reset_0_26}, {46, init_0_46},
   {47, init_0_47}, {48, init_0_48}, {49, xfer_0_49}, {50, reset_0_50}},
  {{23, init_1_23}, {24, init_1_24}, {25, xfer_1_25}, {26, reset_1_26}, {46, init_1_46}, {47, init_1_47},
   {48, init_1_48}, {49, init_1_49}, {50, init_1_50}, {51, xfer_1_51}, {52, reset_1_52}},
};

static unsigned int table_size(iop_library_t *lib)
{
  unsigned int n = 0;

  while (lib->exports[n] != NULL)
    n++;
  return n;
}

static int is_sio2man(iop_library_t *lib)
{
  return memcmp(lib->name, "sio2man", 8) == 0;
}

static int version_index(iop_library_t *lib)
{
  int major = lib->version >> 8;

  return major == 1 || major == 2 ? major - 1 : -1;
}

/* point the import stubs of the modules linked to lib at its table again */
static void relink(iop_library_t *lib)
{
  struct irx_import_table *t;
  struct irx_import_stub *st;

  for (t = lib->caller; t != NULL; t = t->next)
    for (st = (struct irx_import_stub *)t->stubs; st->jump != 0; st++)
      st->jump = 0x08000000 | (((u32)lib->exports[st->fno] << 4) >> 6);
  FlushIcache();
}

static void hook_sio2man(iop_library_t *lib)
{
  const struct hook *h;
  unsigned int n = table_size(lib);
  int v = version_index(lib), s;

  /* without a reset (sio2man before 1.2) a session cannot be followed */
  if (v < 0 || n <= 26 || hooked[v] != NULL) {
    printf("sio2hub: sio2man %x (%u entries) not hooked\n", lib->version, n);
    return;
  }
  CpuSuspendIntr(&s);
  for (h = hooks[v]; h->f != NULL; h++) {
    if (h->nr < n) {
      orig[v][h->nr] = lib->exports[h->nr];
      lib->exports[h->nr] = h->f;
    }
  }
  hooked[v] = lib;
  CpuResumeIntr(s);
}

static void unhook_sio2man(int v)
{
  const struct hook *h;
  iop_library_t *lib = hooked[v];
  int s;

  if (lib == NULL)
    return;
  CpuSuspendIntr(&s);
  for (h = hooks[v]; h->f != NULL; h++)
    if (orig[v][h->nr] != NULL) {
      lib->exports[h->nr] = orig[v][h->nr];
      orig[v][h->nr] = NULL;
    }
  hooked[v] = NULL;
  CpuResumeIntr(s);
  relink(lib);
}

static iop_library_t *loadcore, *intrman;
static int (*register_orig)(iop_library_t *lib);

/* A sio2man that starts (a game loading its own) resets the SIO2 (SIO2_CTRL)
   and registers its interrupt right after registering its library. Done while
   a driver's transfer is on the SIO2, that transfer never ends. So the thread
   that registers a sio2man takes the lock first, and keeps it until the
   sio2man has registered its interrupt (register_intr_hook), at the latest
   for STARTING_USEC; an alarm gives it back. */
#define STARTED_USEC  1000
#define STARTING_USEC 100000
static int registrar = -1; /* the thread starting a sio2man, holding the lock */

static unsigned int registrar_alarm(void *arg)
{
  (void)arg;
  if (registrar >= 0) {
    registrar = -1;
    iSignalSema(lock);
  }
  return 0;
}

static void registrar_release_in(u32 usec)
{
  iop_sys_clock_t c;

  CancelAlarm(registrar_alarm, NULL);
  USec2SysClock(usec, &c);
  SetAlarm(&c, registrar_alarm, NULL);
}

/* hooked before it is registered, so the modules that import it link to the
   hooks; unhooked again when the registration is refused (a duplicate) */
static int register_hook(iop_library_t *lib)
{
  int r, v, self, s;

  if (!is_sio2man(lib))
    return register_orig(lib);
  self = GetThreadId();
  if (registrar != self && owner != self && client != self) {
    take_lock();
    CpuSuspendIntr(&s);
    registrar = self;
    registrar_release_in(STARTING_USEC);
    CpuResumeIntr(s);
  }
  hook_sio2man(lib);
  r = register_orig(lib);
  v = version_index(lib);
  if (r != 0 && v >= 0 && hooked[v] == lib)
    unhook_sio2man(v);
  return r;
}

/* --------------------------------------------------- the SIO2 interrupt */

#define EF_DONE    1
#define EF_TIMEOUT 2
static int ef = -1;
static intrman_intr_handler_data_t *sio2_intr; /* intrman's entry for the SIO2 */
static intrman_intr_handler_data_t saved;      /* sio2man's handler, while locked */
static reset_fn *locked_sio2man;                /* the sio2man lock sio2hub_lock took */

/* intrman's RegisterIntrHandler and ReleaseIntrHandler, hooked: while locked
   the SIO2's entry holds sio2hub's handler, so a sio2man that starts then
   (a game loading its own while a driver reads) registers into saved, which
   the unlock puts back. Without this its handler was refused, its transfers
   never completed and its first pad transfer held the SIO2 for ever. */
static int (*register_intr_orig)(int irq, int mode, int (*handler)(void *), void *arg);
static int (*release_intr_orig)(int irq);

static int register_intr_hook(int irq, int mode, int (*handler)(void *), void *arg)
{
  int s;

  /* a starting sio2man has reset the SIO2: soon give the lock back */
  if (irq == IOP_IRQ_SIO2 && !QueryIntrContext() && registrar >= 0 && registrar == GetThreadId()) {
    CpuSuspendIntr(&s);
    registrar_release_in(STARTED_USEC);
    CpuResumeIntr(s);
  }

  if (irq == IOP_IRQ_SIO2 && !QueryIntrContext()) {
    CpuSuspendIntr(&s);
    if (client >= 0) {
      if (saved.handler != NULL) {
        CpuResumeIntr(s);
        return KE_FOUND_HANDLER;
      }
      saved.handler = (void *)((u32)handler | (mode & 3));
      saved.userdata = arg;
      CpuResumeIntr(s);
      return 0;
    }
    CpuResumeIntr(s);
  }
  return register_intr_orig(irq, mode, handler, arg);
}

static int release_intr_hook(int irq)
{
  int s;

  if (irq == IOP_IRQ_SIO2 && !QueryIntrContext()) {
    CpuSuspendIntr(&s);
    if (client >= 0) {
      int r = saved.handler != NULL ? 0 : KE_NOTFOUND_HANDLER;
      saved.handler = NULL;
      CpuResumeIntr(s);
      return r;
    }
    CpuResumeIntr(s);
  }
  return release_intr_orig(irq);
}

static int intr_handler(void *arg)
{
  (void)arg;
  SIO2_STAT = 3;
  iSetEventFlag(ef, EF_DONE);
  return 1;
}

static unsigned int alarm_handler(void *arg)
{
  (void)arg;
  iSetEventFlag(ef, EF_TIMEOUT);
  return 0;
}

int sio2hub_wait(unsigned int timeout_us)
{
  iop_sys_clock_t c;
  u32 bits;

  if (timeout_us != 0) {
    USec2SysClock(timeout_us, &c);
    SetAlarm(&c, alarm_handler, NULL);
  }
  WaitEventFlag(ef, EF_DONE | EF_TIMEOUT, WEF_OR, &bits);
  if (timeout_us != 0)
    CancelAlarm(alarm_handler, NULL);
  ClearEventFlag(ef, ~(EF_DONE | EF_TIMEOUT));
  return (bits & EF_DONE) ? 0 : -1;
}

/* ----------------------------------------------------------------- lock */

/* sio2man's own lock: 2.x's init for no device (imode), else the cards' */
static init_fn *sio2man_lock(void)
{
  if (hooked[1] != NULL && orig[1][50] != NULL)
    return (init_fn *)orig[1][50];
  if (hooked[1] != NULL)
    return (init_fn *)orig[1][24];
  if (hooked[0] != NULL)
    return (init_fn *)orig[0][24];
  return NULL;
}

static reset_fn *sio2man_unlock(void)
{
  if (hooked[1] != NULL)
    return (reset_fn *)orig[1][26];
  if (hooked[0] != NULL)
    return (reset_fn *)orig[0][26];
  return NULL;
}

void sio2hub_lock(void)
{
  init_fn *f;
  int s;

  /* called by an emulator inside its caller's session: suspend that */
  if (emu_tid == GetThreadId() && !emu_suspended && owner == emu_tid) {
    emu_suspended = 1;
    hooked_reset((reset_fn *)orig[emu_v][26]);
  }

  take_lock();
  if ((f = sio2man_lock()) != NULL)
    f();
  locked_sio2man = f != NULL ? sio2man_unlock() : NULL;
  ClearEventFlag(ef, 0);
  CpuSuspendIntr(&s);
  client = GetThreadId();
  saved = *sio2_intr;
  /* the low bits of the handler are intrman's mode. Without sio2man (a
     loader's IOP with only the ROM's basics) no one registered a handler,
     and the interrupt is off: on while locked */
  sio2_intr->handler = (void *)((u32)intr_handler | (saved.handler != NULL ? (u32)saved.handler & 3 : 1));
  sio2_intr->userdata = NULL;
  if (saved.handler == NULL)
    EnableIntr(IOP_IRQ_SIO2);
  CpuResumeIntr(s);
}

void sio2hub_unlock(void)
{
  reset_fn *f;
  int s, tid = -1, prio = 0;

  CpuSuspendIntr(&s);
  if (saved.handler == NULL) {
    int old;
    DisableIntr(IOP_IRQ_SIO2, &old);
  }
  *sio2_intr = saved;
  client = -1;
  f = locked_sio2man;
  locked_sio2man = NULL;
  CpuResumeIntr(s);
  /* only the sio2man locked above: one that registered while locked has
     not been */
  if (f != NULL)
    f();
  CpuSuspendIntr(&s);
  if (boosted >= 0) {
    tid = boosted;
    prio = boosted_prio;
    boosted = -1;
  }
  CpuResumeIntr(s);
  SignalSema(lock);
  if (tid >= 0)
    ChangeThreadPriority(tid, prio);
}

/* ---------------------------------------------------------------- start */

int _start(int argc, char *argv[])
{
  iop_library_t *lib;
  iop_sema_t sema;
  iop_event_t event;
  int s, v;

  (void)argc;
  (void)argv;
  sema.attr = SA_THPRI;
  sema.option = 0;
  sema.initial = 1;
  sema.max = 1;
  event.attr = EA_SINGLE;
  event.option = 0;
  event.bits = 0;
  if ((lock = CreateSema(&sema)) < 0 || (ef = CreateEventFlag(&event)) < 0)
    return MODULE_NO_RESIDENT_END;
  sio2_intr = &GetIntrmanInternalData()->interrupt_handler_table[IOP_IRQ_SIO2];
#ifdef DEBUG
  printf("sio2hub: SIO2 interrupt handler %p\n", sio2_intr->handler);
#endif

  for (lib = GetLoadcoreInternalData()->let_next; lib != NULL; lib = lib->prev) {
    if (loadcore == NULL && memcmp(lib->name, "loadcore", 8) == 0)
      loadcore = lib;
    if (intrman == NULL && memcmp(lib->name, "intrman", 8) == 0)
      intrman = lib;
    if (is_sio2man(lib) && (v = version_index(lib)) >= 0 && hooked[v] == NULL) {
      hook_sio2man(lib);
      relink(lib);
    }
  }
  if (loadcore == NULL || intrman == NULL || RegisterLibraryEntries(&_exp_sio2hub) != 0)
    return MODULE_NO_RESIDENT_END;
  CpuSuspendIntr(&s);
  register_orig = loadcore->exports[6];
  loadcore->exports[6] = register_hook;
  register_intr_orig = intrman->exports[4];
  intrman->exports[4] = register_intr_hook;
  release_intr_orig = intrman->exports[5];
  intrman->exports[5] = release_intr_hook;
  CpuResumeIntr(s);
  relink(loadcore);
  relink(intrman);
  return MODULE_RESIDENT_END;
}
