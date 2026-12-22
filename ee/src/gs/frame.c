#include <mx/bios.h>
#include <mx/debug.h>
#include <mx/dma.h>
#include <mx/draw.h>
#include <mx/frame.h>
#include <mx/irq.h>
#include <mx/kernel.h>
#include <mx/mx.h>
#include <mx/tex.h>
#include <mx/timer.h>
#include <mx/trace.h>
#include <mx/vm.h>
#include <mx/vu.h>
#include <mx/hires.h>
#include "frame_int.h"

/* gs.c: what IMR was written last (write only) */
extern u64 mx__gs_imr;

struct mx_frame_stats mx_frame_stats;

void (*mx__frame3_end)(void);
void (*mx__frame3_stop)(void);
struct mx_dmaq *mx__frame3_q;
void (*mx__frame3_report)(void);

static struct {
  u64 *half[2];
  u64 *pos, *end;
  u32 half_qw;
  int cur;
  int novsync;
  u32 ring_qw;
  int (*idle)(void);
  int noidle; /* mx__frame_kick */
  /* chain mode: each half is copied (fromSPR) into a slot in memory, and
     the slot is queued on VIF1 when the next copy starts (or the stream
     must go out now: kick) */
  int chain;
  int paused; /* ring mode: mx_frame_sync stopped the MFIFO */
  /* mx_frame_stop: nothing is sent until the next set-up (init_halves);
     after beam racing the chain's queue is no longer the channel's */
  int stopped;
  u64 *slot[MX_FRAME_SLOTS];
  mx_event ev[MX_FRAME_SLOTS];
  u8 used[MX_FRAME_SLOTS];
  u32 nslot, next;
  int pending;    /* a slot is being copied into, not queued yet */
  int presenting; /* mx_frame_present: the frame has ended (its FINISH) */
  u32 pend;
  struct mx_dmaq q;
  /* record mode (<mx/hires.h>): the halves are copied one after the other
     into the frame's record, which hires.c plays */
  int record;
  int rec_open;  /* the frame's records are open */
  /* the next quadword of the main record, of the once one, and of each
     strip's own (mx_hires_strip) */
  u8 *rec_at[2 + MX_HIRES_PASSES];
  u32 rec_left[2 + MX_HIRES_PASSES]; /* quadwords left in each, the final RET not counted */
  u32 rec_strips; /* strips with a record of their own */
  int rec_full;  /* halves were left out */
  int rec_dest;  /* where the stream goes: 0 main, 1 once (mx_hires_once), 2 + k strip k's */
  int rec_strip; /* mx_hires_strip's: -1 the main record */
} f;

void mx_frame_vsync(int on) {
  f.novsync = !on;
  mx_gs.immediate = !on;
}

void mx_frame_idle(int (*fn)(void)) { f.idle = fn; }

/* The EE's work while it would wait: fn until it has none or the wait is
   over. Returns its cycles (idle, not waiting). */
static u32 idle_while(int (*wait)(u32), u32 arg) {
  u32 busy = 0;
  if (f.idle && !f.noidle)
    while (wait(arg)) {
      u32 t1 = mx_count();
      int more = f.idle();
      busy += mx_count() - t1;
      if (!more)
        break;
    }
  mx_frame_stats.idle += busy;
  return busy;
}

void mx__frame_stalled(const char *what) {
  mx_printf("mx_frame: %s for 1 s: frames %u done %u shown %u (immediate %u); VIF1_STAT %08x "
            "VIF1_CODE %08x VIF1_MARK %04x (%u interrupts) "
            "VIF1 CHCR %08x MADR %08x TADR %08x; GIF_STAT %08x GIF CHCR %08x MADR %08x; "
            "VPU_STAT %08x; INTC %04x/%04x (GS %u, vblank %u interrupts); GS CSR %08x IMR %04x; D_STAT %08x D_CTRL %08x\n",
            what, mx_gs.frames, mx_gs.frames_done, mx_gs.shown, mx_gs.immediate,
            MX_R32(MX_VIF_VIF1_STAT), MX_R32(MX_VIF_VIF1_CODE), MX_R32(MX_VIF_VIF1_MARK),
            mx_irq_intc_count(MX_INTC_VIF1), MX_DMA_REG(MX_CH_VIF1, CHCR),
            MX_DMA_REG(MX_CH_VIF1, MADR), MX_DMA_REG(MX_CH_VIF1, TADR), MX_R32(MX_GIF_STAT),
            MX_DMA_REG(MX_CH_GIF, CHCR), MX_DMA_REG(MX_CH_GIF, MADR), mx_vpu_stat(),
            MX_R32(MX_I_STAT), MX_R32(MX_I_MASK), mx_irq_intc_count(MX_INTC_GS),
            mx_irq_intc_count(MX_INTC_VBON), (u32)MX_R64(MX_GS_CSR),
            (u32)mx__gs_imr, MX_R32(MX_D_STAT), MX_R32(MX_D_CTRL));
  /* the VIF1 chain's tags before TADR (uncached: DMA wrote them) */
  u32 t = MX_DMA_REG(MX_CH_VIF1, TADR) & 0x1FFFFFF0u;
  if (t >= 0x100080 && t < 0x2000000)
    for (u32 a = t - 0x80; a < t + 0x20; a += 16) {
      const volatile u32 *w = (const volatile u32 *)(uintptr_t)(0x20000000u | a);
      mx_printf("  %08x: %08x %08x %08x %08x\n", a, w[0], w[1], w[2], w[3]);
    }
  if (mx__frame3_report)
    mx__frame3_report();
}

/* Spin while wait(arg), with a report after a second. */
static void spin(int (*wait)(u32), u32 arg, const char *what) {
  u32 t0 = mx_count();
  int reported = 0;
  while (wait(arg))
    if (!reported && mx_count() - t0 > MX_EE_HZ) {
      mx__frame_stalled(what);
      reported = 1;
    }
}

/* Sleep while wait(arg): for what only an interrupt changes (a vblank, a
   FINISH, a hires pass's end: gs.c's mx__gs_event), so that other threads
   and processes run meanwhile. A report after a second. */
void mx__gs_event_wait(void);
static void sleep_while(int (*wait)(u32), u32 arg, const char *what) {
  u32 t0 = mx_count();
  int reported = 0;
  while (wait(arg)) {
    mx__gs_event_wait();
    if (!reported && mx_count() - t0 > MX_EE_HZ) {
      mx__frame_stalled(what);
      reported = 1;
    }
  }
}

static int ring_full(u32 qwc) { return mx_mfifo_used() + qwc >= f.ring_qw; }
static int slot_busy(u32 k) { return f.used[k] && !mx_event_done(f.ev[k]); }
static int not_ready(u32 arg) {
  (void)arg;
  return !mx_frame_ready();
}

/* The halves; chain mode keeps a quadword of each for the end tag. */
static u32 init_halves(void *spr, u32 spr_bytes, int chain) {
  u32 half = spr_bytes / 2 & ~15u;
  if (half > 0x2000)
    half = 0x2000;
  f.half[0] = spr;
  f.half[1] = (u64 *)((u8 *)spr + half);
  f.half_qw = half / 16;
  f.cur = 0;
  f.chain = chain;
  f.stopped = 0;
  f.pos = f.half[0];
  f.end = f.half[0] + 2 * (f.half_qw - (u32)chain);
  mx_frame_stats.pushes = mx_frame_stats.wait_ring = mx_frame_stats.wait_buffer = 0;
  mx_frame_stats.qw = 0;
  mx_frame_stats.idle = 0;
  mx_gs.first = mx_gs.frames;
  mx_dma_wait(MX_CH_VIF1);
  return half;
}

void mx_frame_init(void *ring, u32 size, void *spr, u32 spr_bytes) {
  init_halves(spr, spr_bytes, 0);
  f.paused = 0;
  f.ring_qw = size / 16;
  mx_mfifo_init(MX_CH_VIF1, ring, size, 1);
}

int mx_frame_init_chain(void *mem, u32 bytes, void *spr, u32 spr_bytes) {
  u32 half = init_halves(spr, spr_bytes, 1);
  f.nslot = bytes / half;
  if (f.nslot > MX_FRAME_SLOTS)
    f.nslot = MX_FRAME_SLOTS;
  if (f.nslot < 2)
    return -1;
  /* the DMA writes the slots: no dirty lines of them may be written back
     over it */
  mx_dcache_invalidate(mem, f.nslot * half);
  for (u32 k = 0; k < f.nslot; k++) {
    f.slot[k] = (u64 *)((u8 *)mem + k * half);
    f.used[k] = 0;
  }
  f.next = 0;
  f.pending = 0;
  mx_dmaq_init(&f.q, MX_CH_VIF1);
  return 0;
}

void mx__frame_init_record(void *spr, u32 spr_bytes) {
  init_halves(spr, spr_bytes, 1);
  f.record = 1;
  f.rec_open = 0;
  f.rec_dest = 0;
  f.rec_strip = -1;
  f.rec_strips = 0;
}

/* Queue the slot being copied into, once its copy is done. */
static void submit(void) {
  if (!f.pending)
    return;
  mx_dma_wait(MX_CH_FROMSPR);
  f.ev[f.pend] = mx_dmaq_chain(&f.q, f.slot[f.pend], 1);
  f.used[f.pend] = 1;
  f.pending = 0;
}

/* Chain mode: end the current half (n quadwords) with an end tag and copy
   it into the next slot once that slot has been sent. */
static void chain_flush(u32 n) {
  f.pos = mx_e_end(f.pos, 0, 0, 0);
  submit();
  u32 k = f.next;
  f.next = (k + 1) % f.nslot;
  u32 t0 = mx_count(), busy = idle_while(slot_busy, k);
  spin(slot_busy, k, "a slot of the VIF1 stream not sent");
  mx_frame_stats.wait_ring += mx_count() - t0 - busy;
  mx_dma_from_spr(f.slot[k], f.half[f.cur], n + 1);
  f.pending = 1, f.pend = k;
}

/* Record mode: the record of the frame being built (opened by its first
   half), and the half (n quadwords) appended to it. A half that does not
   fit is left out, and so are all after it (the record stays a chain). */
static void rec_open(void) {
  if (f.rec_open)
    return;
  u32 qw, oqw;
  f.rec_at[0] = mx__hires_begin(&qw, &f.rec_at[1], &oqw);
  f.rec_left[0] = qw - 1;
  f.rec_left[1] = oqw - 1;
  u32 sqw = 0;
  f.rec_strips = mx__hires_strips(&f.rec_at[2], &sqw);
  for (u32 k = 0; k < f.rec_strips; k++)
    f.rec_left[2 + k] = sqw - 1;
  f.rec_full = 0;
  f.rec_open = 1;
}

static void rec_flush(u32 n) {
  rec_open();
  mx_dma_wait(MX_CH_FROMSPR);
  int d = f.rec_dest;
  /* the once record full: in the main one (played every pass, as right) */
  if (d == 1 && n > f.rec_left[1])
    d = 0;
  if (f.rec_full || n > f.rec_left[d]) {
    f.rec_full = 1;
    return;
  }
  mx_dma_from_spr(f.rec_at[d], f.half[f.cur], n);
  f.rec_at[d] += 16 * n;
  f.rec_left[d] -= n;
}

static void flush(void);

/* where the stream goes when no once record is being written */
static int rec_strip_dest(void) {
  return f.rec_strip >= 0 && (u32)f.rec_strip < f.rec_strips ? 2 + f.rec_strip : 0;
}

void mx_hires_once(int on) {
  if (!f.record)
    return;
  int d = on ? 1 : rec_strip_dest();
  if (f.rec_dest == d)
    return;
  /* what is built so far goes where it was meant to */
  flush();
  f.rec_dest = d;
}

void mx_hires_strip(int k) {
  if (!f.record)
    return;
  rec_open();
  f.rec_strip = k;
  if (f.rec_dest == 1 || f.rec_dest == rec_strip_dest())
    return;
  flush();
  f.rec_dest = rec_strip_dest();
}

/* Push the current half into the ring and switch to the other one. The
   push waits for the previous one (the other half), so the half we switch
   to is free. */
static void flush(void) {
  u32 n = (u32)(f.pos - f.half[f.cur]) / 2;
  if (!n)
    return;
  if (f.record) {
    rec_flush(n);
  } else if (f.chain) {
    chain_flush(n);
  } else {
    if (f.paused) { /* VIF1 back from the caller of mx_frame_sync */
      mx_mfifo_restart();
      f.paused = 0;
    }
    u32 t0 = mx_count(), busy = idle_while(ring_full, n);
    mx_mfifo_push(f.half[f.cur], n);
    mx_frame_stats.wait_ring += mx_count() - t0 - busy;
  }
  mx_frame_stats.pushes++;
  mx_frame_stats.qw += n;
  f.cur ^= 1;
  f.pos = f.half[f.cur];
  f.end = f.pos + 2 * (f.half_qw - (u32)f.chain);
}

/* Everything built so far goes to VIF1 now. */
static void kick(void) {
  flush();
  submit();
}

void mx__frame_kick(void) {
  f.noidle = 1;
  kick();
  f.noidle = 0;
}
int mx__frame_chain(void) { return f.chain; }

static void unlock_all(void);
void mx_frame_stop(void) {
  kick();
  if (f.record) {
    mx__hires_stop();
    f.record = 0;
  } else if (f.chain) {
    mx_dmaq_release(&f.q);
    if (mx__frame3_stop)
      mx__frame3_stop();
  } else if (!f.paused) {
    mx_mfifo_push_wait();
    mx_mfifo_stop();
  }
  f.paused = 0;
  f.stopped = 1;
  mx_gs.counting = 0;
  /* no frame reads anything any more (the frame counters start again):
     what waited for one is unlocked now */
  unlock_all();
}

static int q_busy(u32 q) {
  struct mx_dmaq *dq = (struct mx_dmaq *)(uintptr_t)q;
  return !mx_event_done((mx_event){dq, dq->issued});
}
static int ring_busy(u32 arg) {
  (void)arg;
  return mx_dma_busy(MX_CH_FROMSPR) || mx_mfifo_used() || MX_DMA_REG(MX_CH_VIF1, QWC);
}
static int vif1_busy(u32 arg) {
  (void)arg;
  return mx_dma_busy(MX_CH_VIF1) ||
         (MX_R32(MX_VIF_VIF1_STAT) & (u32)((MX_VIF_STAT_VPS_MASK << MX_VIF_STAT_VPS_SHIFT) |
                                           (MX_VIF_STAT_FQC_MASK << MX_VIF_STAT_FQC_SHIFT)));
}

int mx_frame_sync(void) {
  if (f.record)
    return -1;
  mx_frame_commit(mx_e_cnt(mx_frame_reserve(1), 0, mx_vif_flush(), mx_vif_nop()));
  kick();
  if (f.chain) {
    spin(q_busy, (u32)(uintptr_t)&f.q, "mx_frame_sync: the VIF1 stream not sent");
  } else {
    /* the push into the ring done, the ring drained, then the drain (which
       holds on the empty ring, its DMA never ends) stopped: the next push
       starts it again (flush) */
    spin(ring_busy, 0, "mx_frame_sync: the ring not drained");
    mx_mfifo_stop();
    f.paused = 1;
  }
  /* the FIFO empty and VIF1 idle (past the FLUSH) */
  spin(vif1_busy, 0, "mx_frame_sync: VIF1 not idle");
  /* the PATH3 queue (GIF) too: the caller may use the GIF channel */
  if (mx__frame3_q)
    spin(q_busy, (u32)(uintptr_t)mx__frame3_q, "mx_frame_sync: the PATH3 stream not sent");
  return 0;
}

/* Before this program lets another in front (proc.c: mx_proc_spawn,
   mx_proc_front): what it has sent is drawn, so that the other finds VIF1
   and the GIF idle. In hires mode the passes' pipeline is paused (sent
   out, then stopped; started again at the next frame). Nothing after
   mx_frame_stop (all was drawn then; after beam racing a sync would wait
   on a queue whose channel interrupt is gone: a shell that left 1080i hung
   at a launch). 1 when the hires pipeline was paused: the records waiting,
   and the texture uploads they carried, are dropped, so the caller takes
   the graphics up again (mx__frame_lost) even when no other process had
   them (the home button without a menu: gs/home.c). */
void mx__hires_pause(void);
int mx__frame_yield(void) {
  if (f.half[0] && f.record && !f.stopped) {
    mx__hires_pause();
    return 1;
  }
  if (!f.half[0] || f.record || f.stopped || mx_frame_sync() < 0)
    return 0;
  u32 t0 = mx_count();
  while (mx_gs.frames_done != mx_gs.frames && mx_count() - t0 < MX_EE_HZ / 10)
    mx_sleep_us(1000);
  return 0;
}

/* The graphics were another process's since this program's last frame, or
   were reset (kernel version 34, src/gs/home.c at a frame boundary): VIF1,
   the GIF and the stream's DMA as at its start, the frames sent counted as
   shown, and what was in VU and GS memory forgotten: the microprograms are
   sent again when next used (mx_frame_mpg), the texture cache is empty, the
   texture buffers free, the DMA queues' segments counted as done (their end
   interrupts went to no one: the drawing hardware's are the process in
   front's only). In hires mode the passes' pipeline starts again at the
   next frame. Then the program's own function, for what it keeps there
   itself. Nothing after mx_frame_stop: the next set-up starts all anew. */
/* <mx/draw.h>'s sessions: their lost functions, called by mx__frame_lost */
#define DRAW_SESSIONS 4
static const struct mx_draw_ops *draw_ops[DRAW_SESSIONS];
int mx_draw_open(const struct mx_draw_ops *ops) {
  for (int i = 0; i < DRAW_SESSIONS; i++)
    if (!draw_ops[i]) {
      draw_ops[i] = ops;
      return i;
    }
  return -1;
}
void mx_draw_close(int id) {
  if (id >= 0 && id < DRAW_SESSIONS)
    draw_ops[id] = 0;
}
static void draw_lost(void) {
  for (int i = 0; i < DRAW_SESSIONS; i++)
    if (draw_ops[i] && draw_ops[i]->lost)
      draw_ops[i]->lost(draw_ops[i]->arg);
}
extern void mx__hud_lost(void) __attribute__((weak));
extern void mx_vcache_reset(void) __attribute__((weak));
void mx__gs_lost(void);
void mx__dmaq_lost(void);
void mx__frame_lost(void) {
  if (!f.half[0] || f.stopped)
    return;
  mx__dmaq_lost(); /* first: the pause below sends out what is queued */
  if (f.record)
    mx__hires_pause();
  mx_vif_reset(1);
  MX_R32(MX_GIF_CTRL) = 1; /* RST */
  mx__gs_lost();
  if (f.record) {
    /* nothing more: the pipeline starts again with the next record */
  } else if (!f.chain) {
    mx_mfifo_restart();
    f.paused = 0;
  }
  f.presenting = 0;
  mx_vu_forget(0);
  mx_vu_forget(1);
  mx__frame_tex_forget();
  if (mx_vcache_reset)
    mx_vcache_reset();
  if (mx__hud_lost)
    mx__hud_lost();
  draw_lost();
}

u32 mx_frame_room(void) { return f.half_qw - (u32)f.chain; }

u64 *mx_frame_reserve(u32 qwc) {
  if (qwc > mx_frame_room()) {
    /* it would run past the half, and in chain mode past its slot */
    mx_printf("mx_frame_reserve: %u quadwords, a half has room for %u (from %p)\n", qwc,
              mx_frame_room(), __builtin_return_address(0));
    mx_exit(254);
  }
  if (f.pos + 2 * qwc > f.end)
    flush();
  return f.pos;
}

void mx_frame_commit(u64 *end) { f.pos = end; }

int mx_frame_ready(void) {
  if (f.record)
    return mx__hires_ready();
  /* frame n draws into the buffers of frame n - d, which are free once
     frame n - d + 1 is shown (vsync off: drawn, as it is shown at its
     FINISH) */
  u32 n = mx_gs.frames, d = mx_gs.ndisp ? mx_gs.ndisp : 2;
  if (n < d)
    return 1;
  return f.novsync ? mx_gs.frames_done >= n - d + 1 : mx_gs.shown >= n - d + 2;
}

/* mx_frame_unlock: ranges to unlock and the frame after which (a level's
   texture uploads lock hundreds in one frame) */
#define NUNLOCK 1024
static struct {
  const void *p;
  u32 bytes, frame;
} unlocks[NUNLOCK];
static u32 nunlock;

static void unlock_done(void) {
  u32 k = 0;
  for (u32 i = 0; i < nunlock; i++) {
    if (mx_gs.frames_done > unlocks[i].frame)
      mx_vm_unlock(unlocks[i].p, unlocks[i].bytes);
    else
      unlocks[k++] = unlocks[i];
  }
  nunlock = k;
}

static void unlock_all(void) {
  for (u32 i = 0; i < nunlock; i++)
    mx_vm_unlock(unlocks[i].p, unlocks[i].bytes);
  nunlock = 0;
}

static int unlocks_full(u32 arg) {
  (void)arg;
  unlock_done();
  return nunlock == NUNLOCK;
}

void mx_frame_unlock(const void *p, u32 bytes) {
  if (!mx_is_vm(p))
    return;
  if (nunlock == NUNLOCK) {
    kick(); /* what is built so far, so frames get done */
    spin(unlocks_full, 0, "mx_frame_unlock: 1024 ranges waiting");
  }
  unlocks[nunlock].p = p, unlocks[nunlock].bytes = bytes, unlocks[nunlock].frame = mx_gs.frames;
  nunlock++;
}

u32 mx_frame_begin_n(void) {
  mx__home_poll();
  unlock_done();
  if (!mx_frame_ready()) {
    /* the buffer of frame n - 2 is shown until frame n - 1 replaces it;
       push what is built so far so the GS has it meanwhile */
    kick();
    u32 t0 = mx_count(), busy = idle_while(not_ready, 0);
    mx_trace(MX_TR_WAIT_BEGIN, 0x100);
    sleep_while(not_ready, 0, "the frame's buffers not free");
    mx_trace(MX_TR_WAIT_END, 0x100);
    mx_frame_stats.wait_buffer += mx_count() - t0 - busy;
  }
  /* the frame's layout from here (mx_gs.w, mx_hires_frame: mx_hires_widths),
     not from its record's start, the stream's first half: the frame is built
     for that width from its first call on */
  if (f.record)
    mx__hires_layout();
  /* an OS notice's picture into GS memory (kernel version 65, gs/home.c) */
  void mx__osd_frame(void);
  mx__osd_frame();
  return mx_gs.frames;
}

int mx_frame_begin(u32 r, u32 g, u32 b) {
  int buf = (int)(mx_frame_begin_n() & 1);
  u64 *c = mx_frame_direct(14);
  c = mx_gs_e_draw_env(c, buf, 0);
  c = mx_gs_e_clear(c, r, g, b, 1);
  mx_frame_commit(c);
  return buf;
}

u64 *mx_frame_direct(u32 qwc) {
  u64 *c = mx_frame_reserve(qwc + 1);
  return mx_e_cnt(c, qwc, 0, mx_vif_direct(qwc));
}

void mx_frame_target(const struct mx_rt *t, int ctx) {
  /* the batches before it are drawn into the old target first */
  u64 *c = mx_frame_reserve(6);
  c = mx_e_cnt(c, 5, mx_vif_flush(), mx_vif_direct(5));
  mx_frame_commit(mx_rt_e_env(c, t, ctx, 1));
}

void mx_frame_texflush(void) {
  u64 *c = mx_frame_reserve(3);
  c = mx_e_cnt(c, 2, mx_vif_flush(), mx_vif_direct(2));
  c = mx_e_ad_tag(c, 1, 1);
  mx_frame_commit(mx_e_ad(c, MX_GS_REG_TEXFLUSH, 0));
}

void mx_frame_wait_path3(void) {
  u64 *c = mx_frame_reserve(1);
  mx_frame_commit(mx_e_cnt(c, 0, mx_vif_flusha(), 0));
}

/* The frame's FINISH. Counted before anything after it can be pushed: the
   FINISH interrupt only counts frames that were submitted. */
static void finish(void) {
  if (f.record) {
    /* no FINISH: the record ends with a RET (written past the DMA's
       quadwords, through the uncached segment) and goes to hires.c */
    flush();
    rec_open();
    mx_dma_wait(MX_CH_FROMSPR);
    for (u32 d = 0; d < 2 + f.rec_strips; d++) {
      u64 *t = (u64 *)MX_UNCACHED(f.rec_at[d]);
      t[0] = mx_dmatag(MX_TAG_RET, 0, MX_PADDR_NONE, 0);
      t[1] = 0;
    }
    if (f.rec_strips)
      mx__hires_strips_end(&f.rec_at[2]);
    mx__hires_end(f.rec_at[0] + 16, f.rec_at[1] + 16, f.rec_full);
    f.rec_open = 0;
    f.rec_dest = 0;
    f.rec_strip = -1;
    mx_gs.frames++;
    return;
  }
  /* the PATH3 stream's packets of the frame first */
  if (mx__frame3_end)
    mx__frame3_end();
  u64 *c = mx_frame_reserve(3);
  c = mx_e_cnt(c, 2, mx_vif_flush(), mx_vif_direct(2));
  c = mx_e_ad_tag(c, 1, 1);
  c = mx_e_ad(c, MX_GS_REG_FINISH, 1);
  mx_frame_commit(c);
  mx_gs.frames++;
  mx_gs.counting = 1;
}

void mx_frame_present(void) {
  finish();
  /* VIF1 stops here; the vblank handler (mx_gs) lets it go on */
  mx_frame_commit(
      mx_e_cnt(mx_frame_reserve(1), 0, 0, mx_vif_mark(mx_gs.frames & 0x7FFF) | MX_VIF_IBIT));
  f.presenting = 1;
}

void mx_frame_end(void) {
  if (!f.presenting)
    finish();
  f.presenting = 0;
  kick();
}

/* ---- VU1 ------------------------------------------------------------------- */

static u32 buf_qw(const struct mx_kernel *k) { return (1024 - k->data_qw) / 2; }

u32 mx_frame_vu1_max_items(const struct mx_kernel *k, u32 uni_qw) {
  return (buf_qw(k) - 2 - uni_qw) / (k->item_qw + k->out_qw);
}

void mx_frame_vu1_setup(const struct mx_kernel *k) {
  u64 *c = mx_frame_reserve(2);
  c = mx_e_cnt(c, 1, mx_vif_base(k->data_qw), mx_vif_offset(buf_qw(k)));
  c = mx_e_vif4(c, mx_vif_stcycl(1, 1), 0, 0, 0);
  mx_frame_commit(c);
}

void mx_frame_mpg(const void *code, u32 bytes, u32 addr) {
  if (mx_vu_resident(1, code, bytes, addr))
    return;
  u64 *c = mx_frame_reserve(bytes / 2048 + 4);
  c = mx_e_cnt(c, 0, mx_vif_flushe(), 0);
  mx_frame_commit(mx_vu_mpg_tags(c, code, bytes, addr));
  mx_vu_mark_resident(1, code, bytes, addr);
}

void mx_frame_vu1_header(const void *hdr, u32 hdr_qw) {
  u64 *c = mx_frame_reserve(hdr_qw + 1);
  c = mx_e_cnt(c, hdr_qw, mx_vif_flushe(), mx_vif_unpack(MX_UNPACK_V4_32, 0, hdr_qw, 0));
  const u64 *s = hdr;
  for (u32 i = 0; i < hdr_qw; i++)
    c = mx_e_qw(c, s[2 * i], s[2 * i + 1]);
  mx_frame_commit(c);
}

void mx_frame_vu1_batch(const struct mx_kernel *k, u64 giftag, u64 regs, const void *uni,
                        u32 uni_qw, const void *verts, u32 n) {
  u32 qw = n * k->item_qw;
  u64 *c = mx_frame_reserve(3 + uni_qw + (qw + 255) / 256);
  c = mx_e_cnt(c, 1 + uni_qw, 0, mx_vif_unpack(MX_UNPACK_V4_32, 0, 1 + uni_qw, MX_UNPACK_FLG));
  c = mx_e_qw(c, (giftag & ~0x7FFFull) | n, regs);
  const u64 *u = uni;
  for (u32 i = 0; i < uni_qw; i++)
    c = mx_e_qw(c, u[2 * i], u[2 * i + 1]);
  const u8 *d = verts;
  u32 at = 1 + uni_qw;
  while (qw) {
    u32 m = qw > 256 ? 256 : qw;
    c = mx_e_ref(c, d, m, 0, mx_vif_unpack(MX_UNPACK_V4_32, at, m, MX_UNPACK_FLG));
    d += 16 * m;
    at += m;
    qw -= m;
  }
  mx_frame_commit(mx_e_cnt(c, 0, 0, mx_vif_mscal(k->entry)));
}

/* ---- shaders ------------------------------------------------------------------ */

void mx_frame_shader_setup(const struct mx_shader *s) {
  /* the programs' layouts differ: the inputs of s, or the uniforms and the
     table of an indexed one, may be where the GIF still reads a packet of
     the last program */
  u64 *c = mx_frame_reserve(2);
  c = mx_e_cnt(c, 1, mx_vif_flush(), mx_vif_base(0));
  c = mx_e_vif4(c, mx_vif_offset(s->buf_qw), mx_vif_stcycl(1, 1), 0, 0);
  mx_frame_commit(c);
  mx_frame_mpg(s->code, s->code_bytes, s->entry - s->entry_in);
  /* its tables: data memory may hold another program's buffers */
  if (s->const_qw)
    mx_frame_commit(mx_shader_e_consts(mx_frame_reserve(mx_shader_consts_qw(s)), s));
}

/* The context of the last draw: 0 or 1 (by turns, with two). */
static u32 ctx_turn;

/* The context of a draw that has batches (a draw without must not take one:
   see llvm VUEntryABI.md), into the stream. */
static void draw_context(const struct mx_shader *s, u32 prim, const void *uni) {
  ctx_turn = s->nctx > 1 ? ctx_turn ^ 1 : 0;
  u32 ctx = mx_shader_ctx(s, ctx_turn);
  mx_frame_commit(mx_shader_e_context(mx_frame_reserve(mx_shader_context_qw(s)), s, ctx, prim, uni));
}

void mx_frame_shader_idraw(const struct mx_shader *s, u32 prim, const void *uni,
                           const void *const *streams, const struct mx_ibatch *b, u32 n) {
  if (!n)
    return;
  draw_context(s, prim, uni);
  /* a few batches per reserve: one does not take much of a half */
  u32 qw = mx_shader_ibatch_qw(s);
  for (u32 i = 0; i < n; i += 8) {
    u32 k = n - i < 8 ? n - i : 8;
    mx_frame_commit(mx_shader_e_idraw(mx_frame_reserve(k * qw), s, streams, b + i, k, i == 0));
  }
}

void mx_frame_shader_draw(const struct mx_shader *s, u32 prim, const void *uni,
                          const void *const *streams, u32 n) {
  if (!n)
    return;
  u32 size, step, nb = mx_shader_batches(s, prim, n, &size, &step);
  const void *at[MX_SHADER_MAX_IN];
  draw_context(s, prim, uni);
  for (u32 b = 0, v = 0; b < nb; b++, v += step) {
    for (u32 i = 0; i < s->nin; i++)
      at[i] = (const u8 *)streams[i] + v * s->in[i].bytes;
    u64 *c = mx_frame_reserve(mx_shader_batch_qw(s));
    mx_frame_commit(mx_shader_e_batch(c, s, at, n - v < size ? n - v : size, b == 0));
  }
}

void mx_frame_call(const struct mx_chain *ch) {
  if (!f.chain) {
    mx_printf("mx_frame_call: the frame stream is an MFIFO (mx_frame_init_chain)\n");
    return;
  }
  mx_frame_commit(mx_e_call_chain(mx_frame_reserve(1), ch));
}

void mx_frame_shader_call(const struct mx_shader *s, u32 prim, const void *uni,
                          const struct mx_chain *mesh) {
  /* no batches: no context (draw_context) */
  if (mx_chain_empty(mesh))
    return;
  if (f.chain)
    draw_context(s, prim, uni);
  mx_frame_call(mesh);
}

static u32 comp_hdr[16 * 4] MX_ALIGNED(16);

int mx_frame_vu1_compute(const struct mx_kernel *k, const void *hdr, const void *data, u32 n,
                         void *dst, void *spr, u32 spr_bytes) {
  mx_frame_commit(mx_e_cnt(mx_frame_reserve(1), 0, mx_vif_flush(), 0));
  mx_frame_mpg(k->code, k->code_bytes, k->entry);
  /* the header with the count, copied into the stream */
  const u32 *h = hdr;
  for (u32 i = 0; i < k->hdr_qw * 4; i++)
    comp_hdr[i] = h[i];
  comp_hdr[k->count_qw * 4] = n;
  u32 qw = n * k->item_qw;
  u64 *c = mx_frame_reserve(k->hdr_qw + 3 + (qw + 255) / 256);
  c = mx_e_cnt(c, k->hdr_qw, 0, mx_vif_unpack(MX_UNPACK_V4_32, 0, k->hdr_qw, 0));
  for (u32 i = 0; i < k->hdr_qw; i++)
    c = mx_e_w4(c, comp_hdr[4 * i], comp_hdr[4 * i + 1], comp_hdr[4 * i + 2], comp_hdr[4 * i + 3]);
  const u8 *d = data;
  u32 at = k->data_qw;
  while (qw) {
    u32 m = qw > 256 ? 256 : qw;
    c = mx_e_ref(c, d, m, 0, mx_vif_unpack(MX_UNPACK_V4_32, at, m, 0));
    d += 16 * m;
    at += m;
    qw -= m;
  }
  c = mx_e_cnt(c, 0, mx_vif_mscal(k->entry), mx_vif_flushe());
  /* stop after the program has ended, until the EE has read the results */
  c = mx_e_cnt(c, 0, mx_vif_nop() | MX_VIF_IBIT, 0);
  mx_frame_commit(c);
  kick();
  u32 t0 = mx_count();
  /* INT: the NOP with the I-bit is done (VIS follows on the PS2, not on
     PCSX2): the program has ended */
  while (!(MX_R32(MX_VIF_VIF1_STAT) & (MX_BIT(VIF_STAT_VIS) | MX_BIT(VIF_STAT_INT))))
    if (mx_count() - t0 > 300000000u)
      return -1;
  mx_vu1_read_dma(dst, k->data_qw, n * k->item_qw, spr, spr_bytes);
  MX_R32(MX_VIF_VIF1_FBRST) = (u32)MX_BIT(VIF_FBRST_STC);
  return 0;
}

/* ---- textures --------------------------------------------------------------- */

static u32 tex_pk[2][64] MX_ALIGNED(64);
static u32 tex_mip_pk[2][512] MX_ALIGNED(64);
/* with the PATH3 stream: each buffer's upload in its GIF queue */
static mx_event tex_ev[2][2];
static u8 tex_ev_on[2][2];

void mx__frame_tex_forget(void) {
  for (int k = 0; k < 2; k++)
    tex_ev_on[k][0] = tex_ev_on[k][1] = 0;
}

/* Wait until buffer (kind, slot) is free; -1 on a timeout. */
static int tex_wait(int kind, int slot) {
  if (!mx__frame3_q)
    return mx_dma_wait(MX_CH_GIF);
  if (tex_ev_on[kind][slot])
    mx_event_wait(tex_ev[kind][slot]);
  return 0;
}

static void tex_send(int kind, int slot, const void *chain) {
  if (mx__frame3_q) {
    tex_ev[kind][slot] = mx_dmaq_chain(mx__frame3_q, chain, 0);
    tex_ev_on[kind][slot] = 1;
  } else {
    mx_dma_chain(MX_CH_GIF, chain, 0);
  }
}

int mx_frame_texture(int slot, u32 dbp, u32 dbw, u32 psm, u32 w, u32 h, const void *data) {
  if (tex_wait(0, slot & 1) < 0)
    return -1;
  struct mx_pkt p;
  mx_pkt_begin(&p, tex_pk[slot & 1], sizeof tex_pk[0], 0);
  mx_pkt_cnt(&p, 0, 0);
  mx_gs_upload(&p, dbp, dbw, psm, 0, 0, w, h, data);
  mx_pkt_end(&p, 0, 0);
  if (mx_pkt_finish(&p) < 0)
    return -1;
  mx_pkt_writeback(&p);
  tex_send(0, slot & 1, tex_pk[slot & 1]);
  return 0;
}

int mx_frame_tex_upload(int slot, const struct mx_tex *t, const void *const *data) {
  if (tex_wait(1, slot & 1) < 0)
    return -1;
  struct mx_pkt p;
  mx_pkt_begin(&p, tex_mip_pk[slot & 1], sizeof tex_mip_pk[0], 0);
  mx_pkt_cnt(&p, 0, 0);
  for (u32 n = 0; n < t->levels; n++)
    mx_tex_upload(&p, t, n, data[n]);
  mx_pkt_end(&p, 0, 0);
  if (mx_pkt_finish(&p) < 0)
    return -1;
  mx_pkt_writeback(&p);
  tex_send(1, slot & 1, tex_mip_pk[slot & 1]);
  return 0;
}
