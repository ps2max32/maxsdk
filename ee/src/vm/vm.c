/* Virtual memory (<mx/vm.h>, docs/vm.md).

   VM is MX_VM_BASE + npages 32 KiB pages (the VM window: the program and
   malloc), and pieces of the region MX_VM_REGION_BASE..LIMIT, given out in
   whole 2 MiB: mapped files (mx_vm_map_file: read from their files and
   never written) and heaps of pages (mx__vm_va_take). The tables are in two
   levels: a directory for each address space (dir, an entry for each 2 MiB
   of the VM window and then of the region: va_page, page_va) and leaves of
   64 pages, made when the first page of theirs is touched (leaf_need) and
   kept in blocks of 1 KiB cut from frames (blk_take). An entry without a
   leaf names zero_leaf: no page of it resident, mapped or pinned, so
   reading the tables needs no test; nothing writes there. A page is one TLB entry, both of
   its 16 KiB halves (PageMask 16 KiB) valid: an entry with a V = 0 half
   hangs the PS2 (the TLB invalid exception, probe/p19_tlb.c), so a page is
   either in the TLB whole or not at all, and every miss is a refill. The
   TLB is written with tlbwi only, at entries
   TLB_FIRST..47 in turn, with a table of what each holds: PCSX2 keeps
   Random at 0 (tlbwr would overwrite the scratchpad's entry 0) and its tlbp
   finds nothing. The BIOS's own entries 0..21 (scratchpad, I/O, main
   memory cached) stay; its 9 entries of uncached main memory (22..30) and
   8 of UCAB (31..38) become one each (22, 23: 16 MiB halves), so the VM
   has 24..47 (tlb_init).

   Per page (struct vm_leaf, through LO(), FRAME_OF(), ...): lo is its
   EntryLo0 when mapped (V set; EntryLo1 is the next 16 KiB), frame_of its
   frame, slot_of its slot in the swap file, flags and pins. Per frame:
   page_of[]. A page is
   - not resident: no frame; zero (never written out) or in its slot;
   - resident and mapped: may be in the TLB, REF set; writable once written
     (D), or always when dirty tracking is off;
   - resident, not mapped: the clock took it out of the TLB to see whether
     it is used again;
   - busy: being written to or read from the swap file.

   The exception (mx__vm_exception, at EXL = 1) does as little as it can:
   it refills the TLB, marks a page dirty and maps a resident page again.
   Everything else (a new page's zero fill, eviction by the clock: second
   chance, the swap file) is done by mx__vm_slow in the faulting thread,
   under the VM lock, with interrupts on.
   Thread code changes the tables with interrupts off; the exception can
   come at any time between those sections and sees a page as busy while
   its frame is in transit. */

#include <mx/bios.h>
#include <mx/debug.h>
#include <mx/mx.h>
#include <mx/sif.h>
#include <mx/string.h>
#include <mx/thread.h>
#include <mx/timer.h>
#include <mx/vm.h>

#include "vm_int.h"
#include "lz4.h"
#include <mxswap.h>

/* the swap file on the IOP (below, at swap_io1) */
static int xs_open(int fd, const char *path);
static void xs_close(int fd);
static u32 slot_limit;
void mx__vm_frames_owner(void *p, u32 bytes, u32 space);

void mx__thread_keep(int id); /* thread.c: mx_exit leaves it */

#define PAGE MX_VM_PAGE
#define PAGE_SHIFT 15
#define HALF (PAGE / 2)
#define PM16K 0x6000u
#define PM4K 0u
#define BLK 8192u /* with a trace: what a TLB entry maps (PageMask 4 KiB) */
#define BPP (PAGE / BLK)
#define TLB_FIRST VMF_TLB_FIRST /* 24 */
#define PM16M 0x01FFE000u
#define TLB_N 48
#define FRAME_TAKEN 0xFFFFu  /* page_of: taken, its page not there yet */
#define FRAME_PINNED 0xFFFEu /* page_of: pinned memory (<mx/mem.h>), out of the pool */

/* EntryLo bits */
#define LO_G 1u
#define LO_V 2u
#define LO_D 4u
#define LO_CACHED (3u << 3)

/* page flags */
#define PG_DIRTY 1 /* written since its frame was last written out */
#define PG_REF 2   /* mapped since it came in (the trace's pins) */
#define PG_BUSY 4  /* in transit to or from the swap file */
#define PG_SWAP 8  /* its slot holds it */
#define PG_FILE 16 /* a file holds it (the program's ELF until PG_SWAP, a mapped file) */
#define NSEG 64    /* 4 segments of the program's ELF, 60 mapped files */
#define PG_RAW 32  /* pinned to be overwritten whole: its frame not filled */
#define PG_LOST 64 /* it was in a swap file whose device went (mx__vm_swap_gone) */

/* The tables' pages: the whole VM window's first (VM_PAGES, of which a
   space uses npages), then the region's (REG_PAGES). A leaf is LEAF_PAGES
   of them, 2 MiB of addresses, and the region is given out in pieces of
   that size (piece[]), so a leaf of the region is one mapped file's or one
   heap's. */
#define LEAF_PAGES 64u
#define VM_PAGES ((MX_VM_LIMIT - MX_VM_BASE) / MX_VM_PAGE)
#define REG_PAGES ((MX_VM_REGION_LIMIT - MX_VM_REGION_BASE) / MX_VM_PAGE)
/* then a core's fast part while its process is not in front (mx OS plan
   step 6, part 5): the core's addresses, 0 up to the kernel's, as pages
   (CORE_PG0 + va / PAGE) on the frames they had (mx__vm_core_split) */
#define CORE_PG0 (VM_PAGES + REG_PAGES)
#define CORE_PAGES ((MX_CORE_HI / MX_VM_PAGE + LEAF_PAGES - 1) / LEAF_PAGES * LEAF_PAGES)
#define NDIR ((VM_PAGES + REG_PAGES + CORE_PAGES) / LEAF_PAGES)
#define NPIECE (REG_PAGES / LEAF_PAGES)
#define PIECE_HEAP 0xFFu /* piece[]: a heap's (mx__vm_va_take) */

/* What the VM has of one address space (mx OS plan, the address space
   plan's phase 3a): its pages' tables, the files its pages come from, what
   it has of the region. The frames, the swap file and the threads are the
   VM's, below. */
struct vm_space {
  u32 id;    /* its index in spaces */
  u32 npages; /* pages of the VM window it uses */
  u32 nreg;   /* pages of the region it may use (0: none: the kernel's own space) */
  struct vm_leaf *dir[NDIR]; /* each 64 pages' leaf, or &zero_leaf */
  int code; /* the program runs code from VM (ee/src/vm/image.c) */
  /* pages read from files (PG_FILE): the segments of a program linked
     into VM (its ELF) and the mapped files; fd -1: a free entry */
  u32 nseg;
  struct {
    u32 pg, npg, filesz, offset;
    int fd;
  } seg[NSEG];
  /* each 2 MiB of the region: 0 free, a mapped file's (its seg + 1), or a
     heap's (PIECE_HEAP) */
  u8 piece[NPIECE];
  u32 max_frames; /* 0, or the most frames it holds (its mx_vm_config.frames
                     beside another space): above, one of its own pages goes */
  int hist;       /* its refills are counted for each page (mx_vm_refill_hist) */
  /* its core's fast part as pages (mx__vm_core_split): core_n pages from
     core_va, whose own frames are from core_f0 (they come back there) */
  u32 core_va, core_n, core_f0;
};
#define MAX_SPACES 6
/* In the VM's own memory (a kernel's: every process's threads read them),
   not in frames: a space costs no memory until its pages are touched. */
static struct vm_space space_mem[MAX_SPACES];
#define space0 space_mem[0]
static struct vm_space *vs = &space0; /* the running thread's (mx__vm_space_switch) */
/* pages read without the lock (place_s) */
#define NTRANSIT 8
static struct {
  struct vm_space *s; /* 0: free */
  u32 pg, f;
  int tid; /* the thread reading it */
} transit[NTRANSIT];
static int pager_tid = -1;
static void busy_wait(void);
static u32 bwaiters; /* threads in busy_wait */
static int bsema = -1;
/* What a directory entry without a leaf names. Never written (zero_check). */
static struct vm_leaf zero_leaf MX_ALIGNED(16);
static u8 zero_blk[512]; /* its bslot and seen (a trace) */
#define LEAF(s, pg) ((s)->dir[(pg) / LEAF_PAGES])
#define LO(s, pg) (LEAF(s, pg)->lo[(pg) % LEAF_PAGES])
#define STAMP(s, pg) (LEAF(s, pg)->stamp[(pg) % LEAF_PAGES])
#define FRAME_OF(s, pg) (LEAF(s, pg)->frame_of[(pg) % LEAF_PAGES])
#define SLOT_OF(s, pg) (LEAF(s, pg)->slot_of[(pg) % LEAF_PAGES])
#define FLAGS(s, pg) (LEAF(s, pg)->flags[(pg) % LEAF_PAGES])
#define PINS(s, pg) (LEAF(s, pg)->pins[(pg) % LEAF_PAGES])
/* every page that has a leaf */
#define FOR_PAGES(s, pg)                                                                   \
  for (u32 li_ = 0; li_ < NDIR; li_++)                                                     \
    if ((s)->dir[li_] != &zero_leaf)                                                       \
      for (u32 pg = li_ * LEAF_PAGES, e_ = pg + LEAF_PAGES; pg < e_; pg++)
/* the space whose page the writer writes now (0: none): it does not go
   meanwhile (mx__vm_space_free waits) */
static struct vm_space *volatile wspace;
/* the space whose program asked for the writer (0: the first's, by
   mx_vm_init): with it gone nothing is written ahead */
static struct vm_space *wfor;
/* every space; a frame's page is of spaces[frame_space[f]] (one LRU over
   all of them: oldest, evict, the writer) */
static struct vm_space *spaces[MAX_SPACES] = {&space0};
/* The kernel's VM, made at its boot (mx OS plan 4e, mx__vm_boot): space0 is
   the kernel's, of one page and nothing of the region; the spaces of
   programs (mx__vm_space_new) have the region, and without a size of their
   own 128 MiB with a swap file, the frames without */
static int boot0;
/* the swap file's slots, taken (slot_take, below) */
#define MAX_SLOTS 8192u /* 256 MiB */
static u32 slot_bits[MAX_SLOTS / 32];
int mx__vm_uses_fd(int fd);

static struct {
  int active;
  u32 nframes;
  u8 *frames;
  u16 *page_of;
  u8 *frame_space; /* the space of each frame's page */
  u32 bpp;              /* TLB entries a page can have: 1, BPP with a trace */
  u32 nfree;
  /* no free frame below it (mx OS plan step 6, part 3): single frames are
     taken from the bottom, runs (pin_run) from the top, so that a run for
     a core's large pages finds fewer pages in its way */
  u32 free_hint;
  u32 moves; /* pages moved out of a run's way (vacate) */
  u32 st_live_freed; /* mx__vm_space_free of a space that was live again (mx__vm_live_freed) */
  int dbit;
  int fd;
  u32 nslots;
  int lock;
  struct mx_vm_stats st;
  u32 modified_seen;
  int wsema;        /* wakes the writer thread; -1: none */
  int swapsema;     /* the swap file's seek and transfer (swap_io) */
  u32 clean_frames; /* what it keeps free or clean */
  u32 pinned_frames;    /* frames out of the pool as pinned memory */
  struct {
    u32 *buf, cap, n, lost;
    u8 *seen; /* per block, this interval: epoch << 2 | written << 1 | read */
    u32 epoch, ms, every_ms, cyc, t_last;
  } tr; /* the trace (mx_vm_config.trace) */
} vm;

/* tlb.S's fast refill reads it (vm_int.h) */
struct mx__vm_fast mx__vm_fast MX_ALIGNED(16);
#define F mx__vm_fast
_Static_assert(VMF_BASE_PAGE == MX_VM_BASE >> PAGE_SHIFT, "tlb.S");


_Static_assert(VMF_REG_PAGE == MX_VM_REGION_BASE >> PAGE_SHIFT, "tlb.S");
_Static_assert(VMF_VM_PAGES == VM_PAGES && (1u << VML_SHIFT) == LEAF_PAGES, "tlb.S");
_Static_assert(NSEG < PIECE_HEAP, "piece[]");

static u32 page_va(u32 pg) {
  if (pg >= CORE_PG0)
    return (pg - CORE_PG0) * PAGE;
  return pg < VM_PAGES ? MX_VM_BASE + pg * PAGE : MX_VM_REGION_BASE + (pg - VM_PAGES) * PAGE;
}
static int is_core_pg(u32 pg) { return pg >= CORE_PG0; }

/* What piece[] says of a page of the region: 0 not in use, PIECE_HEAP a
   heap's, else the mapped file's seg + 1 (the pages of its last 2 MiB after
   the file's end are not in use) */
static u32 piece_of(const struct vm_space *s, u32 pg) {
  if (pg < VM_PAGES || pg - VM_PAGES >= s->nreg)
    return 0;
  u32 k = s->piece[(pg - VM_PAGES) / LEAF_PAGES];
  if (k && k != PIECE_HEAP && pg - s->seg[k - 1].pg >= s->seg[k - 1].npg)
    return 0;
  return k;
}

/* The page of va, or ~0 (outside the VM window in use and the region's
   pieces in use). */
static u32 va_page(u32 va) {
  if (va - MX_VM_BASE < vs->npages * PAGE)
    return (va - MX_VM_BASE) >> PAGE_SHIFT;
  if (va - vs->core_va < vs->core_n * PAGE)
    return CORE_PG0 + (va >> PAGE_SHIFT);
  u32 pg = VM_PAGES + ((va - MX_VM_REGION_BASE) >> PAGE_SHIFT);
  return va >= MX_VM_REGION_BASE && piece_of(vs, pg) ? pg : ~0u;
}

/* a page of a mapped file: read-only */
static int is_mapped_s(const struct vm_space *s, u32 pg) {
  u32 k = piece_of(s, pg);
  return k && k != PIECE_HEAP;
}
static int is_mapped(u32 pg) { return is_mapped_s(vs, pg); }

/* The TLB entry of a page (with a trace: of each of its blocks, bi = page *
   BPP + block), 0: none; and what the trace saw of a block. */
static u8 *pslot(struct vm_space *s, u32 bi);
#define PSLOT(s, bi) (*pslot(s, bi))
static u8 *seen_at(u32 bi);
#define SEEN(bi) (*seen_at(bi))

void mx__vm_code(void) { vs->code = 1; }

/* A frame got new contents (written through the D-cache, or by DMA): with
   code in VM, out of the D-cache and the I-cache before the page is mapped.
   The I-cache is indexed by the virtual address, and every page starts at
   the same index, so a line of the frame's page before could still hit.
   Thread code with interrupts on (positive syscalls turn them on). */
static void code_sync(void) {
  if (vs->code) {
    mx_dcache_flush_all();
    mx_icache_invalidate_all();
  }
}

/* tlb.S */
void mx__vm_vector(void);
void mx__vm_resume_k(void);
void mx__vm_resume(struct mx__vm_x *f) __attribute__((noreturn));
void mx__vm_slow(struct mx__vm_x *f) __attribute__((noreturn, used));
int mx__vm_exception(struct mx__vm_x *x) __attribute__((used));
struct mx__vm_x mx__vm_xs MX_ALIGNED(16);
u8 mx__vm_xstack[8192] MX_ALIGNED(16);

int mx_vm_active(void) { return vm.active; }
u32 mx_vm_size(void) { return vs->npages * PAGE; }

static u8 *frame_ptr(u32 f) { return vm.frames + f * PAGE; }
/* The frames of the cores split into pages (mx__vm_core_split): each one's
   page comes back to it (mx__vm_core_join), so no pinned run or pinned page
   is put there meanwhile (pin_run, find_run, mx_vm_pin). */
#define HOME_FRAMES 1024
static u32 home_bits[HOME_FRAMES / 32];
static int is_home(u32 f) { return f < HOME_FRAMES && (home_bits[f / 32] >> (f % 32) & 1); }
static void home_set(u32 f, int on) {
  if (f < HOME_FRAMES)
    home_bits[f / 32] = on ? home_bits[f / 32] | 1u << (f % 32) : home_bits[f / 32] & ~(1u << (f % 32));
}
static int pin_run(u32 n, u32 align);
static void vacate(u32 fr, u32 lo, u32 hi);
static int page_in(u32 f);
/* A frame, marked taken, that is no split core's own (is_home): a free
   one, else one whose page moves elsewhere (pin_run, vacate); -1: none.
   The lock is held. */
static int frame_out_of_homes(void) {
  int was = mx_di();
  for (u32 f = 0; f < vm.nframes; f++)
    if (!vm.page_of[f] && !is_home(f)) {
      vm.page_of[f] = FRAME_TAKEN;
      vm.nfree--;
      mx_irq_restore(was);
      return (int)f;
    }
  mx_irq_restore(was);
  int r = pin_run(1, 1);
  if (r < 0)
    return -1;
  if (page_in((u32)r) >= 0)
    vacate((u32)r, (u32)r, (u32)r + 1);
  was = mx_di();
  vm.page_of[r] = FRAME_TAKEN;
  vm.nfree--;
  mx_irq_restore(was);
  return r;
}

/* frame f is free again: frame_take looks from there. Interrupts off. */
static inline void frame_freed(u32 f) {
  if (f < vm.free_hint)
    vm.free_hint = f;
}

/* ---- the tables' leaves ------------------------------------------------------ */

static u8 *pslot(struct vm_space *s, u32 bi) {
  if (vm.bpp == 1)
    return &LEAF(s, bi)->page_slot[bi % LEAF_PAGES];
  return &LEAF(s, bi / BPP)->bslot[bi % (LEAF_PAGES * BPP)];
}
static u8 *seen_at(u32 bi) { return &LEAF(vs, bi / BPP)->seen[bi % (LEAF_PAGES * BPP)]; }

/* Blocks of BLK_BYTES for the leaves: cut from the VM's first table memory
   (slab[0], mx_vm_init) and then from frames, taken out of the pool one at
   a time (pinned, no space's) and given back when all of a frame's blocks
   are free again. */
#define BLK_BYTES VML_SIZE
#define NSLAB 96
static struct {
  u8 *mem;  /* PAGE bytes, 0: not there */
  u32 used; /* a bit a block */
} slab[NSLAB];
static int frame_take(void);
static u32 evict(void);
static void vm_fatal(const char *what, u32 pg) __attribute__((noreturn));
static int frame_out_of_homes(void);

/* A block, zeroed, or 0 (every slab full). Thread code with the lock held
   (a frame for it may be another page's: evict), or the VM starting. */
static void *blk_take(void) {
  for (;;) {
    int was = mx_di(), room = -1;
    for (int i = 0; i < NSLAB; i++) {
      if (!slab[i].mem)
        room = room < 0 ? i : room;
      else if (slab[i].used != ~0u) {
        u32 b = (u32)__builtin_ctz(~slab[i].used);
        slab[i].used |= 1u << b;
        mx_irq_restore(was);
        void *p = slab[i].mem + b * BLK_BYTES;
        __builtin_memset(p, 0, BLK_BYTES);
        return p;
      }
    }
    mx_irq_restore(was);
    if (room < 0)
      return 0;
    /* not in a split core's own frame (is_home): pinned there for good, it
       would keep that core from being whole again (mx__vm_core_join) */
    int f = frame_out_of_homes();
    u32 fr = f >= 0 ? (u32)f : evict();
    was = mx_di();
    vm.page_of[fr] = FRAME_PINNED;
    vm.frame_space[fr] = 0; /* the VM's: not back to the pool with a program's space */
    vm.pinned_frames++;
    slab[room].mem = frame_ptr(fr);
    slab[room].used = 0;
    mx_irq_restore(was);
  }
}

/* Interrupts off. */
static void blk_give(void *p) {
  for (int i = 0; i < NSLAB; i++)
    if (slab[i].mem && (u32)((u8 *)p - slab[i].mem) < PAGE) {
      slab[i].used &= ~(1u << ((u32)((u8 *)p - slab[i].mem) / BLK_BYTES));
      if (!slab[i].used && i) { /* its frame back to the pool */
        u32 f = (u32)(slab[i].mem - vm.frames) / PAGE;
        slab[i].mem = 0;
        vm.page_of[f] = 0;
        vm.nfree++;
        frame_freed(f);
        vm.pinned_frames--;
      }
      return;
    }
}

/* Page pg of space s has a leaf from now: before anything is written of a
   page that may have none (a page not resident; reading needs none). Its
   pages that come from a file are marked. Thread code with the lock held,
   or the VM starting. */
static void leaf_need(struct vm_space *s, u32 pg) {
  u32 li = pg / LEAF_PAGES;
  if (s->dir[li] != &zero_leaf)
    return;
  struct vm_leaf *l = blk_take();
  u8 *x = l && vm.bpp > 1 ? blk_take() : 0;
  u32 *h = l && s->hist ? blk_take() : 0;
  if (!l || (vm.bpp > 1 && !x) || (s->hist && !h))
    vm_fatal("out of memory for the page tables", pg);
  l->bslot = x ? x : zero_blk, l->seen = x ? x + 256 : zero_blk + 256;
  l->hist = h;
  for (u32 i = 0; i < s->nseg; i++)
    if (s->seg[i].fd >= 0)
      for (u32 q = li * LEAF_PAGES; q < (li + 1) * LEAF_PAGES; q++)
        if (q - s->seg[i].pg < s->seg[i].npg)
          l->flags[q % LEAF_PAGES] = PG_FILE;
  int was = mx_di();
  s->dir[li] = l;
  mx_irq_restore(was);
}

/* Leaf li of space s goes: none of its pages resident, pinned or in the
   TLB, their swap slots given back. Interrupts off. */
static void leaf_drop(struct vm_space *s, u32 li) {
  struct vm_leaf *l = s->dir[li];
  if (l == &zero_leaf)
    return;
  s->dir[li] = &zero_leaf;
  if (l->bslot != zero_blk)
    blk_give(l->bslot);
  if (l->hist)
    blk_give(l->hist);
  blk_give(l);
}

u32 mx__vm_dbg_zero; /* times zero_check found it written */
/* zero_leaf is what it was made as: a write through a directory entry
   without a leaf (a missing leaf_need) is found at the next vblank, not
   as another page's wrong state much later. Interrupts off. */
static void zero_check(void) {
  const u32 *w = (const u32 *)(const void *)&zero_leaf;
  u32 any = 0;
  for (u32 i = 0; i < VML_HIST / 4; i++)
    any |= w[i];
  for (u32 i = 0; i < sizeof zero_blk; i++)
    any |= zero_blk[i];
  if (any || zero_leaf.hist) {
    __builtin_memset(&zero_leaf, 0, VML_HIST + 4);
    __builtin_memset(zero_blk, 0, sizeof zero_blk);
    mx__vm_dbg_zero++;
  }
}

static void space_clear(struct vm_space *s) {
  __builtin_memset(s, 0, sizeof *s);
  for (u32 i = 0; i < NDIR; i++)
    s->dir[i] = &zero_leaf;
}


/* ---- the TLB -------------------------------------------------------------- */

/* The running process's address space (docs/mx-os-plan.md, step 2b): EntryHi's
   ASID. The VM's entries are its (G = 0); the kernel sets it for a libmxk
   program (mx__asid_set), 0 otherwise. EntryHi is also the CPU's ASID: tlbwi
   and tlbr change it, so both set it back. */
u32 mx__asid;

void mx__asid_set(u32 asid) {
  mx__asid = asid & 0xFFu;
  __asm__ volatile("mtc0 %0, $10\n\tsync.p" : : "r"(mx__asid) : "memory");
}

static void tlb_write(u32 i, u32 pm, u32 hi, u32 lo0, u32 lo1) {
  __asm__ volatile("mtc0 %0, $0\n\tmtc0 %1, $5\n\tmtc0 %2, $10\n\tmtc0 %3, $2\n\tmtc0 %4, $3\n\t"
                   "sync.p\n\ttlbwi\n\tsync.p\n\tmtc0 %5, $10\n\tsync.p"
                   :
                   : "r"(i), "r"(pm), "r"(hi), "r"(lo0), "r"(lo1), "r"(mx__asid)
                   : "memory");
}

static void tlb_read(u32 i, u32 *pm, u32 *hi, u32 *lo0, u32 *lo1) {
  __asm__ volatile("mtc0 %4, $0\n\tsync.p\n\ttlbr\n\tsync.p\n\t"
                   "mfc0 %0, $5\n\tmfc0 %1, $10\n\tmfc0 %2, $2\n\tmfc0 %3, $3\n\t"
                   "mtc0 %5, $10\n\tsync.p"
                   : "=&r"(*pm), "=&r"(*hi), "=&r"(*lo0), "=&r"(*lo1)
                   : "r"(i), "r"(mx__asid));
}

/* The core of a process beside the one in front has no TLB entries of its
   own (mx OS plan step 6, part 5): the kernel says where a page of it is
   (mx__core_pa, kproc.c: the physical address of va in the core of the
   process whose space is live, 0 if va is not in one), and a refill there
   takes an entry of the ring for its 32 KiB, marked in core_slot; the
   kernel clears them when it switches away (mx__vm_core_out). */
u32 mx__core_pa(u32 va) __attribute__((weak));
static u8 core_slot[TLB_N];
u32 mx__vm_core_refills; /* for the kernel's log */

/* A TLB entry for something new: the next one in turn, freed of what it
   held. Interrupts off (or at EXL). */
static u32 tlb_take(void) {
  u32 s = F.next_slot;
  core_slot[s] = 0;
  F.next_slot = F.next_of[s];
  u32 old = F.slot_page[s];
  if (old)
    PSLOT(vs, old - 1) = 0;
  F.slot_page[s] = 0;
  return s;
}

/* An entry that matches nothing: in kseg3, V = 0, one address an entry
   above those of the BIOS's unused entries (InitTLB: entry i at
   0xE0000000 + i * 8 KiB on the PS2, (i - 1) * 8 KiB on PCSX2, up to
   0xE005E000), so never two alike. */
static void tlb_clear(u32 s) { tlb_write(s, 0, 0xE0000000u + ((48 + s) << 13), 0, 0); }

/* a refill in such a core: the pair of 16 KiB pages of its 32 KiB, cached
   and writable, under the live ASID */
static void core_refill(u32 va, u32 pa) {
  u32 s = tlb_take();
  u32 lo = (pa & ~0x7FFFu) >> 12 << 6 | 0x1Eu; /* C = 3, D, V, not G */
  tlb_write(s, 0x6000u, (va & ~0x7FFFu) | mx__asid, lo, lo + 0x100u);
  core_slot[s] = 1;
  mx__vm_core_refills++;
}

/* the kernel switches away from the space a core's entries were refilled
   in (kproc.c): those entries out of the TLB. One the fast refill took for
   a VM page since (its slot_page set) is that page's now. Interrupts off. */
void mx__vm_core_out(void) {
  for (u32 i = 0; i < TLB_N; i++)
    if (core_slot[i]) {
      if (!F.slot_page[i])
        tlb_clear(i);
      core_slot[i] = 0;
    }
}

/* With a trace: block b of page pg (mapped) into TLB entry s. Writable
   only once a store to it was seen in this interval, so the first one is
   seen in each (TLB modified). */
static u32 tr_seen(u32 bi) {
  u32 v = SEEN(bi);
  return (v >> 2) == (vm.tr.epoch & 63) ? v & 3 : 0;
}
static void blk_write(u32 s, u32 pg, u32 b) {
  u32 lo = LO(vs, pg) + (b * BLK >> 12 << 6);
  if (vm.dbit && !(tr_seen(pg * BPP + b) & 2))
    lo &= ~LO_D;
  tlb_write(s, PM4K, (page_va(pg) + b * BLK) | mx__asid, lo, lo + (4096 >> 12 << 6));
}

/* A page whose entry is not its own: page_slot names an entry that
   slot_page gives to another page (found 2026-11-13: two pages with one
   entry, an instruction on the one reading the other, refilled each other
   for ever). Counted, the first ones kept (the kind: 1 seen at a sync, 2
   left behind at a vblank, a check no longer made; the page, its entry,
   what slot_page said, the space, the refills so far), and put right: the
   page has no entry.
   The cause found: tlb.S's returns without a SYNC.L, into a CACHE
   instruction (docs/vm.md, Facts); none seen since, the check stays. */
u32 mx__vm_dbg_stale[1 + 4 * 6];
static void stale(u32 kind, u32 bi, u32 s) {
  u32 n = mx__vm_dbg_stale[0]++;
  if (n < 4) {
    u32 *d = mx__vm_dbg_stale + 1 + n * 6;
    d[0] = kind, d[1] = bi, d[2] = s, d[3] = s < TLB_N ? F.slot_page[s] : ~0u, d[4] = vs->id, d[5] = F.refills;
  }
  PSLOT(vs, bi) = 0;
}

/* Page pg's entry as lo[] says: written (a new one if it has none) when
   mapped, taken out of the TLB when not. With a trace, the entries of its
   blocks: those in the TLB rewritten, no new ones (blk_fill). Interrupts
   off (or at EXL). */
static void tlb_sync_s(struct vm_space *s, u32 pg) {
  if (s != vs) {
    /* another space's: none of its pages is in the TLB (cleared at the
       switch, mx__vm_space_switch) */
    for (u32 b = 0; b < vm.bpp; b++)
      PSLOT(s, pg * vm.bpp + b) = 0;
    return;
  }
  u32 lo = LO(vs, pg);
  for (u32 b = 0; b < vm.bpp; b++) {
    u32 bi = pg * vm.bpp + b, s = PSLOT(vs, bi);
    if (s && F.slot_page[s] != bi + 1) {
      stale(1, bi, s);
      s = 0;
    }
    if (!(lo & LO_V)) {
      if (s) {
        tlb_clear(s);
        F.slot_page[s] = 0;
        PSLOT(vs, bi) = 0;
      }
    } else if (vm.bpp > 1) {
      if (s)
        blk_write(s, pg, b);
    } else {
      if (!s) {
        s = tlb_take();
        PSLOT(vs, bi) = (u8)s;
        F.slot_page[s] = (u16)(bi + 1);
      }
      tlb_write(s, PM16K, page_va(pg) | mx__asid, lo, lo + (HALF >> 12 << 6));
    }
  }
}

static void tlb_sync(u32 pg) { tlb_sync_s(vs, pg); }

/* ---- the fault log (mx_vm_trace_restart without a trace) --------------------------- */

/* One space's page faults that made a page resident (zero fill, swap in,
   file in): where, by what instruction, when, how long. In frames taken
   while that space was in use, so they go back to the pool with it. */
#define FLOG_BYTES (2 * PAGE)
static struct {
  struct mx_vm_fault *buf; /* 0: no log */
  struct vm_space *space;
  u32 cap, n, lost;
  u32 us, cyc, t_last; /* the clock: µs since the start */
  u32 epc, src;        /* the fault being handled: its EPC and MX_VM_FAULT_PIN/PAGER */
} flog;

/* Interrupts off. */
static u32 flog_clock(void) {
  u32 c = mx_count();
  flog.cyc += c - flog.t_last;
  flog.t_last = c;
  if (flog.cyc >= MX_EE_HZ / 1000000u) {
    flog.us += flog.cyc / (MX_EE_HZ / 1000000u);
    flog.cyc %= MX_EE_HZ / 1000000u;
  }
  return flog.us;
}

static void flog_push(u32 va_flags, u32 epc, u32 cycles) {
  int was = mx_di();
  if (flog.n < flog.cap) {
    struct mx_vm_fault *e = &flog.buf[flog.n++];
    e->va_flags = va_flags, e->epc = epc;
    e->t_us = flog_clock();
    e->us = cycles / (MX_EE_HZ / 1000000u);
  } else
    flog.lost++;
  mx_irq_restore(was);
}

/* the space's frames are freed: the log with them */
static void flog_drop(struct vm_space *n) {
  if (flog.buf && flog.space == n) {
    int was = mx_di();
    flog.buf = 0, flog.space = 0, flog.cap = 0;
    mx_irq_restore(was);
  }
}

/* ---- the trace ------------------------------------------------------------------- */

static void tr_push(u32 e) {
  if (vm.tr.n < vm.tr.cap)
    vm.tr.buf[vm.tr.n++] = e;
  else if (vm.tr.cap)
    vm.tr.lost++;
}

/* A touch of block bi: recorded once an interval, read or written.
   Interrupts off (or at EXL). */
static void tr_note(u32 bi, int write) {
  u32 had = tr_seen(bi), bit = write ? 2u : 1u;
  if (!(had & bit)) {
    SEEN(bi) = (u8)((vm.tr.epoch & 63) << 2 | had | bit | 1);
    tr_push((write ? (u32)MX_VM_TR_WRITE : (u32)MX_VM_TR_READ) << 30 | bi);
  }
}

/* A touch of va (page pg, mapped): recorded, then its block into the TLB.
   At EXL. */
static void blk_fill(u32 pg, u32 va, int write) {
  u32 b = (va - page_va(pg)) / BLK, bi = pg * BPP + b;
  tr_note(bi, write);
  u32 s = PSLOT(vs, bi);
  if (!s) {
    s = tlb_take();
    PSLOT(vs, bi) = (u8)s;
    F.slot_page[s] = (u16)(bi + 1);
  }
  blk_write(s, pg, b);
}

/* At each vblank: once an interval has passed, a tick, and the VM's
   entries out of the TLB, so that each block touched in the next interval
   is a refill. Interrupts off. */
static void tr_tick(void) {
  u32 c = mx_count();
  vm.tr.cyc += c - vm.tr.t_last;
  vm.tr.t_last = c;
  u32 ms = vm.tr.ms;
  while (vm.tr.cyc >= MX_EE_HZ / 1000) {
    vm.tr.cyc -= MX_EE_HZ / 1000;
    ms++;
  }
  vm.tr.ms = ms;
  static u32 last;
  if (ms - last < vm.tr.every_ms)
    return;
  last = ms;
  for (u32 i = 0; i < TLB_N; i++) {
    u32 q = F.slot_page[i];
    if (q) {
      tlb_clear(i);
      PSLOT(vs, q - 1) = 0;
      F.slot_page[i] = 0;
    }
  }
  if (!(++vm.tr.epoch & 63))
    for (u32 li = 0; li < NDIR; li++)
      if (vs->dir[li] != &zero_leaf)
        __builtin_memset(vs->dir[li]->seen, 0, LEAF_PAGES * BPP);
  tr_push((u32)MX_VM_TR_TICK << 30 | (ms & 0x3FFFFFFFu));
}

int mx__irq_vbon_hook(void (*fn)(void)); /* ee/src/irq/irq.c */
void mx__irq_vbon_unhook(void (*fn)(void));

/* At each vblank: the VM's entries out of the TLB, so a page in use
   refills (and gets a new stamp, for evict) at least once a vblank: 24
   refills, some 4000 cycles. With a trace, its tick does that each
   interval instead. Interrupts off. */
static void vblank(void) {
  if (flog.buf)
    flog_clock(); /* mx_count wraps every 14.6 s */
  if (vm.tr.cap) {
    tr_tick();
    return;
  }
  for (u32 i = 0; i < TLB_N; i++) {
    u32 q = F.slot_page[i];
    if (q) {
      tlb_clear(i);
      PSLOT(vs, q - 1) = 0;
      F.slot_page[i] = 0;
    }
  }
  /* No scan of the tables here (until 2026-11-21: every page's entry,
     stale, and zero_check): it grew with the program's VM, some 90k cycles
     a frame in Quake III. mx__vm_check does both. */
}

void mx_vm_trace_mark(u32 tag) {
  if (flog.buf && flog.space == vs) {
    flog_push(MX_VM_FAULT_MARK, tag, 0);
    return;
  }
  if (!vm.tr.cap)
    return;
  int was = mx_di();
  tr_push((u32)MX_VM_TR_MARK << 30 | (tag & 0x3FFFFFFFu));
  mx_irq_restore(was);
}

void mx_vm_trace_restart(void) {
  if (!vm.tr.cap) {
    /* the fault log of the calling program's space (one space at a time) */
    if (!vm.active || (flog.buf && flog.space != vs))
      return;
    if (!flog.buf) {
      struct mx_vm_fault *b = mx__vm_frames_take(FLOG_BYTES);
      if (!b)
        return;
      int was = mx_di();
      flog.buf = b, flog.space = vs, flog.cap = FLOG_BYTES / sizeof *b;
      mx_irq_restore(was);
    }
    int was = mx_di();
    flog.n = flog.lost = 0;
    flog.us = flog.cyc = 0;
    flog.t_last = mx_count();
    mx_irq_restore(was);
    return;
  }
  int was = mx_di();
  vm.tr.n = vm.tr.lost = 0;
  mx_irq_restore(was);
}

int mx_vm_trace_save(const char *path) {
  if (!vm.tr.cap) {
    if (!flog.buf || flog.space != vs)
      return -1;
    int was = mx_di();
    u32 n = flog.n, lost = flog.lost;
    mx_irq_restore(was);
    struct mx_vm_trace_head h = {MX_VM_TRACE_MAGIC, 2, PAGE, 0, VM_PAGES, vs->nreg,
                                 vm.nframes, 0, n, lost};
    int fd = mx_fio_open(path, MX_FIO_WRONLY | MX_FIO_CREAT | MX_FIO_TRUNC);
    if (fd < 0)
      return -1;
    int r = mx_fio_write(fd, &h, sizeof h);
    if (!r && n)
      r = mx_fio_write(fd, flog.buf, n * sizeof *flog.buf);
    mx_fio_close(fd);
    return r ? -1 : (int)n;
  }
  int was = mx_di();
  u32 n = vm.tr.n, lost = vm.tr.lost;
  mx_irq_restore(was);
  struct mx_vm_trace_head h = {MX_VM_TRACE_MAGIC, 1, PAGE, BLK, VM_PAGES, vs->nreg,
                               vm.nframes, vm.tr.every_ms, n, lost};
  int fd = mx_fio_open(path, MX_FIO_WRONLY | MX_FIO_CREAT | MX_FIO_TRUNC);
  if (fd < 0)
    return -1;
  int r = mx_fio_write(fd, &h, sizeof h);
  if (!r && n)
    r = mx_fio_write(fd, vm.tr.buf, n * 4); /* the events before n stay as they are */
  mx_fio_close(fd);
  return r ? -1 : (int)n;
}

/* The BIOS's TLB (ps2sdk's InitTLB32MB table; docs/vm.md) as mx_vm_init
   found it, written back by mx__vm_shutdown before the program returns to
   ps2link; and its TLB handlers. */
static struct {
  u32 pm, hi, lo0, lo1;
} bios_tlb[TLB_N];
static void *bios_handler[4];
static u8 tlb_fixed[TLB_N]; /* 1: a BIOS entry kept as it was; 2: one of the VM's fixed ones */
static int tlb_saved;

/* the range of VA an entry maps (both halves) */
static u32 ent_lo(u32 i) {
  u32 pair = (bios_tlb[i].pm | 0x1FFFu) + 1;
  return bios_tlb[i].hi & ~(pair - 1);
}
static u32 ent_hi(u32 i) { return ent_lo(i) + (bios_tlb[i].pm | 0x1FFFu); }
/* the physical memory it maps (EntryLo0's frame, both halves): a program's
   core may be elsewhere than its addresses (mx__core_off) */
static u32 ent_phys(u32 i) { return bios_tlb[i].lo0 >> 6 << 12; }

/* The VM's TLB: the BIOS's entries are read and saved; what the program,
   ps2link and the kernel use stays where it is (the scratchpad, kseg3,
   VU and GS memory, ROM, and the cached main memory that holds the BIOS's
   area, the program, the physical allocator and the stack: their code
   keeps running while this changes them); its 8 pairs of 4 KiB I/O pages
   become one entry (64 KiB halves: the write protection of two pages, the
   timers 2/3 and the SIF registers, goes), its 9 uncached and 8 UCAB
   entries one each (16 MiB halves), its cached main memory that holds only
   frames (phys [flo, fhi)) goes, and one entry maps all of main memory
   cached at MX_PHYS_WIN. Each kind is cleared before its new entry is
   written (two entries matching one address are undefined). Every other
   entry is the VM's, taken in turn (next_of). Interrupts off; nothing in
   between touches the addresses changed. */
static void tlb_init(u32 flo, u32 fhi) {
  for (u32 i = 0; i < TLB_N; i++)
    tlb_read(i, &bios_tlb[i].pm, &bios_tlb[i].hi, &bios_tlb[i].lo0, &bios_tlb[i].lo1);
  tlb_saved = 1;
  int io = -1, unc = -1, ucab = -1;
  for (u32 i = 0; i < TLB_N; i++) {
    u32 lo = ent_lo(i), hi = ent_hi(i), valid = (bios_tlb[i].lo0 | bios_tlb[i].lo1) & LO_V;
    tlb_fixed[i] = 0;
    if (!valid)
      continue; /* unused (kseg3, V = 0) */
    if (lo >= 0x10000000u && hi <= 0x1000FFFFu) {
      tlb_clear(i);
      io = io < 0 ? (int)i : io;
    } else if (lo >= 0x20000000u && hi <= 0x21FFFFFFu) {
      tlb_clear(i);
      unc = unc < 0 ? (int)i : unc;
    } else if (lo >= 0x30000000u && hi <= 0x31FFFFFFu) {
      tlb_clear(i);
      ucab = ucab < 0 ? (int)i : ucab;
    } else if (hi < 0x02000000u && ent_phys(i) >= flo && ent_phys(i) + (hi - lo) < fhi &&
               (bios_tlb[i].lo0 & bios_tlb[i].lo1 & LO_G)) {
      /* only frames: reached through MX_PHYS_WIN (the BIOS's global entries;
         not a program's core, under its ASID, which may be frames of the
         pool pinned: mx OS plan 3a) */
      tlb_clear(i);
    } else
      tlb_fixed[i] = 1;
  }
  /* the slots the BIOS's I/O, uncached and UCAB entries had (or free ones) */
  for (u32 i = 0; i < TLB_N && (io < 0 || unc < 0 || ucab < 0); i++)
    if (!tlb_fixed[i] && (int)i != io && (int)i != unc && (int)i != ucab) {
      if (io < 0)
        io = (int)i;
      else if (unc < 0)
        unc = (int)i;
      else
        ucab = (int)i;
    }
  tlb_write((u32)io, 0x1E000u, 0x10000000u, 0x00400017u, 0x00400417u); /* I/O: uncached, D V G */
  tlb_write((u32)unc, PM16M, 0x20000000u, 0x00000017u, 0x00040017u);   /* uncached */
  tlb_write((u32)ucab, PM16M, 0x30000000u, 0x0000003Fu, 0x0004003Fu);  /* UCAB */
  tlb_fixed[io] = tlb_fixed[unc] = tlb_fixed[ucab] = 2;
  int win = -1;
  for (u32 i = 0; i < TLB_N && win < 0; i++)
    if (!tlb_fixed[i])
      win = (int)i;
  tlb_write((u32)win, PM16M, MX_PHYS_WIN, 0x0000001Fu, 0x0004001Fu); /* cached, D V G */
  tlb_fixed[win] = 2;
  /* the others: the VM's, in a ring */
  int first = -1, prev = -1;
  for (u32 i = 0; i < TLB_N; i++) {
    F.slot_page[i] = 0;
    if (tlb_fixed[i])
      continue;
    tlb_clear(i);
    if (first < 0)
      first = (int)i;
    if (prev >= 0)
      F.next_of[prev] = (u8)i;
    prev = (int)i;
  }
  F.next_of[prev] = (u8)first;
  F.next_slot = (u32)first;
}

u32 mx__vm_tlb_entries(void) {
  u32 n = 0;
  for (u32 i = 0; i < TLB_N; i++)
    n += !tlb_fixed[i];
  return n;
}

/* The BIOS's TLB and handlers back (mx_exit, the crash report): the VM's
   entries and the fixed ones it wrote are cleared first, then the BIOS's
   written; the entries kept never changed, so the code running here stays
   mapped. VM is off after it: nothing of it may be touched. */
static int swap_left = -1; /* the swap file, for mx__vm_swap_close */
/* the space whose program brought the swap file (mx__vm_swap_open), 0:
   the VM's own or MXOS's */
static struct vm_space *swap_owner;
void mx__vm_shutdown(void) {
  if (!tlb_saved)
    return;
  swap_left = vm.fd;
  int was = mx_di();
  vm.active = 0;
  F.npages = F.nreg = 0;
  for (u32 i = 0; i < TLB_N; i++) {
    F.slot_page[i] = 0;
    if (tlb_fixed[i] != 1)
      tlb_clear(i);
  }
  for (u32 i = 0; i < TLB_N; i++)
    if (tlb_fixed[i] != 1)
      tlb_write(i, bios_tlb[i].pm, bios_tlb[i].hi, bios_tlb[i].lo0, bios_tlb[i].lo1);
  tlb_saved = 0;
  /* the other spaces go with it (their tables were in the program's memory) */
  vs = &space0;
  for (u32 i = 1; i < MAX_SPACES; i++)
    spaces[i] = 0;
  mx_irq_restore(was);
  for (int c = 1; c <= 3; c++)
    if (bios_handler[c])
      mx__set_handler(c, (void (*)(void))bios_handler[c]);
}

/* ---- address spaces (mx OS plan, phase 3a) ---------------------------------- */

static void lock(void);
static void unlock(void);
static void *table(u32 bytes);
static int page_in(u32 f);
static struct vm_space *space_in(u32 f);
static void slot_give(u32 slot);

/* Another address space: the VM window and the region, every page new
   (zero) and none from a file, sharing the frames (one LRU over all
   spaces) and the swap file. It takes no memory until its pages are
   touched (the leaves). Returns it, or 0 (VM off, a trace, MAX_SPACES of
   them). Thread code. */
struct vm_space *mx__vm_space_new(u32 size) {
  if (!vm.active || vm.bpp != 1)
    return 0;
  /* its VM: size bytes, or the first space's (which is no more than the
     frames when the VM came on without a swap file: a program that brings
     one, or uses MXOS's, asks for its own size) */
  u32 np = space0.npages;
  if (boot0 && !size)
    size = vm.fd >= 0 ? 128u << 20 : vm.nframes * PAGE;
  if (size) {
    if (size > MX_VM_LIMIT - MX_VM_BASE)
      size = MX_VM_LIMIT - MX_VM_BASE;
    np = size / PAGE;
  }
  lock();
  u32 id = 1;
  while (id < MAX_SPACES && spaces[id])
    id++;
  if (id == MAX_SPACES) {
    unlock();
    return 0;
  }
  struct vm_space *n = &space_mem[id];
  space_clear(n);
  n->id = id;
  n->npages = np, n->nreg = REG_PAGES;
  int was = mx_di();
  spaces[id] = n;
  mx_irq_restore(was);
  unlock();
  return n;
}

/* The running thread's space from now (its process's, at a switch between
   processes): the VM's entries out of the TLB (as at a vblank), so the TLB
   and tlb.S's fast refill hold only the current space's pages. */
void mx__vm_space_switch(struct vm_space *n) {
  int was = mx_di();
  if (n && n != vs) {
    for (u32 i = 0; i < TLB_N; i++) {
      u32 q = F.slot_page[i];
      if (q) {
        tlb_clear(i);
        PSLOT(vs, q - 1) = 0;
        F.slot_page[i] = 0;
      }
    }
    vs = n;
    F.dir = n->dir;
    F.npages = vm.bpp == 1 ? n->npages : 0;
    F.nreg = vm.bpp == 1 ? n->nreg : 0;
  }
  mx_irq_restore(was);
}

struct vm_space *mx__vm_space_now(void) { return vs; }
/* the space of number id (mx__vm_space_id), 0 when there is none (freed):
   the kernel's choice at a switch of threads, interrupts off */
struct vm_space *mx__vm_space_by_id(u32 id) { return id < MAX_SPACES ? spaces[id] : 0; }
/* spaces freed while live again after mx__vm_space_free's start (a bug of
   the kernel's: its process ran meanwhile), for the kernel's log */
u32 mx__vm_live_freed(void) { return vm.st_live_freed; }
/* address spaces in use besides the first (MAX_SPACES - 1 at most), and their
   numbers as bits, for the kernel's log */
u32 mx__vm_spaces_used(u32 *bits) {
  u32 n = 0, b = 0;
  for (u32 i = 1; i < MAX_SPACES; i++)
    if (spaces[i])
      n++, b |= 1u << i;
  if (bits)
    *bits = b;
  return n;
}

/* A space's program asks for a swap file while the VM has none (a program
   without one turned it on): that one, for all spaces, from now (mx OS plan
   3c; mxlink's mx__loader_swap in place of it, as at mx_vm_init). 0, or -1
   when it cannot be opened. */
int mx__vm_swap_open(const char *cfg_swap) {
  if (!vm.active || vm.fd >= 0 || !cfg_swap || !cfg_swap[0])
    return 0;
  extern const char *mx__loader_swap;
  const char *swap = mx__loader_swap ? mx__loader_swap : cfg_swap;
  int fd = mx_fio_open(swap, 3 /* RDWR */ | MX_FIO_CREAT);
  if (fd < 0) {
    mx_printf("mx_vm_init: cannot open the swap file %s (%d)\n", swap, fd);
    return -1;
  }
  vm.fd = fd;
  xs_open(fd, swap);
  /* the program's own file (not MXOS's): it goes with the program's space
     (on the PS2 a host: file goes with the host's run) */
  swap_owner = mx__loader_swap ? 0 : vs;
  return 0;
}

/* The most frames space s holds (0: no limit): a program's
   mx_vm_config.frames, when its space shares the frames (mx OS plan 3b) */
void mx__vm_space_limit(struct vm_space *s, u32 bytes) {
  if (s)
    s->max_frames = (bytes + PAGE - 1) / PAGE;
}

/* A program's exception handlers were set (the kernel's mx_exception_init
   for the next program, while another's VM runs): the VM's in front of them
   again, which go on to them for what is not the VM's */
/* The kernel put the BIOS's TLB back (tlb_restore, at a program's end)
   while another program's VM goes on: the VM's entries again (tlb_init) */
static u32 tlb_flo, tlb_fhi;
void mx__vm_tlb_again(void) {
  if (!vm.active)
    return;
  int was = mx_di();
  tlb_init(tlb_flo, tlb_fhi);
  memset(core_slot, 0, sizeof core_slot);
  FOR_PAGES(vs, pg)
    PSLOT(vs, pg) = 0;
  mx_irq_restore(was);
}

/* The kernel mapped a program's core (tlb_core_map) while the VM is on
   (another program's, mx OS plan 3a): those entries are taken out of the
   VM's ring (kept as they are), and a page the VM had in one of them is no
   longer in the TLB. Entries the VM's ring may take hold its pages (in its
   windows, from MX_VM_BASE up) or nothing. */
void mx__vm_tlb_fix(void) {
  if (!vm.active)
    return;
  int was = mx_di();
  for (u32 i = 0; i < TLB_N; i++) {
    if (tlb_fixed[i] || core_slot[i]) /* a ring entry of a core beside */
      continue;
    u32 pm, hi, lo0, lo1;
    tlb_read(i, &pm, &hi, &lo0, &lo1);
    if (!((lo0 | lo1) & LO_V) || hi >= MX_VM_BASE)
      continue;
    u32 q = F.slot_page[i];
    if (q) {
      PSLOT(vs, q - 1) = 0;
      F.slot_page[i] = 0;
    }
    tlb_fixed[i] = 1;
  }
  int first = -1, prev = -1;
  for (u32 i = 0; i < TLB_N; i++) {
    if (tlb_fixed[i])
      continue;
    if (first < 0)
      first = (int)i;
    if (prev >= 0)
      F.next_of[prev] = (u8)i;
    prev = (int)i;
  }
  if (prev >= 0) {
    F.next_of[prev] = (u8)first;
    if (tlb_fixed[F.next_slot])
      F.next_slot = (u32)first;
  }
  mx_irq_restore(was);
}

void mx__vm_handlers_again(void) {
  if (!vm.active)
    return;
  for (int c = 1; c <= 3; c++)
    bios_handler[c] = mx__set_handler(c, mx__vm_vector);
}

/* Pins to drop once their DMA has passed (mx_vm_unpin_after). */
#define NLATER 32
/* each with its space: the VM is the kernel's and outlives programs (mx OS
   plan 4e), so one that ended leaves none for the next (mx__vm_space_free) */
static struct {
  const void *p;
  u32 bytes;
  mx_event e;
  struct vm_space *s;
} later[NLATER];
static u32 nlater;

/* <mx/vm.h>'s mx_vm_map_file_flags with MX_VM_MAP_RESIDENT: the whole file
   read into a run of pinned frames of the caller's space (one physical
   piece, reached through MX_PHYS_WIN: no TLB refills), there until it is
   unmapped or the program ends. flags 0: mx_vm_map_file. */
#define NRES 8
static struct {
  u8 *p;
  u32 bytes;
  u32 space;
} res[NRES];
static void res_forget(u32 space) {
  for (int i = 0; i < NRES; i++)
    if (res[i].p && res[i].space == space)
      res[i].p = 0;
}

/* A space not current any more goes: its frames back to the pool (its
   pages are dropped, their swap slots unused from now), its tables freed. */
void mx__vm_space_free(struct vm_space *n) {
  if (!n || n == &space0)
    return;
  /* live (the kernel's thread that frees it ran last in it): the first
     space live from here (kernel version 67: a space kept because it was
     live was never freed, its frames lost) */
  int was0 = mx_di();
  if (n == vs)
    mx__vm_space_switch(&space0);
  mx_irq_restore(was0);
  lock();
  /* the writer has a page of it on its way to the swap file: after that */
  while (wspace == n) {
    unlock();
    mx_sleep_us(1000);
    lock();
  }
  if (wfor == n) /* its program asked for the writer: nothing ahead from now */
    wfor = 0, vm.clean_frames = 0;
  /* a page of it read without the lock: by the pager (a thread of the
     VM's, it goes on), wait for it; by a thread of its program (gone with
     it, the reader never runs again), the frame back (below) */
  for (int again = 1; again;) {
    again = 0;
    for (u32 i = 0; i < NTRANSIT; i++)
      if (transit[i].s == n && transit[i].tid == pager_tid)
        again = 1;
    if (again)
      busy_wait();
  }
  res_forget(n->id); /* its resident files: their frames go below */
  int was = mx_di();
  if (n == vs) /* live again meanwhile: a caller's bug (its process must not run in it any more) */
    mx__vm_space_switch(&space0), vm.st_live_freed++;
  for (u32 i = 0; i < NTRANSIT; i++)
    if (transit[i].s == n) {
      vm.page_of[transit[i].f] = 0;
      vm.nfree++;
      frame_freed(transit[i].f);
      transit[i].s = 0;
    }
  for (u32 f = 0; f < vm.nframes; f++)
    if (page_in(f) >= 0 && space_in(f) == n) {
      vm.page_of[f] = 0;
      vm.nfree++;
      frame_freed(f);
    } else if (vm.page_of[f] == FRAME_PINNED && vm.frame_space[f] == n->id) {
      /* pinned memory taken while it was the space in use (its program's
         heaps, mem.c): the program is gone, and nothing gave it back
         (found 2026-11-13: 92 frames a run of Quake stayed pinned, and
         the fourth run swapped) */
      vm.page_of[f] = 0;
      vm.nfree++;
      frame_freed(f);
      vm.pinned_frames--;
    }
  for (u32 i = 0; i < n->core_n; i++) /* its core's own frames: free like the rest */
    home_set(n->core_f0 + i, 0);
  n->core_n = 0;
  FOR_PAGES(n, pg) {
    slot_give(SLOT_OF(n, pg));
    if (PINS(n, pg)) /* its program pinned it and ended: not counted any more */
      vm.st.pinned--;
  }
  for (u32 li = 0; li < NDIR; li++)
    leaf_drop(n, li);
  /* its pins still to drop after a transfer: gone with it */
  for (u32 i = 0; i < nlater;)
    if (later[i].s == n)
      later[i] = later[--nlater];
    else
      i++;
  spaces[n->id] = 0;
  flog_drop(n);
  /* the swap file its program brought: closed with it when no other space
     has a page in it (a host: file is gone with the host's run on the PS2,
     and the next one's descriptors take its number) */
  int swap_close = -1;
  if (n == swap_owner) {
    swap_owner = 0;
    u32 used = 0;
    for (u32 i = 0; i < MAX_SLOTS / 32; i++)
      used |= slot_bits[i];
    if (!used) {
      swap_close = vm.fd;
      vm.fd = -1;
      vm.nslots = 0;
    } else
      mx_printf("VM: the swap file of a program that ended keeps pages of others\n");
  }
  mx_irq_restore(was);
  unlock();
  if (swap_close >= 0) {
    xs_close(swap_close);
    mx_fio_close(swap_close);
  }
  /* its ELF and mapped files: the space's own (the kernel's end of a
     program no longer closes every descriptor, mx__vm_uses_fd) */
  for (u32 i = 0; i < n->nseg; i++)
    if (n->seg[i].fd >= 0) {
      int fd = n->seg[i].fd;
      n->seg[i].fd = -1;
      if (!mx__vm_uses_fd(fd))
        mx_fio_close(fd);
    }
}

/* fd is the VM's: its swap file, or a file of a space's pages (its ELF, a
   mapped file). The kernel's end of a program closes the program's
   descriptors but these: they serve the programs that go on (a service,
   one that waits; mx OS plan 4b). */
int mx__vm_uses_fd(int fd) {
  if (fd < 0 || !vm.active)
    return 0;
  if (fd == vm.fd)
    return 1;
  for (int k = 0; k < MAX_SPACES; k++) {
    struct vm_space *sp = spaces[k];
    for (u32 i = 0; sp && i < sp->nseg; i++)
      if (sp->seg[i].fd == fd)
        return 1;
  }
  return 0;
}

/* After mx__vm_shutdown, at a normal end: on FAT and exFAT a file that is not
   closed keeps its old size, and its clusters stay taken. */
void mx__vm_swap_close(void) {
  if (swap_left >= 0) {
    xs_close(swap_left);
    mx_fio_close(swap_left);
  }
  swap_left = -1;
}

/* ---- pages and frames ------------------------------------------------------- */

/* Map resident page pg; write: the access is a store. Interrupts off. */
static void map_s(struct vm_space *s, u32 pg, int write) {
  if ((write || !vm.dbit) && !is_mapped_s(s, pg)) /* mapped files: never D */
    FLAGS(s, pg) |= PG_DIRTY;
  u32 f = FRAME_OF(s, pg) - 1u;
  /* not global (no LO_G): the process's, under its ASID */
  LO(s, pg) = mx_paddr_of(frame_ptr(f)).v >> 12 << 6 | LO_CACHED | LO_V |
              (FLAGS(s, pg) & PG_DIRTY ? LO_D : 0);
  FLAGS(s, pg) |= PG_REF;
  STAMP(s, pg) = F.refills;
  tlb_sync_s(s, pg);
}
static void map(u32 pg, int write) { map_s(vs, pg, write); }

static void unmap_s(struct vm_space *s, u32 pg) {
  LO(s, pg) = 0;
  tlb_sync_s(s, pg);
  if (vm.bpp > 1 && s == vs && LEAF(s, pg) != &zero_leaf) /* the trace: touched again, recorded again */
    for (u32 b = 0; b < BPP; b++)
      SEEN(pg * BPP + b) = 0;
}
static void unmap(u32 pg) { unmap_s(vs, pg); }

/* A free frame, marked taken, or -1: the lowest one. Interrupts off. */
static int frame_take(void) {
  if (!vm.nfree)
    return -1;
  for (u32 f = vm.free_hint < vm.nframes ? vm.free_hint : 0; f < vm.nframes; f++)
    if (!vm.page_of[f]) {
      vm.free_hint = f + 1;
      vm.nfree--;
      vm.page_of[f] = FRAME_TAKEN;
      return (int)f;
    }
  /* the hint was wrong (a frame freed without frame_freed): all of them */
  for (u32 f = 0; f < vm.nframes; f++)
    if (!vm.page_of[f]) {
      vm.free_hint = f + 1;
      vm.nfree--;
      vm.page_of[f] = FRAME_TAKEN;
      return (int)f;
    }
  return -1;
}

/* The page in frame f, or -1 (free or taken). */
static int page_in(u32 f) {
  u32 q = vm.page_of[f];
  return q && q < FRAME_PINNED ? (int)(q - 1) : -1;
}

static void frame_give_s(struct vm_space *s, u32 pg, u32 f) {
  FRAME_OF(s, pg) = (u16)(f + 1);
  vm.page_of[f] = (u16)(pg + 1);
  vm.frame_space[f] = (u8)s->id;
}
static void frame_give(u32 pg, u32 f) { frame_give_s(vs, pg, f); }
/* the space of frame f's page (page_in) */
static struct vm_space *space_in(u32 f) { return spaces[vm.frame_space[f]]; }

static void zero_frame(u32 f) {
  u64 *p = (u64 *)frame_ptr(f);
  for (u32 i = 0; i < PAGE / 8; i += 8) {
    p[i] = p[i + 1] = p[i + 2] = p[i + 3] = 0;
    p[i + 4] = p[i + 5] = p[i + 6] = p[i + 7] = 0;
  }
}

/* Frame `to` = frame `from` (-1: zero), from thread code. Both frames are
   the caller's (taken, or holding a busy page), so nothing else touches
   them and interrupts stay on. */
static void copy_frame(u32 to, int from) {
  if (from < 0)
    zero_frame(to);
  else
    __builtin_memcpy(frame_ptr(to), frame_ptr((u32)from), PAGE);
  /* in memory, not only in the data cache: the DMA reads a page in place
     (a texture's texels pinned for an upload, a core's packets), and the
     program wrote it back before it was moved, not again after */
  mx_dcache_writeback(frame_ptr(to), PAGE);
  code_sync();
}

/* ---- the exception ------------------------------------------------------------ */

static int to_thread(struct mx__vm_x *x);
static u32 split_pa(u32 va);

/* Tests (tests/ps2/vm4_exc.c): a break instruction goes to the thread as a
   page fault does, which calls the test's function with the break code
   and goes on after the break. All of the slow path but the TLB. */
static void (*break_fn)(u32 code);
void mx__vm_break_init(void (*fn)(u32 code)) {
  break_fn = fn;
  mx__set_syscall(VM_RESUME_SYSCALL, (void *)mx__vm_resume_k);
  mx__set_handler(9, mx__vm_vector);
}

/* For a kernel's report of a hang: the last exception the VM took (address,
   EPC, cause, how many times in a row the same address and EPC), and that
   page's state when it came (its page, lo, flags | frame << 8, TLB entry,
   the space, the ASID, the status). */
u32 mx__vm_dbg_last[12];
u32 mx__vm_dbg_slot(u32 i) { return i < 48 ? F.slot_page[i] : 0; }
u32 mx__vm_dbg_refills(void) { return F.refills; }

int mx__vm_exception(struct mx__vm_x *x) {
  u32 code = x->cause >> 2 & 31, va = x->badvaddr;
  if (code == 9 && break_fn && !(x->cause >> 31))
    return to_thread(x);
  u32 pg = va_page(va);
  {
    u32 *d = mx__vm_dbg_last;
    d[3] = d[0] == va && d[1] == x->epc ? d[3] + 1 : 1;
    d[0] = va, d[1] = x->epc, d[2] = x->cause, d[4] = pg;
    d[5] = pg != ~0u ? LO(vs, pg) : 0;
    d[6] = pg != ~0u ? (u32)FLAGS(vs, pg) | (u32)FRAME_OF(vs, pg) << 8 | (u32)PINS(vs, pg) << 24 : 0;
    d[7] = pg != ~0u ? PSLOT(vs, pg * vm.bpp) | (u32)(LEAF(vs, pg) != &zero_leaf) << 8 : 0;
    d[8] = vs->id, d[9] = mx__asid, d[10] = x->status, d[11] = vs->npages;
  }
  if ((code == 2 || code == 3) && pg == ~0u && mx__core_pa) {
    u32 pa = mx__core_pa(va);
    if (pa) {
      core_refill(va, pa);
      return VMX_RETURN;
    }
  }
  if (code < 1 || code > 3 || pg == ~0u) {
      mx__exception_note = va - MX_VM_BASE < MX_VM_LIMIT - MX_VM_BASE
                             ? "VM: outside the VM in use (mx_vm_size)"
                         : va - MX_VM_REGION_BASE < MX_VM_REGION_LIMIT - MX_VM_REGION_BASE
                             ? "VM: not in a mapped file (mx_vm_map_file) or a heap of pages "
                               "(mx_heap_create)"
                             : 0;
    return VMX_FATAL;
  }
  if (code == 1) { /* a store to a clean page */
    vm.modified_seen++;
    if (is_mapped(pg)) {
      mx__exception_note = "VM: a store to a mapped file (mx_vm_map_file: read-only)";
      return VMX_FATAL;
    }
    if (!FRAME_OF(vs, pg) || (FLAGS(vs, pg) & PG_BUSY)) {
      mx__exception_note = "VM: TLB modified on a page that is not resident";
      return VMX_FATAL;
    }
    if (vm.bpp > 1)
      blk_fill(pg, va, 1);
    FLAGS(vs, pg) |= PG_DIRTY;
    LO(vs, pg) |= LO_D;
    STAMP(vs, pg) = F.refills;
    tlb_sync(pg);
    return VMX_RETURN;
  }
  F.refills++;
  if (LEAF(vs, pg) != &zero_leaf) { /* else a page never touched: the thread makes its leaf */
    STAMP(vs, pg) = F.refills;
    if (LEAF(vs, pg)->hist)
      LEAF(vs, pg)->hist[pg % LEAF_PAGES]++;
  }
  if (x->badvaddr == x->epc + (x->cause >> 31 ? 4u : 0u)) /* an instruction fetch */
    F.refills_i++;
  if (LO(vs, pg) & LO_V) { /* mapped, only not in the TLB */
    if (vm.bpp > 1)
      blk_fill(pg, va, code == 3);
    else
      tlb_sync(pg);
    return VMX_RETURN;
  }
  if (FRAME_OF(vs, pg) && !(FLAGS(vs, pg) & PG_BUSY)) { /* the clock took V away */
    map(pg, code == 3);
    if (vm.bpp > 1)
      blk_fill(pg, va, code == 3);
    return VMX_RETURN;
  }
  /* a new page or one in the swap file: in the thread */
  return to_thread(x);
}

/* Continue in mx__vm_slow on the faulting thread's stack, if it can wait
   there. */
static int to_thread(struct mx__vm_x *x) {
  u32 st = x->status, sp = (u32)x->gpr[29][0];
  if (!(st & 1) || !(st & (1u << 16))) {
    mx__exception_note = "VM: a page fault on a new page or one in the swap file with "
                         "interrupts off (an interrupt handler, mx_di); touch VM only with "
                         "interrupts on";
    return VMX_FATAL;
  }
  if (x->epc >= 0x80000000u) {
    mx__exception_note = "VM: a page fault in the BIOS (a VM pointer passed to a syscall)";
    return VMX_FATAL;
  }
  /* a stack in core or the kernel's memory (its threads, mx OS plan 4e: its
     VM's test at its boot) */
  if (mx_is_vm((void *)(uintptr_t)sp) || sp < MX_CORE_LO + VMX_SIZE) {
    mx__exception_note = "VM: a page fault on a thread whose stack is VM (stacks must be core)";
    return VMX_FATAL;
  }
  struct mx__vm_x *f = (struct mx__vm_x *)((sp - VMX_SIZE - 64) & ~63u);
  /* a stack in a core beside (no entries of its own): written through the
     frames' window, as a refill here at EXL = 1 could not come back */
  u32 fa = (u32)(uintptr_t)f, pa = split_pa(fa), pe = pa ? split_pa(fa + VMX_SIZE - 1) : 0;
  if (!pa && mx__core_pa)
    pa = mx__core_pa(fa), pe = pa ? mx__core_pa(fa + VMX_SIZE - 1) : 0;
  if (pa && pe == pa + VMX_SIZE - 1)
    *(struct mx__vm_x *)(uintptr_t)(MX_PHYS_WIN + pa) = *x;
  else
    *f = *x;
  x->frame = f;
  return VMX_SLOW;
}

/* ---- the swap file ------------------------------------------------------------- */

static void vm_fatal(const char *what, u32 pg) __attribute__((noreturn));
void mx__crash_end(int status) __attribute__((weak)); /* a kernel's (exception.c) */
static int lock_owner;
static void vm_fatal(const char *what, u32 pg) {
  mx_printf("\nVM: %s (page %u at %p)\n", what, pg, (void *)(uintptr_t)page_va(pg));
  MX_TEST_END(255);
  /* in a kernel, for its program: the program's way back, the VM's lock
     given up (the end cleans up with it) */
  if (mx__crash_end) {
    if (lock_owner && lock_owner == mx_thread_self())
      unlock();
    mx__crash_end(255);
  }
  mx_exit(255);
}

/* Debugging (the debug screens of tests/ps2/vm7_swap.c, vm8_dma.c): the
   last swap operations, op << 31 | slot << 16 | frame << 4 | step (1
   sought, 2 done). */
volatile u32 mx__vm_swaplog[8], mx__vm_swapn;

/* Thread code of the VM runs with interrupts on (file I/O waits for the
   IOP's interrupts). The first place it finds them off is kept here,
   where << 24 | Status (low 24 bits), and shown in slot 28 of the debug
   screen (<mx/debug.h>, if a test shows it): the PS2 once hung with them
   off after a swap write in a gather. Places: 0x10-0x12 swap_io (in, after
   the seek, after the transfer), 0x20 vacate, 0x21-0x22 gather (after
   vacate, after a copy), 0x30-0x31 the slow path (in, out), 0x40-0x41
   mx_vm_pin (in, after the gather). */
volatile u32 mx__vm_irq_lost;
static void irq_check(u32 where) {
  u32 st = mx_status();
  if ((st & 1) && (st >> 16 & 1))
    return;
  if (!mx__vm_irq_lost) {
    mx__vm_irq_lost = where << 24 | (st & 0xFFFFFFu);
    mx_dbg_word(28, mx__vm_irq_lost);
  }
}

extern volatile u32 mx__fio_calls;

/* time and file server calls of the pager's I/O, into *us and io_calls
   (the calls of another thread meanwhile count too) */
struct io_mark {
  u32 t0, c0;
};
static struct io_mark io_begin(void) { return (struct io_mark){mx_count(), mx__fio_calls}; }
static void io_end(struct io_mark m, u32 *us) {
  *us += (mx_count() - m.t0) / (MX_EE_HZ / 1000000u);
  vm.st.io_calls += mx__fio_calls - m.c0;
}

/* The swap file's seek and transfer go together: the writer thread and a
   faulting thread may both use it (each call of the file server is one at
   a time, a seek and the transfer after it are not). */
static int swap_io1(struct vm_space *s, u32 pg, u32 f, int out);
static int xs_room(u32 bytes);
/* The swap file's I/O is one at a time (one file server). A fault's page
   that comes while the writer's write is under way waits for it: counted
   (us_behind, the VM's report), as it is what the writer costs. */
static int wthread;
#define XS_FULL_US 4000u /* a write on USB takes some 40 ms */
static u32 us_behind;
static void swap_io_s(struct vm_space *s, u32 pg, u32 f, int out) {
  struct io_mark m = io_begin();
  u32 t0 = mx_count();
  mx_bios_wait_sema(vm.swapsema);
  if (wthread && mx_thread_self() != wthread)
    us_behind += (mx_count() - t0) / (MX_EE_HZ / 1000000u);
  /* mxswap's queue full: the swap file is let go while this waits for room,
     so another thread's page comes in meanwhile */
  for (int n; (n = swap_io1(s, pg, f, out)) > 0;) {
    do {
      mx_bios_signal_sema(vm.swapsema);
      mx_sleep_us(XS_FULL_US);
      mx_bios_wait_sema(vm.swapsema);
    } while (!xs_room((u32)n));
  }
  mx_bios_signal_sema(vm.swapsema);
  io_end(m, out ? &vm.st.us_swap_out : &vm.st.us_swap_in);
}

static void swap_io(u32 pg, u32 f, int out) { swap_io_s(vs, pg, f, out); }

/* ---- the swap file on the IOP (mxswap.irx, kernel version 49) --------------

   With mx__vm_swap_iop set (the kernel's setting swap.iop) the swap file
   opened by mx__vm_swap_open is opened by mxswap.irx too, and the pages go
   through it: compressed here (LZ4, lz4.c), put into its queue in IOP memory
   (the EE does not wait for the write), written by its thread of low
   priority at the page's slot; read back by its RPC thread (high priority:
   a read waits at most for the write under way), or from its queue when the
   page is still there, and decompressed here. A slot's compressed size is
   kept here (xs_bytes; 0: written the plain way). The file is closed by
   xs_close, which writes the queue first. */
int mx__vm_swap_iop; /* 1: on; 2: also for host: (PCSX2's host files, a test) */
static struct mx_sif_client xs;
static int xs_fd = -1; /* the vm.fd it serves; -1: off */
static u16 xs_bytes[MAX_SLOTS];
/* one buffer for the calls (the swap file's I/O is one at a time: swapsema),
   two frames out of the pool while mxswap serves, not the kernel's memory;
   a GET's words in their own line, the answer over the buffer */
#define XS_BUF (2 * PAGE)
static u8 *xs_buf;
static u32 xs_head[16] MX_ALIGNED(64);
#define xs_send xs_buf
#define xs_recv xs_buf
static struct {
  u32 puts, gets, in, out;
} xs_st;

/* The buffer, taken once at the kernel's boot (swap.c), while the pool is
   empty: no page is moved for it (taken later, while a program ran, the
   pages moved out of the way left the VM's tables' TLB entry missing at the
   next vblank on a SCPH-90006). Frames of space 0, which stays. */
void mx__vm_swap_iop_buf(void) {
  if (xs_buf || !vm.active)
    return;
  xs_buf = mx__vm_frames_take_aligned(XS_BUF, 64);
  if (xs_buf)
    mx__vm_frames_owner(xs_buf, XS_BUF, 0);
}

static int xs_call_from(int fno, const void *send, u32 ssize, u32 rsize) {
  int r = mx_sif_call(&xs, fno, send, (ssize + 15) & ~15u, (void *)MX_UNCACHED(xs_recv),
                      (rsize + 15) & ~15u);
  return r < 0 ? r : ((volatile s32 *)MX_UNCACHED(xs_recv))[0];
}
static int xs_call(int fno, u32 ssize, u32 rsize) { return xs_call_from(fno, xs_send, ssize, rsize); }

/* the file fd (vm.fd, opened as path) through mxswap too: 0, or -1 (the
   plain way then) */
static int xs_open(int fd, const char *path) {
  /* not host: (ps2link's driver on the IOP lost the pages; mxio's fast
     path is mxio's own): the plain way, through mxio */
  if (!mx__vm_swap_iop || xs_fd >= 0 || (mx__vm_swap_iop < 2 && !__builtin_strncmp(path, "host:", 5)))
    return -1;
  /* bound again at every open: the client is the VM's, kept over the
     kernel's restart, but the IOP may have been reset and mxswap loaded
     elsewhere (its old receive buffer, inside another module by then, was
     written by every put: the IOP crashed later) */
  __builtin_memset(&xs, 0, sizeof xs);
  if (mx_sif_bind_tries(&xs, MXSWAP_SID, 2) < 0 || !xs.server) {
    mx_printf("VM: no mxswap on the IOP: the swap file the plain way\n");
    return -1;
  }
  u32 n = (u32)strlen(path) + 1;
  if (n > 256)
    return -1;
  if (!xs_buf)
    return -1; /* no buffer (mx__vm_swap_iop_buf at the boot) */
  /* the file's size: mxswap makes it that long at once, so every write
     is inside it (a seek past the end on FAT left reads of 0xff) */
  ((u32 *)xs_send)[0] = slot_limit * PAGE, ((u32 *)xs_send)[1] = ((u32 *)xs_send)[2] = ((u32 *)xs_send)[3] = 0;
  __builtin_memcpy(xs_send + 16, path, n);
  int r = xs_call(MXSWAP_OPEN, 16 + n, 16);
  if (r < 0) {
    mx_printf("VM: mxswap cannot open %s (%d): the swap file the plain way\n", path, r);
    return -1;
  }
  __builtin_memset(xs_bytes, 0, sizeof xs_bytes);
  xs_fd = fd;
  mx_printf("VM: the swap file %s through the IOP, compressed\n", path);
  return 0;
}
/* before fd is closed: mxswap's queue written, its handle closed */
static void xs_close(int fd) {
  if (xs_fd < 0 || fd != xs_fd)
    return;
  /* not from xs_buf: it is in the VM's window, and at the VM's end this comes
     after mx__vm_shutdown, which took the window's TLB entry away */
  static u32 answer[16] MX_ALIGNED(64);
  xs_head[0] = xs_head[1] = xs_head[2] = xs_head[3] = 0;
  mx_sif_call(&xs, MXSWAP_CLOSE, xs_head, 16, (void *)MX_UNCACHED(answer), 16);
  xs_fd = -1;
}

/* a put of that many bytes fits now (or mxswap's file was closed meanwhile:
   the put itself says so) */
static int xs_room(u32 bytes) {
  if (xs_fd < 0)
    return 1;
  xs_head[0] = bytes, xs_head[1] = xs_head[2] = xs_head[3] = 0;
  return xs_call_from(MXSWAP_ROOM, xs_head, 16, 16) != 0;
}

/* page pg's frame f to or from the swap file through mxswap: 0, or the bytes
   to put when its queue has no room now (nothing done) */
static int xs_io(struct vm_space *s, u32 pg, u32 f, int out) {
  u32 slot = SLOT_OF(s, pg) - 1u;
  u32 *h = (u32 *)xs_send;
  if (out) {
    u32 n = mx__lz4_compress(frame_ptr(f), PAGE, xs_send + MXSWAP_HEAD, PAGE);
    if (!n || n >= PAGE) /* does not compress: as it is */
      __builtin_memcpy(xs_send + MXSWAP_HEAD, frame_ptr(f), n = PAGE);
    h[0] = slot, h[1] = n, h[2] = h[3] = 0;
    int r = xs_call(MXSWAP_PUT, MXSWAP_HEAD + n, 16);
    if (r == MXSWAP_FULL)
      return (int)n;
    if (r < 0) {
      mx_printf("\nVM: mxswap's put of slot %u: %d\n", slot, r);
      vm_fatal("swap file write failed", pg);
    }
    xs_bytes[slot] = (u16)(n == PAGE ? 0xFFFF : n);
    xs_st.puts++, xs_st.in += PAGE, xs_st.out += n;
    return 0;
  }
  u32 n = xs_bytes[slot] == 0xFFFF ? PAGE : xs_bytes[slot];
  xs_head[0] = slot, xs_head[1] = n, xs_head[2] = xs_head[3] = 0;
  int r = xs_call_from(MXSWAP_GET, xs_head, 16, MXSWAP_HEAD + n);
  if (r < 0) {
    mx_printf("\nVM: mxswap's get of slot %u (%u bytes): %d\n", slot, n, r);
    vm_fatal("swap file read failed", pg);
  }
  mx_dcache_invalidate(xs_recv, MXSWAP_HEAD + n);
  const u8 *c = xs_recv + MXSWAP_HEAD;
  if (n == PAGE)
    __builtin_memcpy(frame_ptr(f), c, PAGE);
  else if (mx__lz4_decompress(c, n, frame_ptr(f), PAGE) != PAGE) {
    mx_printf("\nVM: slot %u (%u bytes) does not decompress (from the %s)\n", slot, n,
              ((volatile s32 *)MX_UNCACHED(xs_recv))[1] ? "queue" : "file");
    vm_fatal("swap file read failed", pg);
  }
  xs_st.gets++;
  return 0;
}

static int swap_io1(struct vm_space *s, u32 pg, u32 f, int out) {
  irq_check(0x10);
  /* through mxswap, but a slot written the plain way before it */
  if (xs_fd >= 0 && vm.fd == xs_fd && (out || xs_bytes[SLOT_OF(s, pg) - 1u])) {
    return xs_io(s, pg, f, out);
  }
  u32 slot = SLOT_OF(s, pg) - 1u;
  volatile u32 *lg = &mx__vm_swaplog[mx__vm_swapn++ & 7];
  *lg = (u32)out << 31 | slot << 16 | f << 4;
  /* again if the file server does not answer (it can drop what it sends
     under load, <mx/sif.h>): a seek and a transfer at the slot, so a repeat
     does no harm */
  int at = -1, r = -1;
  for (int tries = 0; tries < 4; tries++) {
    if (tries)
      vm.st.retries++;
    at = mx_fio_lseek(vm.fd, (s32)(slot * PAGE), MX_FIO_SEEK_SET);
    *lg |= 1;
    irq_check(0x11);
    if (at != (int)(slot * PAGE))
      continue;
    r = out ? mx_fio_write(vm.fd, frame_ptr(f), PAGE) : mx_fio_read(vm.fd, frame_ptr(f), PAGE);
    *lg |= 2;
    irq_check(0x12);
    if (r == (out ? 0 : (int)PAGE))
      return 0;
  }
  mx_printf("\nVM: swap file %s of slot %u (of %u): seek %d, %s %d; the file has %d bytes\n",
            out ? "write" : "read", slot, vm.nslots, at, out ? "write" : "read", r,
            mx_fio_lseek(vm.fd, 0, MX_FIO_SEEK_END));
  vm_fatal(out ? "swap file write failed" : "swap file read failed", pg);
}

/* Page pg (PG_FILE) into frame f from its file (the program's ELF, a
   mapped file): the file's bytes of the page, the rest zero. */
static void file_in1(struct vm_space *s, u32 pg, u32 f);
static void file_in_s(struct vm_space *s, u32 pg, u32 f) {
  struct io_mark m = io_begin();
  file_in1(s, pg, f);
  io_end(m, &vm.st.us_file_in);
}
static void file_in(u32 pg, u32 f) { file_in_s(vs, pg, f); }

static void file_in1(struct vm_space *s, u32 pg, u32 f) {
  irq_check(0x18);
  u32 i = 0;
  while (i < s->nseg && !(s->seg[i].fd >= 0 && pg - s->seg[i].pg < s->seg[i].npg))
    i++;
  if (i == s->nseg)
    vm_fatal("a file page outside the files", pg);
  u32 off = (pg - s->seg[i].pg) * PAGE;
  u32 at = s->seg[i].offset + off, n = s->seg[i].filesz - off;
  if (n > PAGE)
    n = PAGE;
  int fd = s->seg[i].fd;
  int got = -1, sought = -1;
  for (int tries = 0; tries < 4 && got != (int)n; tries++) {
    if (tries)
      vm.st.retries++;
    sought = mx_fio_lseek(fd, (s32)at, MX_FIO_SEEK_SET);
    if (sought == (int)at)
      got = mx_fio_read(fd, frame_ptr(f), n);
  }
  if (got != (int)n) {
    mx_printf("\nVM: a file at %u: seek %d, read %d of %u\n", at, sought, got, n);
    vm_fatal("reading a file page failed", pg);
  }
  if (n < PAGE)
    __builtin_memset(frame_ptr(f) + n, 0, PAGE - n);
}

/* Pages [pg, pg + (filesz in pages)) come from fd at offset. Returns the
   entry, or -1. The lock is held (or VM is starting). */
static int file_pages(int fd, u32 pg, u32 filesz, u32 offset) {
  u32 i = 0; /* a free entry (unmapped, its pages given back) */
  while (i < vs->nseg && (vs->seg[i].fd >= 0 || vs->seg[i].npg))
    i++;
  if (i == NSEG)
    return -1;
  u32 npg = (filesz + PAGE - 1) / PAGE;
  vs->seg[i].pg = pg;
  vs->seg[i].npg = npg;
  vs->seg[i].filesz = filesz;
  vs->seg[i].offset = offset;
  vs->seg[i].fd = fd;
  if (i == vs->nseg)
    vs->nseg++;
  /* the pages that have a leaf; the others when theirs is made (leaf_need) */
  int was = mx_di();
  for (u32 p = pg; p < pg + npg; p++)
    if (LEAF(vs, p) != &zero_leaf)
      FLAGS(vs, p) |= PG_FILE;
  mx_irq_restore(was);
  return (int)i;
}

/* ee/src/vm/image.c: pages [va, va + filesz) come from the ELF open as fd, at
   offset; va on a page. The rest of the segment is new pages (zero). */
int mx__vm_file_pages(int fd, u32 va, u32 filesz, u32 offset) {
  if ((va & (PAGE - 1)) || va < MX_VM_BASE || va - MX_VM_BASE + filesz > vs->npages * PAGE)
    return -1;
  return file_pages(fd, (va - MX_VM_BASE) >> PAGE_SHIFT, filesz, offset) < 0 ? -1 : 0;
}

u32 mx_vm_unpin_done(void);

/* The swap file's slots (mx OS plan 3c: one swap file for MXOS, its size
   the kernel's, mx__vm_swap_size): which are taken, up to the size; a
   space's go back with it (mx__vm_space_free), so the file does not grow
   with each program. */
static u32 slot_limit = MAX_SLOTS; /* (declared at the top for xs_open) */
void mx__vm_swap_size(u32 bytes) {
  u32 n = bytes / PAGE;
  slot_limit = n && n < MAX_SLOTS ? n : MAX_SLOTS;
}
static u16 slot_take(u32 pg) {
  for (u32 i = 0; i < slot_limit; i++)
    if (!(slot_bits[i / 32] >> (i % 32) & 1)) {
      slot_bits[i / 32] |= 1u << (i % 32);
      if (i + 1 > vm.nslots)
        vm.nslots = i + 1;
      return (u16)(i + 1);
    }
  vm_fatal("the swap file is full (its size: mc0:/MXOS/SWAP.CFG)", pg);
}
/* Interrupts off, or the lock held. */
static void slot_give(u32 slot) {
  if (slot && slot <= MAX_SLOTS)
    slot_bits[(slot - 1) / 32] &= ~(1u << ((slot - 1) % 32));
}

/* Write page pg (busy, unmapped) out of frame f if it is dirty. */
static void write_out_s(struct vm_space *s, u32 pg, u32 f) {
  if (!(FLAGS(s, pg) & PG_DIRTY)) {
    vm.st.drops++;
    return;
  }
  if (vm.fd < 0)
    vm_fatal("out of memory: all frames in use and no swap file", pg);
  if (!SLOT_OF(s, pg))
    SLOT_OF(s, pg) = slot_take(pg);
  swap_io_s(s, pg, f, 1);
  vm.st.swap_outs++;
  FLAGS(s, pg) |= PG_SWAP;
}

/* ---- the writer thread (mx_vm_config.clean_frames) ------------------------ */

static void lock(void);
static void unlock(void);

/* The pages eviction takes next: the up to k (16 at most) resident, not
   pinned, not busy ones used longest ago (by their stamps: the last
   refill), oldest first, into out. Returns how many. Interrupts off. */
/* (of any space: one LRU over all; each out[] is the space's id << 16 | the
   page) */
#define OUT_SPACE(o) spaces[(o) >> 16]
#define OUT_PAGE(o) ((o) & 0xFFFFu)
static u32 oldest_of(u32 k, u32 *out, struct vm_space *only) {
  u32 n = 0, age[16];
  if (k > 16)
    k = 16;
  if (!k)
    return 0;
  for (u32 f = 0; f < vm.nframes; f++) {
    int q = page_in(f);
    if (q < 0)
      continue;
    struct vm_space *s = space_in(f);
    if ((only && s != only) || PINS(s, q) || (FLAGS(s, q) & PG_BUSY))
      continue;
    /* a swap file a program brought holds only its own pages: it goes with
       that program (a host: file goes with the host's run); another
       space's written page stays (a clean one may still go) */
    if (swap_owner && s != swap_owner && (FLAGS(s, q) & PG_DIRTY))
      continue;
    /* without a swap file only a clean page can go (dropped: from its
       file, or zero again); before, the oldest one was taken, and a
       written one ended the program though clean ones were there */
    if (vm.fd < 0 && (FLAGS(s, q) & PG_DIRTY))
      continue;
    u32 a = F.refills - STAMP(s, q), i = n < k ? n++ : k;
    if (i == k && a <= age[k - 1])
      continue;
    if (i == k)
      i--;
    for (; i && age[i - 1] < a; i--)
      age[i] = age[i - 1], out[i] = out[i - 1];
    age[i] = a, out[i] = s->id << 16 | (u32)q;
  }
  return n;
}

/* A dirty page to write ahead: of the pages eviction takes next (as many
   as clean_frames, less the free frames), the oldest dirty one; -1 if
   none. The lock is held. */
static u32 resident(struct vm_space *s);
static int dirty_candidate(void) {
  int was = mx_di();
  u32 k = vm.nfree < vm.clean_frames ? vm.clean_frames - vm.nfree : 0, pg[16];
  /* the space that asked has a limit of its own (mx_vm_config.frames): its
     pages go at that limit, whatever the pool has free */
  struct vm_space *own = wfor && wfor->max_frames ? wfor : 0;
  if (own) {
    u32 has = resident(own), room = own->max_frames > has ? own->max_frames - has : 0;
    k = room < vm.clean_frames ? vm.clean_frames - room : 0;
  }
  u32 n = oldest_of(k, pg, own);
  int q = -1;
  for (u32 i = 0; i < n && q < 0; i++)
    if (FLAGS(OUT_SPACE(pg[i]), OUT_PAGE(pg[i])) & PG_DIRTY)
      q = (int)pg[i];
  mx_irq_restore(was);
  return q;
}

static u8 wstack[8192] MX_ALIGNED(16);
/* The writer writes in the quiet between faults only. Its write takes the
   swap file for about 7 ms (a memory card or USB), and a fault that comes
   meanwhile waits for all of it; under steady paging that made the faults
   no shorter than without the writer (Quake 3 timedemos, 2026-11-17). So it
   starts a write only when no fault came for WRITER_QUIET_US (longer than
   the faults of one burst are apart, shorter than a frame), and looks
   again after that long while they keep coming: then the faults write what
   they take themselves, as without it. */
#define WRITER_QUIET_US 3000u
static u32 writer_yields; /* times it stopped for a fault (the VM's report) */
static void wlock(void);

static void writer(void *arg) {
  (void)arg;
  for (;;) {
    mx_bios_wait_sema(vm.wsema);
    for (u32 seen = ~0u; seen != vm.st.faults;) {
      seen = vm.st.faults;
      mx_sleep_us(WRITER_QUIET_US);
    }
    wlock();
    for (u32 at = vm.st.faults;;) {
      if (at != vm.st.faults) { /* a fault came: not in its way; woken again by it */
        writer_yields++;
        break;
      }
      int q = dirty_candidate();
      if (q < 0)
        break;
      struct vm_space *s = OUT_SPACE((u32)q);
      u32 pg = OUT_PAGE((u32)q), f = FRAME_OF(s, pg) - 1u;
      /* pinned for the write (not evicted, not moved); clean from now: a
         store meanwhile makes it dirty again (TLB modified; on PCSX2, which
         ignores D, it is unmapped and dirty when mapped again) */
      int was = mx_di();
      PINS(s, pg)++;
      FLAGS(s, pg) &= (u8)~PG_DIRTY;
      if (vm.dbit) {
        LO(s, pg) &= ~LO_D;
        tlb_sync_s(s, pg);
      } else
        unmap_s(s, pg);
      mx_irq_restore(was);
      if (!SLOT_OF(s, pg))
        SLOT_OF(s, pg) = slot_take(pg);
      wspace = s;
      unlock();
      swap_io_s(s, pg, f, 1);
      wlock();
      wspace = 0;
      was = mx_di();
      PINS(s, pg)--;
      FLAGS(s, pg) |= PG_SWAP;
      mx_irq_restore(was);
      vm.st.writer_outs++;
    }
    unlock();
  }
}

/* <mx/vm.h>'s mx_vm_clean: every written page of the caller's space that is
   resident and not pinned goes to the swap file now and stays resident, so
   eviction later drops it instead of writing it (the program calls it where
   a wait is fine: after a level's load). A page at a time, as the writer:
   the lock is let go for each write, so the program's other threads fault
   between them. Returns the pages written; -1 without VM or without a
   swap file the caller's pages may go to. */
int mx__vm_clean(void) {
  if (!vm.active || vm.fd < 0 || (swap_owner && swap_owner != vs))
    return -1;
  struct vm_space *s = vs;
  int n = 0;
  for (u32 f = 0; f < vm.nframes; f++) {
    lock();
    int was = mx_di();
    int q = page_in(f);
    u32 pg = (u32)q;
    if (q < 0 || space_in(f) != s || PINS(s, pg) || (FLAGS(s, pg) & (PG_BUSY | PG_DIRTY)) != PG_DIRTY) {
      mx_irq_restore(was);
      unlock();
      continue;
    }
    /* as the writer: pinned for the write, clean from now (a store
       meanwhile makes it dirty again) */
    PINS(s, pg)++;
    FLAGS(s, pg) &= (u8)~PG_DIRTY;
    if (vm.dbit) {
      LO(s, pg) &= ~LO_D;
      tlb_sync_s(s, pg);
    } else
      unmap_s(s, pg);
    mx_irq_restore(was);
    if (!SLOT_OF(s, pg))
      SLOT_OF(s, pg) = slot_take(pg);
    unlock();
    swap_io_s(s, pg, f, 1);
    was = mx_di();
    PINS(s, pg)--;
    FLAGS(s, pg) |= PG_SWAP;
    mx_irq_restore(was);
    vm.st.swap_outs++;
    n++;
  }
  return n;
}

static void writer_make(u32 clean, int prio);
static void writer_start(u32 clean) {
  writer_make(clean, mx_thread_prio(mx_thread_self()));
}
static void writer_make(u32 clean, int prio) {
  if (prio < 1) {
    mx_printf("mx_vm_init: clean_frames: the thread is at priority %d, the writer cannot run "
              "above it; no writer\n",
              prio);
    return;
  }
  struct {
    s32 count, max_count, init_count, wait_threads;
    u32 attr, option;
  } sp = {0, 1, 0, 0, 0, 0};
  vm.wsema = mx_bios_create_sema(&sp);
  vm.clean_frames = clean < vm.nframes / 2 ? clean : vm.nframes / 2;
  int id = vm.wsema < 0 ? -1 : mx_thread_start(writer, 0, wstack, sizeof wstack, prio - 1);
  if (id < 0) {
    mx_printf("mx_vm_init: the writer thread did not start\n");
    vm.wsema = -1;
  } else {
    mx__thread_keep(id);
    wthread = id;
  }
}

/* A program that got a space (mx__vm_space_new: the VM was on already)
   asks for the writer, mx_vm_config.clean_frames, after its swap file is
   there. 1: the thread was started now, in this program's call: ids are
   the thread, its semaphore and the VM's lock, for a kernel to give the
   first two to the process the VM ends with. 0: nothing started (it runs
   already and now keeps clean frames clean for this space's program, or
   no swap file, or none asked for). */
int mx__vm_writer(u32 clean, int ids[3]) {
  if (!vm.active || !clean || vm.fd < 0)
    return 0;
  wfor = vs;
  if (vm.wsema >= 0) {
    vm.clean_frames = clean < vm.nframes / 2 ? clean : vm.nframes / 2;
    /* its process waits for this program, its threads suspended (a second
       program started by the one the VM ends with): this one goes on */
    mx_bios_resume_thread(wthread);
    return 0;
  }
  writer_start(clean);
  if (vm.wsema < 0)
    return 0;
  ids[0] = wthread, ids[1] = vm.wsema, ids[2] = vm.lock;
  return 1;
}

/* Take a frame: a free one, or the one of the page used longest ago (LRU
   by the stamps of its refills: a refill is a use, and each vblank the
   VM's entries leave the TLB (vblank), so a page in use refills at least
   that often), written out if dirty. Returns the frame, marked taken. The
   lock is held. Clean pages are not preferred: a program's code in VM is
   clean (read from its ELF) and among the hottest; with clean ones taken
   first, Quake III's loading went to frames of 10 s on the PS2
   (2026-11-01). In Quake III's trace (tools/vmsim.py) LRU paged a third of
   what the clock paged that came before. */
static u32 evict_of(struct vm_space *only) {
  mx_vm_unpin_done();
  if (vm.wsema >= 0)
    mx_bios_signal_sema(vm.wsema); /* a frame goes: the writer cleans the next ones */
  int was = mx_di();
  int f = only ? -1 : frame_take(); /* freed meanwhile */
  if (f >= 0) {
    mx_irq_restore(was);
    return (u32)f;
  }
  u32 o;
  if (!oldest_of(1, &o, only)) {
    mx_irq_restore(was);
    vm_fatal(vm.fd < 0 ? "out of memory: every frame pinned or written, and no swap file"
                       : "out of memory: every frame is pinned",
             0);
  }
  struct vm_space *s = OUT_SPACE(o);
  u32 pg = OUT_PAGE(o);
  u32 fr = FRAME_OF(s, pg) - 1u;
  unmap_s(s, pg);
  FLAGS(s, pg) |= PG_BUSY;
  mx_irq_restore(was);
  write_out_s(s, pg, fr);
  was = mx_di();
  FLAGS(s, pg) &= (u8)~(PG_BUSY | PG_DIRTY | PG_REF);
  FRAME_OF(s, pg) = 0;
  vm.page_of[fr] = FRAME_TAKEN;
  mx_irq_restore(was);
  return fr;
}
static u32 evict(void) { return evict_of(0); }

/* The frames that hold pages of space s */
static u32 resident(struct vm_space *s) {
  u32 n = 0;
  for (u32 f = 0; f < vm.nframes; f++)
    n += page_in(f) >= 0 && space_in(f) == s;
  return n;
}
/* A frame for a page of the current space, taken: at its limit one of its
   own pages goes; else a free one, or the LRU's over all spaces. */
static u32 frame_for_vs(void) {
  if (vs->max_frames && resident(vs) >= vs->max_frames)
    return evict_of(vs);
  int was = mx_di();
  int f = frame_take();
  mx_irq_restore(was);
  return f >= 0 ? (u32)f : evict();
}

/* Pages read without the VM lock (kernel version 44): a fault or a pin of
   another page goes on meanwhile (Quake 3: the program's faults waited
   0.2-0.4 s of a 23 s timedemo for the lock while the pager read a file
   page, about 6 ms each, a lost field). The page is PG_BUSY and has no
   frame yet; its frame is taken (FRAME_TAKEN: no scan sees it). A thread
   that needs the page waits for it (busy_wait); mx_vm_unmap_file waits for
   the pages of its file; the end of a space takes back the frames of its
   own (its threads are gone). One entry for each thread reading; with all
   in use the read is done under the lock, as before. */

/* The lock is held: let it go until a page read without it is in. The
   caller looks again (the page, and whether its file is still mapped). */
static void lock(void);
static void unlock(void);
static void busy_wait(void) {
  bwaiters++;
  unlock();
  mx_bios_wait_sema(bsema);
  lock();
}
/* The lock is held: a page came in; the waiters look again */
static void busy_done(void) {
  for (; bwaiters; bwaiters--)
    mx_bios_signal_sema(bsema);
}
/* a page of space s in [lo, hi) on its way in without the lock */
static int in_transit(struct vm_space *s, u32 lo, u32 hi) {
  for (u32 i = 0; i < NTRANSIT; i++)
    if (transit[i].s == s && transit[i].pg - lo < hi - lo)
      return 1;
  return 0;
}

/* Make page pg resident at frame f (a free frame, taken), then map it. The
   lock is held; with unlocked, it is let go for a read (the caller then
   looks at nothing it saw before but this page). */
static void place_s(struct vm_space *s, u32 pg, u32 f, int write, int unlocked) {
  leaf_need(s, pg);
  int was = mx_di();
  FLAGS(s, pg) |= PG_BUSY; /* another thread's fault waits */
  mx_irq_restore(was);
  u8 fl = FLAGS(s, pg);
  if (fl & PG_LOST)
    vm_fatal("its page was in the swap file of a device that was removed", pg);
  int t = -1;
  if ((fl & (PG_SWAP | PG_FILE)) && unlocked && bsema >= 0 && vm.bpp == 1) {
    was = mx_di();
    for (u32 i = 0; i < NTRANSIT && t < 0; i++)
      if (!transit[i].s)
        t = (int)i, transit[i].s = s, transit[i].pg = pg, transit[i].f = f,
        transit[i].tid = mx_thread_self();
    mx_irq_restore(was);
  }
  if (t >= 0)
    unlock();
  if (fl & PG_SWAP) {
    swap_io_s(s, pg, f, 0);
    code_sync();
  } else if (fl & PG_FILE) {
    file_in_s(s, pg, f);
    code_sync();
  } else
    copy_frame(f, -1);
  if (t >= 0) {
    lock();
    if (transit[t].s != s) /* its space ended meanwhile (and took the frame back) */
      return;
    transit[t].s = 0;
    busy_done();
  }
  if (fl & PG_SWAP)
    vm.st.swap_ins++;
  else if (fl & PG_FILE)
    vm.st.file_ins++;
  else
    vm.st.zero_fills++;
  was = mx_di();
  FLAGS(s, pg) &= (u8)~PG_BUSY;
  frame_give_s(s, pg, f);
  map_s(s, pg, write);
  mx_irq_restore(was);
}
static void place(u32 pg, u32 f, int write) { place_s(vs, pg, f, write, 0); }

/* Page pg resident and mapped. The lock is held; it may be let go
   meanwhile (a read, or another thread's read of this page). */
static void fault_in(u32 pg, int write) {
  struct vm_space *s = vs;
  for (;;) {
    leaf_need(s, pg);
    int was = mx_di();
    if (FRAME_OF(s, pg)) {
      map_s(s, pg, write);
      mx_irq_restore(was);
      return;
    }
    int busy = FLAGS(s, pg) & PG_BUSY;
    mx_irq_restore(was);
    if (!busy)
      break;
    busy_wait(); /* another thread reads it */
    if (pg >= VM_PAGES && !is_core_pg(pg) && !piece_of(s, pg))
      vm_fatal("a mapped file used after mx_vm_unmap_file", pg);
  }
  if (!flog.buf || flog.space != s) {
    place_s(s, pg, frame_for_vs(), write, 1);
    return;
  }
  u32 c0 = mx_count(), outs = vm.st.swap_outs, fl = FLAGS(s, pg);
  place_s(s, pg, frame_for_vs(), write, 1);
  u32 kind = fl & PG_SWAP ? MX_VM_FAULT_SWAP : fl & PG_FILE ? MX_VM_FAULT_FILE : MX_VM_FAULT_ZERO;
  flog_push(page_va(pg) | kind | flog.src | (write ? MX_VM_FAULT_WRITE : 0) |
                (outs != vm.st.swap_outs ? MX_VM_FAULT_OUT : 0),
            flog.src ? 0 : flog.epc, mx_count() - c0);
}

static int lock_owner; /* the thread that has it (vm_fatal gives it up) */
static void lock(void) {
  u32 t0 = mx_count();
  mx_bios_wait_sema(vm.lock);
  lock_owner = mx_thread_self();
  vm.st.us_lock += (mx_count() - t0) / (MX_EE_HZ / 1000000u);
}
/* the writer's: its waits are not a fault's (us_lock) */
static void wlock(void) {
  mx_bios_wait_sema(vm.lock);
  lock_owner = mx_thread_self();
}
static void unlock(void) {
  lock_owner = 0;
  mx_bios_signal_sema(vm.lock);
}
/* the kernel's (apps/mxos exec.c): the thread that has the VM's lock, 0:
   none; a process's threads are held only while none of them has it */
int mx__vm_lock_holder(void) { return lock_owner; }

/* Debugging (the same): where the slow path is: 1 entered, 2 has the
   lock, 3 done, 0 resumed. */
volatile u32 mx__vm_where;
/* Debugging: the last page fault handled in the thread: the instruction
   and the address. */
volatile u32 mx__vm_fault_epc, mx__vm_fault_va;
/* Back to the faulting instruction (tlb.S: syscall -VM_RESUME_SYSCALL, whose
   handler reads f and the kernel's entry puts 16 bytes below sp, both at
   EXL = 1). Interrupts off and both in the TLB first: on a core beside they
   have entries of the ring only, and a switch takes them (mx__vm_core_out);
   Status comes back from f. */
static void __attribute__((noreturn)) resume(struct mx__vm_x *f) {
  mx_di();
  volatile u32 *a = (volatile u32 *)f;
  (void)a[0], (void)a[VMX_SIZE / 4 - 1];
  __asm__ volatile("lw $8, -16($29)\n\tlw $8, -4($29)" : : : "$8", "memory");
  mx__vm_resume(f);
}

void mx__vm_slow(struct mx__vm_x *f) {
  if ((f->cause >> 2 & 31) == 9) {
    u32 insn = *(const u32 *)(uintptr_t)f->epc;
    f->epc += 4;
    break_fn(insn >> 6 & 0xFFFFF);
    resume(f);
  }
  mx__vm_fault_epc = f->epc, mx__vm_fault_va = f->badvaddr;
  mx__vm_where = 1;
  irq_check(0x30);
  lock();
  mx__vm_where = 2;
  /* under the lock: another thread may have unmapped the file meanwhile */
  u32 pg = va_page(f->badvaddr);
  if (pg == ~0u && f->badvaddr - MX_CORE_LO < MX_CORE_HI - MX_CORE_LO) {
    /* a page of its core's fast part, which is whole again meanwhile
       (mx__vm_core_join: it is in front): the access again */
    unlock();
    mx__vm_where = 3;
    resume(f);
  }
  if (pg == ~0u) {
    mx_printf("\nVM: a page fault at %p, in a file that was unmapped meanwhile\n",
              (void *)(uintptr_t)f->badvaddr);
    vm_fatal("a mapped file used after mx_vm_unmap_file", 0);
  }
  vm.st.faults++;
  flog.epc = f->epc, flog.src = 0;
  fault_in(pg, (f->cause >> 2 & 31) == 3);
  unlock();
  mx__vm_where = 3;
  irq_check(0x31);
  resume(f);
}

/* ---- pins and pieces ------------------------------------------------------------- */

static u32 first_page(const void *p) { return va_page((u32)(uintptr_t)p); }
static u32 last_page(const void *p, u32 bytes) {
  return va_page((u32)(uintptr_t)p + (bytes ? bytes : 1) - 1);
}

/* [p, p + bytes) in one window in use */
static int in_vm(const void *p, u32 bytes) {
  u32 a = first_page(p), b = last_page(p, bytes);
  return vm.active && a != ~0u && b != ~0u && b >= a && is_mapped(a) == is_mapped(b) &&
         (uintptr_t)p + bytes >= (uintptr_t)p;
}

/* Frames [f0, f0 + n) hold pages a.. in order? */
static int contiguous(u32 a, u32 n) {
  u32 f0 = FRAME_OF(vs, a);
  for (u32 i = 0; i < n; i++)
    if (!f0 || FRAME_OF(vs, a + i) != f0 + i)
      return 0;
  return 1;
}

/* Move the page in frame fr (not pinned) elsewhere: to a free frame
   outside [lo, hi), or to the swap file; fr is then free. The lock is
   held. */
static void vacate(u32 fr, u32 lo, u32 hi) {
  u32 q = (u32)page_in(fr);
  struct vm_space *s = space_in(fr); /* any space's */
  int was = mx_di();
  int to = -1;
  for (u32 f = 0; f < vm.nframes && to < 0; f++)
    if (!vm.page_of[f] && (f < lo || f >= hi))
      to = (int)f;
  unmap_s(s, q);
  FLAGS(s, q) |= PG_BUSY;
  if (to >= 0) {
    vm.nfree--;
    vm.page_of[to] = FRAME_TAKEN;
  }
  mx_irq_restore(was);
  if (to >= 0)
    copy_frame((u32)to, (int)fr);
  else
    write_out_s(s, q, fr);
  irq_check(0x20);
  was = mx_di();
  FLAGS(s, q) &= (u8)~PG_BUSY;
  vm.page_of[fr] = 0;
  vm.nfree++;
  frame_freed(fr);
  vm.moves++;
  if (to >= 0) {
    frame_give_s(s, q, (u32)to);
    map_s(s, q, 0);
  } else {
    FLAGS(s, q) &= (u8)~(PG_DIRTY | PG_REF);
    FRAME_OF(s, q) = 0;
  }
  mx_irq_restore(was);
}

/* Pages a..a+n-1 into frames [f0, f0 + n) in order. The lock is held;
   none of the frames holds a pinned page outside the range (nor, then,
   inside it: pinned pages of the range are where they belong or the range
   was not pinned). */
static void gather(u32 a, u32 n, u32 f0) {
  for (u32 i = 0; i < n; i++) {
    u32 fr = f0 + i, pg = a + i;
    if (FRAME_OF(vs, pg) == fr + 1 && space_in(fr) == vs)
      continue;
    if (page_in(fr) >= 0)
      vacate(fr, f0, f0 + n);
    irq_check(0x21);
    int was = mx_di();
    vm.page_of[fr] = FRAME_TAKEN;
    vm.nfree--;
    if (FRAME_OF(vs, pg)) { /* resident elsewhere: copy it here */
      u32 from = FRAME_OF(vs, pg) - 1u;
      unmap(pg);
      FLAGS(vs, pg) |= PG_BUSY;
      mx_irq_restore(was);
      copy_frame(fr, (int)from);
      irq_check(0x22);
      was = mx_di();
      FLAGS(vs, pg) &= (u8)~PG_BUSY;
      vm.page_of[from] = 0;
      vm.nfree++;
      frame_freed(from);
      frame_give(pg, fr);
      map(pg, 0);
      mx_irq_restore(was);
    } else {
      mx_irq_restore(was);
      place(pg, fr, 0);
    }
  }
}

/* A run of n frames that holds no pinned page outside [a, a + n). */
static int find_run(u32 a, u32 n) {
  for (u32 f0 = 0; f0 + n <= vm.nframes; f0++) {
    u32 i = 0;
    for (; i < n; i++) {
      int q = page_in(f0 + i);
      struct vm_space *s = q >= 0 ? space_in(f0 + i) : vs;
      if (vm.page_of[f0 + i] >= FRAME_PINNED || is_home(f0 + i) ||
          (q >= 0 && PINS(s, q) && (s != vs || (u32)q < a || (u32)q >= a + n)))
        break;
    }
    if (i == n)
      return (int)f0;
    f0 += i; /* past the pinned one */
  }
  return -1;
}

/* A page about to be pinned that sits in a core's own frame (is_home):
   moved to a free frame that is not, if there is one, so that the core can
   have it back while this one stays pinned. The lock is held. */
static void off_home(u32 pg) {
  u32 fr = FRAME_OF(vs, pg) - 1u;
  if (!FRAME_OF(vs, pg) || !is_home(fr) || (FLAGS(vs, pg) & PG_BUSY))
    return;
  int to = frame_out_of_homes();
  if (to < 0)
    return;
  int was = mx_di();
  unmap(pg);
  FLAGS(vs, pg) |= PG_BUSY;
  mx_irq_restore(was);
  copy_frame((u32)to, (int)fr);
  was = mx_di();
  FLAGS(vs, pg) &= (u8)~PG_BUSY;
  vm.page_of[fr] = 0;
  vm.nfree++;
  frame_freed(fr);
  vm.moves++;
  frame_give(pg, (u32)to);
  map(pg, 0);
  mx_irq_restore(was);
}

int mx_vm_pin(const void *p, u32 bytes, u32 flags) {
  if (!mx_is_vm(p))
    return 0;
  if (!in_vm(p, bytes))
    return -1;
  u32 a = first_page(p), b = last_page(p, bytes), n = b - a + 1;
  if ((flags & MX_VM_PIN_WRITE) && is_mapped(a))
    return -1; /* mapped files are read-only */
  irq_check(0x40);
  lock();
  if ((flags & MX_VM_PIN_DMA) && !contiguous(a, n)) {
    int f0 = -1;
    /* pinned pages may be in use by a transfer: they are not moved */
    for (u32 pg = a; pg <= b && f0 == -1; pg++)
      if (PINS(vs, pg))
        f0 = -2;
    if (f0 == -1)
      f0 = find_run(a, n);
    if (f0 < 0) {
      unlock();
      return -1;
    }
    gather(a, n, (u32)f0);
    irq_check(0x41);
  }
  u32 lo = (u32)(uintptr_t)p, hi = lo + bytes;
  for (u32 pg = a; pg <= b; pg++) {
    u32 va = page_va(pg);
    if ((flags & MX_VM_PIN_OVERWRITE) && va >= lo && va + PAGE <= hi && !FRAME_OF(vs, pg) &&
        !(FLAGS(vs, pg) & PG_BUSY)) { /* (being read by another thread: fault_in waits) */
      /* overwritten whole: a frame, nothing read into it */
      leaf_need(vs, pg);
      int was = mx_di();
      int f = frame_take();
      mx_irq_restore(was);
      f = f >= 0 ? f : (int)evict();
      was = mx_di();
      frame_give(pg, (u32)f);
      FLAGS(vs, pg) |= PG_RAW;
      map(pg, 1);
      mx_irq_restore(was);
      vm.st.overwrites++;
    } else {
      flog.src = MX_VM_FAULT_PIN;
      fault_in(pg, (flags & MX_VM_PIN_WRITE) != 0);
    }
    if (PINS(vs, pg) == 255)
      vm_fatal("mx_vm_pin: pinned 255 times", pg);
    if (!PINS(vs, pg))
      off_home(pg);
    int was = mx_di();
    if (!PINS(vs, pg)++)
      vm.st.pinned++;
    if (flags & MX_VM_PIN_WRITE) {
      FLAGS(vs, pg) |= PG_DIRTY;
      map(pg, 1);
    }
    if (vm.bpp > 1) /* the trace: the blocks the DMAC or the IOP touches */
      for (u32 b = 0; b < BPP; b++)
        if (va + (b + 1) * BLK > lo && va + b * BLK < hi)
          tr_note(pg * BPP + b, (flags & MX_VM_PIN_WRITE) != 0);
    mx_irq_restore(was);
  }
  unlock();
  return 0;
}

/* After a transfer into [p, p + bytes) pinned with MX_VM_PIN_OVERWRITE
   that wrote only its first done bytes: the rest of the pages not filled
   gets their contents back (from the swap file or the file; zero for a new
   page), through a frame taken for the time. */
void mx_vm_overwrite_done(const void *p, u32 bytes, u32 done) {
  if (!mx_is_vm(p) || !in_vm(p, bytes))
    return;
  u32 end = (u32)(uintptr_t)p + done;
  lock();
  for (u32 pg = first_page(p), b = last_page(p, bytes); pg <= b; pg++) {
    if (!(FLAGS(vs, pg) & PG_RAW))
      continue;
    u32 va = page_va(pg), from = end > va ? end - va : 0;
    u8 *d = frame_ptr(FRAME_OF(vs, pg) - 1u);
    if (from < PAGE) {
      if (FLAGS(vs, pg) & (PG_SWAP | PG_FILE)) {
        int was = mx_di();
        int t = frame_take();
        mx_irq_restore(was);
        u32 tf = t >= 0 ? (u32)t : evict();
        if (FLAGS(vs, pg) & PG_SWAP)
          swap_io(pg, tf, 0);
        else
          file_in(pg, tf);
        __builtin_memcpy(d + from, frame_ptr(tf) + from, PAGE - from);
        was = mx_di();
        vm.page_of[tf] = 0;
        vm.nfree++;
        frame_freed(tf);
        mx_irq_restore(was);
        vm.st.restores++;
      } else
        __builtin_memset(d + from, 0, PAGE - from);
      code_sync();
    }
    int was = mx_di();
    FLAGS(vs, pg) &= (u8)~PG_RAW;
    mx_irq_restore(was);
  }
  unlock();
}

void mx_vm_unpin(const void *p, u32 bytes) {
  if (!mx_is_vm(p) || !in_vm(p, bytes))
    return;
  int was = mx_di();
  for (u32 pg = first_page(p), b = last_page(p, bytes); pg <= b; pg++)
    if (PINS(vs, pg) && !--PINS(vs, pg)) {
      vm.st.pinned--;
      FLAGS(vs, pg) &= (u8)~PG_RAW; /* overwritten (or not: then its contents are lost) */
    }
  mx_irq_restore(was);
}


u32 mx_vm_unpin_done(void) {
  int was = mx_di();
  for (u32 i = 0; i < nlater;) {
    if (mx_event_done(later[i].e)) {
      /* in its own space (interrupts off: no fault sees vs meanwhile) */
      struct vm_space *now = vs;
      vs = later[i].s ? later[i].s : vs;
      mx_vm_unpin(later[i].p, later[i].bytes);
      vs = now;
      later[i] = later[--nlater];
    } else
      i++;
  }
  u32 n = nlater;
  mx_irq_restore(was);
  return n;
}

void mx_vm_unpin_after(const void *p, u32 bytes, mx_event e) {
  if (!mx_is_vm(p))
    return;
  while (mx_vm_unpin_done() == NLATER)
    ; /* full: the oldest transfers end first */
  int was = mx_di();
  later[nlater].p = p, later[nlater].bytes = bytes, later[nlater].e = e, later[nlater].s = vs;
  nlater++;
  mx_irq_restore(was);
}

static mx_paddr page_paddr(u32 pg) {
  return mx_paddr_of(frame_ptr(FRAME_OF(vs, pg) - 1u));
}

static void pieces_fault(const void *p, u32 bytes, const char *what) __attribute__((noreturn));
static void pieces_fault(const void *p, u32 bytes, const char *what) {
  mx_printf("\nDMA: %u bytes at %p: %s\n", bytes, p, what);
  mx__paddr_fault(p, bytes);
}

u32 mx_vm_pieces(const void *p, u32 bytes, struct mx_vm_piece *pc, u32 max) {
  if (!mx_is_vm(p)) {
    if (!max)
      pieces_fault(p, bytes, "no room for its pieces");
    pc[0].addr = mx_paddr_of(p);
    pc[0].bytes = bytes;
    return 1;
  }
  if (!in_vm(p, bytes))
    pieces_fault(p, bytes, "VM not in use there");
  u32 n = 0, off = (uintptr_t)p & (PAGE - 1);
  for (u32 pg = first_page(p), left = bytes; left;) {
    if (!PINS(vs, pg) || !FRAME_OF(vs, pg))
      pieces_fault(p, bytes, "VM not pinned (mx_vm_pin)");
    u32 k = PAGE - off < left ? PAGE - off : left;
    mx_paddr a = mx_paddr_add(page_paddr(pg), off);
    if (n && pc[n - 1].addr.v + pc[n - 1].bytes == a.v)
      pc[n - 1].bytes += k;
    else {
      if (n == max)
        pieces_fault(p, bytes, "in more pieces than the transfer takes (MX_VM_PIN_DMA)");
      pc[n].addr = a;
      pc[n++].bytes = k;
    }
    left -= k, off = 0, pg++;
  }
  return n;
}

struct mx_vm_piece mx_vm_first_piece(const void *p, u32 bytes) {
  struct mx_vm_piece pc = {mx_paddr_of(0), bytes};
  if (!mx_is_vm(p)) {
    pc.addr = mx_paddr_of(p);
    return pc;
  }
  if (!in_vm(p, bytes))
    pieces_fault(p, bytes, "VM not in use there");
  u32 off = (uintptr_t)p & (PAGE - 1), got = 0;
  for (u32 pg = first_page(p); got < bytes; pg++, off = 0) {
    if (!PINS(vs, pg) || !FRAME_OF(vs, pg))
      pieces_fault(p, bytes, "VM not pinned (mx_vm_pin)");
    mx_paddr a = mx_paddr_add(page_paddr(pg), off);
    if (got && pc.addr.v + got != a.v)
      break;
    if (!got)
      pc.addr = a;
    got += PAGE - off < bytes - got ? PAGE - off : bytes - got;
  }
  pc.bytes = got;
  return pc;
}

mx_paddr mx__vm_paddr(const void *p, u32 bytes) {
  struct mx_vm_piece pc = mx_vm_first_piece(p, bytes);
  if (pc.bytes != bytes)
    pieces_fault(p, bytes, "VM in more than one physical piece (pin it with MX_VM_PIN_DMA)");
  return pc.addr;
}

void mx__paddr_fault(const void *p, u32 bytes) {
  mx_printf("\nDMA: %p (%u bytes) is not core memory: DMA tags, chains, rings and their "
            "addresses must be core or pinned (static data, mx_heap_alloc of MX_MEM_PINNED); VM data "
            "only through mx_vm_pin (<mx/dma.h>)\n",
            p, bytes);
  MX_TEST_END(255);
  if (mx__crash_end)
    mx__crash_end(255); /* in a kernel: the program's end */
  mx_exit(255);
}

/* ---- pinned memory, heaps of pages (mem.c) ------------------------------------------ */

/* A run of n frames, from the top down, of free frames and pages that may
   move (not pinned, not busy): pinned memory gathers at the top. */
static int pin_run(u32 n, u32 align) {
  for (int f0 = (int)vm.nframes - (int)n; f0 >= 0; f0--) {
    if (((u32)(uintptr_t)frame_ptr((u32)f0) - MX_PHYS_WIN) % align)
      continue;
    u32 i = 0;
    for (; i < n; i++) {
      u32 f = (u32)f0 + i;
      if (vm.page_of[f] >= FRAME_PINNED || is_home(f))
        break;
      int q = page_in(f);
      struct vm_space *s = q >= 0 ? space_in(f) : vs;
      if (q >= 0 && (PINS(s, q) || (FLAGS(s, q) & PG_BUSY)))
        break;
    }
    if (i == n)
      return f0;
    f0 = f0 + (int)i - (int)n + 1; /* below the one in the way, after the f0-- */
  }
  return -1;
}

/* bytes (whole frames) of pinned memory: a run of frames out of the pool,
   the pages in it moved out (to free frames, or the swap file). Its address
   in MX_PHYS_WIN, or 0. Thread code with interrupts on. _aligned: its
   physical address a multiple of align (a program's core, mapped in pieces
   of up to 4 MiB: the kernel's tlb_core_map). */
void *mx__vm_frames_take_aligned(u32 bytes, u32 align) {
  u32 n = (bytes + PAGE - 1) / PAGE;
  if (!vm.active || !n || n > vm.nframes || !align)
    return 0;
  irq_check(0x50);
  lock();
  int f0 = pin_run(n, align);
  if (f0 < 0) {
    unlock();
    return 0;
  }
  for (u32 i = 0; i < n; i++) {
    u32 fr = (u32)f0 + i;
    if (page_in(fr) >= 0)
      vacate(fr, (u32)f0, (u32)f0 + n);
    int was = mx_di();
    vm.page_of[fr] = FRAME_PINNED;
    vm.frame_space[fr] = (u8)vs->id; /* whose: back to the pool with its space */
    vm.nfree--;
    mx_irq_restore(was);
  }
  vm.pinned_frames += n;
  unlock();
  return frame_ptr((u32)f0);
}
void *mx__vm_frames_take(u32 bytes) { return mx__vm_frames_take_aligned(bytes, 1); }

/* The frame at a physical address out of the pool for good: memory in the
   frames' range that is not the VM's (a kernel's: what the IOP writes at a
   fixed address). Right after the VM is made, while the frame is free. 0, or
   -1. */
int mx__vm_frame_reserve(u32 phys) {
  u32 f = (u32)((u8 *)(uintptr_t)(MX_PHYS_WIN + phys) - vm.frames) / PAGE;
  if (!vm.active || MX_PHYS_WIN + phys < (u32)(uintptr_t)vm.frames || f >= vm.nframes)
    return -1;
  int was = mx_di(), r = -1;
  if (vm.page_of[f] == 0) {
    vm.page_of[f] = FRAME_PINNED;
    vm.frame_space[f] = (u8)vs->id;
    vm.nfree--;
    vm.pinned_frames++;
    r = 0;
  }
  mx_irq_restore(was);
  return r;
}

void mx__vm_frames_give(void *p, u32 bytes) {
  u32 n = (bytes + PAGE - 1) / PAGE, f0 = (u32)((u8 *)p - vm.frames) / PAGE;
  int was = mx_di();
  for (u32 i = 0; i < n; i++)
    if (vm.page_of[f0 + i] == FRAME_PINNED) {
      vm.page_of[f0 + i] = 0;
      vm.nfree++;
      frame_freed(f0 + i);
      vm.pinned_frames--;
    }
  mx_irq_restore(was);
}

/* ---- a core's fast part as pages (mx OS plan step 6, part 5) ------------------

   While its process is not in front, the fast part of a core (its code and
   core heap; the interrupt part stays pinned where it is: what runs with
   interrupts off and what the IOP writes) is pages of the process's space on
   the frames it has: nothing moves, the pages are its newest (its other
   pages go first), and the LRU takes them only when the one in front needs
   frames (written to the swap
   file: they have no other copy). The frames stay its own (is_home): no
   pinned run or pinned page goes there, and at mx__vm_core_join each page
   comes back to its frame, so the core is whole again where it was, its
   large TLB entries as before. keep: ranges (va pairs) whose pages stay
   pinned meanwhile (thread stacks: a fault frame is written there at EXL =
   1; the kernel's records of it). Thread code (the kernel's command
   thread), the space not the live one. */
int mx__vm_core_split(struct vm_space *s, u32 va, u32 bytes, u32 phys, const u32 *keep, int nkeep) {
  u32 n = bytes / PAGE, f0 = (u32)((u8 *)(uintptr_t)(MX_PHYS_WIN + phys) - vm.frames) / PAGE;
  if (!vm.active || !s || s == &space0 || s == vs || s->core_n || !n || (va | phys) % PAGE ||
      va + bytes > MX_CORE_HI || f0 + n > vm.nframes || vm.bpp > 1)
    return -1;
  irq_check(0x58);
  lock();
  for (u32 i = 0; i < n; i++)
    if (vm.page_of[f0 + i] != FRAME_PINNED) {
      unlock();
      return -1;
    }
  s->core_va = va, s->core_f0 = f0;
  for (u32 i = 0; i < n; i++) {
    u32 pg = CORE_PG0 + va / PAGE + i, f = f0 + i, a = va + i * PAGE;
    leaf_need(s, pg);
    int pin = 0;
    for (int k = 0; k < nkeep; k++)
      pin |= keep[2 * k] < a + PAGE && keep[2 * k + 1] > a;
    int was = mx_di();
    FLAGS(s, pg) = PG_DIRTY; /* no copy anywhere else */
    vm.page_of[f] = (u16)(pg + 1);
    vm.frame_space[f] = (u8)s->id;
    FRAME_OF(s, pg) = (u16)(f + 1);
    map_s(s, pg, 1);
    STAMP(s, pg) = F.refills; /* the newest of its pages: its core goes last */
    if (pin && !PINS(s, pg)++)
      vm.st.pinned++;
    vm.pinned_frames--;
    home_set(f, 1);
    mx_irq_restore(was);
  }
  int was = mx_di();
  s->core_n = n; /* va_page knows them from here (the space is not live) */
  mx_irq_restore(was);
  unlock();
  return 0;
}

/* Back in front (before its core is mapped again): each page of the fast
   part in its own frame, the frames pinned again (the kernel's, as at the
   core's placing), the pages gone from the space. What is in such a frame
   now moves elsewhere; a page of another's pinned there meanwhile (it was
   not moved off: no free frame then) is waited for. Thread code, the space
   not the live one. */
void mx__vm_core_join(struct vm_space *s) {
  if (!vm.active || !s || !s->core_n)
    return;
  irq_check(0x59);
  lock();
  u32 n = s->core_n, f0 = s->core_f0, pg0 = CORE_PG0 + s->core_va / PAGE, waits = 0;
  for (u32 i = 0; i < n; i++) {
    u32 fr = f0 + i, pg = pg0 + i;
    for (;;) {
      while (FLAGS(s, pg) & PG_BUSY) { /* the writer has it */
        unlock();
        mx_sleep_us(1000);
        lock();
      }
      if (FRAME_OF(s, pg) == fr + 1)
        break; /* at home */
      int q = page_in(fr);
      struct vm_space *o = q >= 0 ? space_in(fr) : 0;
      if (vm.page_of[fr] == FRAME_TAKEN || vm.page_of[fr] == FRAME_PINNED ||
          (o && (PINS(o, (u32)q) || (FLAGS(o, (u32)q) & PG_BUSY)))) {
        unlock(); /* in use for a moment (a transfer, a page on its way) */
        if (++waits == 1000)
          mx_printf("VM: a core's own frame %u is held (%s): its page %u waits\n", fr,
                    vm.page_of[fr] == FRAME_PINNED ? "pinned memory"
                    : vm.page_of[fr] == FRAME_TAKEN ? "taken"
                                                     : "a pinned page",
                    pg - pg0);
        mx_sleep_us(1000);
        lock();
        continue;
      }
      if (q >= 0)
        vacate(fr, f0, f0 + n);
      int was = mx_di();
      vm.page_of[fr] = FRAME_TAKEN;
      vm.nfree--;
      if (FRAME_OF(s, pg)) { /* moved elsewhere: copied back */
        u32 from = FRAME_OF(s, pg) - 1u;
        unmap_s(s, pg);
        FLAGS(s, pg) |= PG_BUSY;
        mx_irq_restore(was);
        copy_frame(fr, (int)from);
        was = mx_di();
        FLAGS(s, pg) &= (u8)~PG_BUSY;
        vm.page_of[from] = 0;
        vm.nfree++;
        frame_freed(from);
        frame_give_s(s, pg, fr);
        mx_irq_restore(was);
      } else { /* in the swap file */
        mx_irq_restore(was);
        place_s(s, pg, fr, 0, 0);
      }
    }
    int was = mx_di();
    unmap_s(s, pg);
    if (PINS(s, pg))
      vm.st.pinned--;
    slot_give(SLOT_OF(s, pg));
    SLOT_OF(s, pg) = 0, FRAME_OF(s, pg) = 0, FLAGS(s, pg) = 0, PINS(s, pg) = 0;
    vm.page_of[fr] = FRAME_PINNED;
    vm.frame_space[fr] = 0;
    vm.pinned_frames++;
    home_set(fr, 0);
    mx_irq_restore(was);
  }
  int was = mx_di();
  s->core_n = 0;
  for (u32 li = pg0 / LEAF_PAGES; li <= (pg0 + n - 1) / LEAF_PAGES; li++)
    leaf_drop(s, li);
  mx_irq_restore(was);
  /* what came back by the CPU's copies is in the data cache: in memory for
     the DMA (the program's packets, VU microcode, textures in its core,
     which it does not write back again), and its code not in the
     instruction cache as the frames' old contents */
  mx_dcache_flush_all();
  mx_icache_invalidate_all();
  unlock();
}

/* The physical address of va in the live space's split core (a resident
   page: the pinned ones are), 0 when it is not there */
static u32 split_pa(u32 va) {
  u32 pg = va_page(va);
  if (pg == ~0u || !is_core_pg(pg) || !FRAME_OF(vs, pg) || (FLAGS(vs, pg) & PG_BUSY))
    return 0;
  return (u32)(uintptr_t)frame_ptr(FRAME_OF(vs, pg) - 1u) - MX_PHYS_WIN + (va & (PAGE - 1));
}

/* A free run of the region for npg pages, in whole pieces of 2 MiB: its
   first piece, marked as kind's, or -1. Interrupts off, or the lock held
   and no fault of another thread of the space meanwhile (va_page reads
   piece[] at EXL: a byte each). */
static int piece_take(struct vm_space *s, u32 npg, u32 kind) {
  u32 n = (npg + LEAF_PAGES - 1) / LEAF_PAGES, lim = s->nreg / LEAF_PAGES;
  for (u32 a = 0, run = 0; n && a < lim; a++) {
    run = s->piece[a] ? 0 : run + 1;
    if (run == n) {
      for (u32 k = a + 1 - n; k <= a; k++)
        s->piece[k] = (u8)kind;
      return (int)(a + 1 - n);
    }
  }
  return -1;
}

/* bytes of the region for a heap of pages: its address, or 0. It stays the
   space's (a heap is not given back). */
u32 mx__vm_va_take(u32 bytes) {
  if (!vm.active)
    return 0;
  int was = mx_di();
  int a = piece_take(vs, (bytes + PAGE - 1) / PAGE, PIECE_HEAP);
  mx_irq_restore(was);
  return a < 0 ? 0 : MX_VM_REGION_BASE + (u32)a * LEAF_PAGES * PAGE;
}

/* [p, p + bytes) all resident (no fault to touch or lock it) */
int mx__vm_resident(const void *p, u32 bytes) {
  if (!mx_is_vm(p))
    return 1;
  if (!in_vm(p, bytes))
    return 0;
  int was = mx_di();
  int r = 1;
  for (u32 pg = first_page(p), b = last_page(p, bytes); pg <= b && r; pg++)
    r = FRAME_OF(vs, pg) && !(FLAGS(vs, pg) & PG_BUSY);
  mx_irq_restore(was);
  return r;
}

/* the bytes of [p, p + bytes) in resident pages */
u32 mx__vm_resident_bytes(const void *p, u32 bytes) {
  if (!mx_is_vm(p))
    return bytes;
  if (!in_vm(p, bytes))
    return 0;
  int was = mx_di();
  u32 n = 0;
  for (u32 pg = first_page(p), b = last_page(p, bytes); pg <= b; pg++)
    n += FRAME_OF(vs, pg) ? PAGE : 0;
  mx_irq_restore(was);
  return n;
}

/* The pager thread: brings the ranges asked for in (mx__vm_prefetch), at
   the writer's priority (it sleeps in its I/O). */
#define NPREF 64
static struct {
  const void *p;
  u32 bytes;
} pref[NPREF];
static volatile u32 pref_in, pref_out;
static int psema = -1;
static u8 pstack[8192] MX_ALIGNED(16);

static void pager(void *arg) {
  (void)arg;
  for (;;) {
    mx_bios_wait_sema(psema);
    while (pref_out != pref_in) {
      const void *p = pref[pref_out % NPREF].p;
      u32 bytes = pref[pref_out % NPREF].bytes;
      pref_out++;
      if (!in_vm(p, bytes))
        continue;
      /* the lock a page at a time: a fault is under it for its whole read,
         so a program's fault that came during a request of many pages
         waited for all of them (Quake 3: 210-240 ms of lock waits in a
         20 s timedemo with 80 pages asked for, 2026-11-17). Now it waits
         for the page being read, at most */
      for (u32 pg = first_page(p), b = last_page(p, bytes); pg <= b; pg++) {
        lock();
        if (pg >= VM_PAGES && !is_core_pg(pg) && !piece_of(vs, pg)) { /* its file was unmapped meanwhile */
          unlock();
          break;
        }
        if (!FRAME_OF(vs, pg)) {
          flog.src = MX_VM_FAULT_PAGER;
          fault_in(pg, 0);
        }
        unlock();
      }

    }
  }
}

/* the pager at prio - 1; psema -2 when it did not start */
static void pager_make(int prio) {
  struct {
    s32 count, max_count, init_count, wait_threads;
    u32 attr, option;
  } sp = {0, NPREF, 0, 0, 0, 0};
  psema = mx_bios_create_sema(&sp);
  int id = psema < 0 ? -1 : mx_thread_start(pager, 0, pstack, sizeof pstack, prio - 1);
  if (id < 0) {
    mx_printf("maxsdk: the VM's pager thread did not start\n");
    psema = -2;
  } else {
    pager_tid = id;
    mx__thread_keep(id);
  }
}

void mx__vm_prefetch(const void *p, u32 bytes) {
  if (!vm.active || !mx_is_vm(p) || !in_vm(p, bytes) || mx__vm_resident(p, bytes))
    return;
  if (psema == -1)
    pager_make(mx_thread_prio(mx_thread_self()));
  if (psema < 0 || pref_in - pref_out >= NPREF)
    return; /* asked again later */
  pref[pref_in % NPREF].p = p;
  pref[pref_in % NPREF].bytes = bytes;
  pref_in++;
  mx_bios_signal_sema(psema);
}

/* The whole pages in [p, p + bytes) of a heap of pages are free (mem.c):
   their contents go (no swap write; zero when touched again). The lock is
   taken; pinned pages stay. */
void mx__vm_discard(const void *p, u32 bytes) {
  u32 a = ((u32)(uintptr_t)p + PAGE - 1) & ~(PAGE - 1), e = ((u32)(uintptr_t)p + bytes) & ~(PAGE - 1);
  if (!vm.active || e <= a || !in_vm((const void *)(uintptr_t)a, e - a))
    return;
  lock();
  for (u32 pg = va_page(a), b = va_page(e - 1); pg <= b; pg++) {
    if (LEAF(vs, pg) == &zero_leaf || PINS(vs, pg) || (FLAGS(vs, pg) & PG_BUSY))
      continue;
    int was = mx_di();
    unmap(pg);
    if (FRAME_OF(vs, pg)) {
      vm.page_of[FRAME_OF(vs, pg) - 1u] = 0;
      vm.nfree++;
      frame_freed(FRAME_OF(vs, pg) - 1u);
      FRAME_OF(vs, pg) = 0;
    }
    FLAGS(vs, pg) = 0;
    mx_irq_restore(was);
  }
  unlock();
}

/* [p, p + bytes)'s resident pages the oldest: eviction takes them first
   (a refill stamps a page again when it is used) */
void mx__vm_cold(const void *p, u32 bytes) {
  if (!vm.active || !in_vm(p, bytes))
    return;
  int was = mx_di();
  for (u32 pg = first_page(p), b = last_page(p, bytes); pg <= b; pg++)
    if (FRAME_OF(vs, pg))
      STAMP(vs, pg) = F.refills - 0x40000000u;
  mx_irq_restore(was);
}

/* ---- mapped files ------------------------------------------------------------------ */

const void *mx_vm_map_file(const char *path, u32 *size) {
  if (!vm.active)
    return 0;
  int fd = mx_fio_open(path, MX_FIO_RDONLY);
  if (fd < 0)
    return 0;
  int n = mx_fio_lseek(fd, 0, MX_FIO_SEEK_END);
  u32 npg = n > 0 ? ((u32)n + PAGE - 1) / PAGE : 0;
  const void *p = 0;
  lock();
  /* its entry first (the seg its pieces name), then a run of the region */
  int i = npg ? file_pages(fd, 0, 0, 0) : -1;
  if (i >= 0) {
    int was = mx_di();
    int a = piece_take(vs, npg, (u32)i + 1);
    if (a >= 0) {
      vs->seg[i].pg = VM_PAGES + (u32)a * LEAF_PAGES;
      vs->seg[i].npg = npg;
      vs->seg[i].filesz = (u32)n;
      p = (const void *)(uintptr_t)page_va(vs->seg[i].pg);
    } else
      vs->seg[i].fd = -1;
    mx_irq_restore(was);
  }
  unlock();
  if (!p) {
    mx_printf("mx_vm_map_file: %s: %s\n", path,
              n <= 0 ? "empty, or no size"
              : i < 0 ? "60 files mapped already"
                      : "no room in the region (512 MiB, in pieces of 2 MiB)");
    mx_fio_close(fd);
    return 0;
  }
  if (size)
    *size = (u32)n;
  return p;
}

const void *mx__vm_map_file_flags(const char *path, u32 *size, u32 flags) {
  if (!(flags & MX_VM_MAP_RESIDENT))
    return mx_vm_map_file(path, size);
  if (!vm.active)
    return 0;
  int fd = mx_fio_open(path, MX_FIO_RDONLY);
  if (fd < 0)
    return 0;
  int n = mx_fio_lseek(fd, 0, MX_FIO_SEEK_END), slot = -1;
  for (int i = 0; i < NRES && slot < 0; i++)
    if (!res[i].p)
      slot = i;
  u8 *p = n > 0 && slot >= 0 && mx_fio_lseek(fd, 0, MX_FIO_SEEK_SET) == 0 ? mx__vm_frames_take((u32)n) : 0;
  /* in pieces: a read is one transfer of the file server's */
  for (u32 at = 0; p && at < (u32)n;) {
    u32 k = (u32)n - at < (256u << 10) ? (u32)n - at : 256u << 10;
    if (mx_fio_read(fd, p + at, k) != (int)k) {
      mx__vm_frames_give(p, (u32)n);
      p = 0;
    }
    at += k;
  }
  mx_fio_close(fd);
  if (!p) {
    mx_printf("mx_vm_map_file: %s resident: %s\n", path,
              n <= 0 ? "empty, or no size" : slot < 0 ? "8 files already" : "no run of frames, or not read");
    return 0;
  }
  res[slot].p = p, res[slot].bytes = (u32)n, res[slot].space = vs->id;
  if (size)
    *size = (u32)n;
  return p;
}

void mx_vm_unmap_file(const void *p) {
  for (int i = 0; i < NRES; i++)
    if (res[i].p && res[i].p == p && res[i].space == vs->id) {
      mx__vm_frames_give(res[i].p, res[i].bytes);
      res[i].p = 0;
      return;
    }
  u32 pg = first_page(p);
  if (pg == ~0u || !is_mapped(pg))
    return;
  lock();
  u32 i = 0;
  while (i < vs->nseg && !(vs->seg[i].fd >= 0 && vs->seg[i].pg == pg))
    i++;
  if (i == vs->nseg) {
    unlock();
    return;
  }
  u32 npg = vs->seg[i].npg;
  int fd = vs->seg[i].fd;
  for (u32 q = pg; q < pg + npg; q++)
    if (PINS(vs, q))
      vm_fatal("mx_vm_unmap_file: a page is pinned", q);
  /* its pieces first: no fault brings a page of it in from now (mx__vm_slow) */
  u32 k0 = (pg - VM_PAGES) / LEAF_PAGES, nk = 0;
  int was0 = mx_di();
  while (k0 + nk < NPIECE && vs->piece[k0 + nk] == i + 1)
    vs->piece[k0 + nk++] = 0;
  mx_irq_restore(was0);
  /* its pages on their way in without the lock: in first */
  while (in_transit(vs, pg, pg + npg))
    busy_wait();
  for (u32 q = pg; q < pg + npg; q++) {
    if (LEAF(vs, q) == &zero_leaf)
      continue;
    int was = mx_di();
    unmap(q);
    if (FRAME_OF(vs, q)) {
      vm.page_of[FRAME_OF(vs, q) - 1u] = 0;
      frame_freed(FRAME_OF(vs, q) - 1u);
      FRAME_OF(vs, q) = 0;
      vm.nfree++;
    }
    FLAGS(vs, q) = 0;
    mx_irq_restore(was);
  }
  /* its leaves go, its entry is free */
  int was = mx_di();
  vs->seg[i].fd = -1;
  vs->seg[i].npg = 0;
  for (u32 k = k0; k < k0 + nk; k++)
    leaf_drop(vs, VM_PAGES / LEAF_PAGES + k);
  mx_irq_restore(was);
  unlock();
  mx_fio_close(fd);
}

void (*mx__core_fault_hook)(const void *p, const char *what);

void mx__core_fault(const void *p, const char *what) {
  if (mx__core_fault_hook) {
    mx__core_fault_hook(p, what);
    return;
  }
  mx_printf("\nVM: %s at %p is VM: what an interrupt handler runs or reads must be core "
            "(MX_IRQ_FN, MX_IRQ_DATA, pinned memory; <mx/cpu.h>, <mx/mem.h>)\n",
            what, p);
  MX_TEST_END(255);
  /* in a kernel: the program's end, not the kernel's mx_exit (that hung the
     PS2) */
  if (mx__crash_end)
    mx__crash_end(255);
  mx_exit(255);
}

/* ---- set up ---------------------------------------------------------------------- */

void mx__vm_report(void) {
  struct mx_vm_stats s;
  mx_vm_stats(&s);
  /* two lines: long ones were lost on the PS2 (ps2link) */
  mx_printf("maxsdk: VM %u frames, %u faults: %u swap ins (%u ms), %u outs (%u ms), %u by the "
            "writer, %u drops, %u from files (%u ms), %u zero fills\n",
            s.frames, s.faults, s.swap_ins, s.us_swap_in / 1000, s.swap_outs + s.writer_outs,
            s.us_swap_out / 1000, s.writer_outs, s.drops, s.file_ins, s.us_file_in / 1000,
            s.zero_fills);
  mx_printf("maxsdk: VM lock waits %u ms, %u ms behind the writer's writes (it gave way %u times); %u file "
            "server calls; %u TLB refills (%u of code; about %u ms; %u entries); %u frames pinned\n",
            s.us_lock / 1000, us_behind / 1000, writer_yields, s.io_calls, s.refills, s.refills_i,
            s.refills / (MX_EE_HZ / 1000 / MX_VM_REFILL_CYCLES), s.tlb_entries, s.pinned_frames);
  if (mx__vm_dbg_zero)
    mx_printf("maxsdk: VM: the tables' zero leaf was written %u times, put right\n", mx__vm_dbg_zero);
  if (mx__vm_dbg_stale[0]) {
    const u32 *d = mx__vm_dbg_stale;
    mx_printf("maxsdk: VM: %u pages with an entry not their own, put right; the first:", d[0]);
    for (u32 i = 0; i < d[0] && i < 4; i++)
      mx_printf(" [kind %u page %u entry %u held %u space %u at %u]", d[1 + i * 6], d[2 + i * 6], d[3 + i * 6],
                d[4 + i * 6], d[5 + i * 6], d[6 + i * 6]);
    mx_printf("\n");
  }
  if (vm.tr.cap)
    mx_printf("maxsdk: VM trace %u events (%u lost), every %u ms\n", vm.tr.n, vm.tr.lost,
              vm.tr.every_ms);
}

void mx_vm_stats(struct mx_vm_stats *s) {
  *s = vm.st;
  s->refills = F.refills;
  s->refills_i = F.refills_i;
  s->pages = vs->npages;
  s->frames = vm.nframes;
  s->free_frames = vm.nfree;
  s->pinned_frames = vm.pinned_frames;
  s->tlb_entries = mx__vm_tlb_entries();
  s->dirty_tracking = (u32)vm.dbit;
}

/* For a kernel's count of who holds main memory (mx OS plan step 6): a
   space's number, and the frames that are its: pinned ones (taken while it
   was the space in use: its heaps, files mapped resident), but those in
   one of the nskip physical ranges skip[] (lo, hi: the cores, counted
   apart), and those that hold a page of its. */
u32 mx__vm_space_id(const struct vm_space *s) { return s ? s->id : 0; }
/* pages moved out of the way of a run of frames since the VM was made
   (mx OS plan step 6, part 3: what taking single frames from the bottom
   saves), for the kernel's log */
u32 mx__vm_moves(void) { return vm.moves; }

void mx__vm_frames_of(u32 space, const u32 *skip, u32 nskip, u32 *pinned, u32 *paged) {
  u32 np = 0, ng = 0;
  int was = mx_di();
  for (u32 f = 0; vm.active && f < vm.nframes; f++) {
    u32 phys = (u32)(uintptr_t)frame_ptr(f) - MX_PHYS_WIN;
    if (vm.page_of[f] == FRAME_PINNED) {
      int core = 0;
      for (u32 k = 0; k < nskip; k++)
        core |= phys >= skip[2 * k] && phys < skip[2 * k + 1];
      np += !core && vm.frame_space[f] == space;
    } else if (page_in(f) >= 0)
      ng += space_in(f)->id == space;
  }
  mx_irq_restore(was);
  *pinned = np, *paged = ng;
}

/* Pinned frames of another owner than the space that took them: a
   kernel's, for the core of a program it starts in another program's call
   (mx_proc_spawn). With the caller's space as their owner they went back
   to the pool when that space ended (mx__vm_space_free), while the program
   started still ran in them. Space 0 is the first one, which stays. */
void mx__vm_frames_owner(void *p, u32 bytes, u32 space) {
  u32 n = (bytes + PAGE - 1) / PAGE, f0 = (u32)((u8 *)p - vm.frames) / PAGE;
  int was = mx_di();
  for (u32 i = 0; i < n && f0 + i < vm.nframes; i++)
    if (vm.page_of[f0 + i] == FRAME_PINNED)
      vm.frame_space[f0 + i] = (u8)space;
  mx_irq_restore(was);
}

/* <mx/vm.h>'s mx_vm_refill_hist: where the caller's TLB refills fall. The
   first call starts the count (a table of a word a page, in pinned frames
   of the caller's space: gone with it); each later call gives the pages
   that had refills since the one before, their address and count, and
   starts them at 0 again. With more than max such pages the rest stay
   counted for the next call. */
int mx__vm_refill_hist(struct mx_vm_hot *out, int max) {
  if (!vm.active || vm.bpp != 1)
    return -1;
  if (!vs->hist) {
    /* a block of counts for each leaf there is; a later leaf gets its own
       (leaf_need) */
    lock();
    vs->hist = 1;
    for (u32 li = 0; li < NDIR; li++)
      if (vs->dir[li] != &zero_leaf && !vs->dir[li]->hist) {
        u32 *h = blk_take();
        if (!h)
          break;
        vs->dir[li]->hist = h;
      }
    unlock();
    return 0;
  }
  int n = 0;
  FOR_PAGES(vs, pg) {
    u32 *h = LEAF(vs, pg)->hist;
    if (!h || n >= max)
      continue;
    int was = mx_di();
    u32 c = h[pg % LEAF_PAGES];
    h[pg % LEAF_PAGES] = 0;
    mx_irq_restore(was);
    if (c)
      out[n].va = page_va(pg), out[n].count = c, n++;
  }
  return n;
}

/* Tests: are the tables and the TLB consistent? 0, or the first problem
   found: 1 << 28 | frame (page_of and frame_of disagree), 2 << 28 (the free
   count), 3 << 28 | page (a mapped page's EntryLo is not its frame), 4 << 28
   | entry (page_slot and slot_page disagree), 5 << 28 | entry (the entry
   in the TLB is not the page's), 6 << 28 | i << 8 | j (TLB entries i and j
   match one address: on MIPS, undefined). Call with the VM lock free, from
   one thread. */
u32 mx__vm_check(void) {
  u32 r = 0;
  int was = mx_di();
  u32 nfree = 0;
  for (u32 f = 0; f < vm.nframes && !r; f++) {
    u32 q = vm.page_of[f];
    if (!q)
      nfree++;
    else if (q < FRAME_PINNED && FRAME_OF(space_in(f), q - 1) != f + 1)
      r = 1u << 28 | f;
  }
  if (!r && nfree != vm.nfree)
    r = 2u << 28;
  FOR_PAGES(vs, pg) {
    u32 f = FRAME_OF(vs, pg);
    if (r)
      break;
    if (f && (vm.page_of[f - 1] != pg + 1 || space_in(f - 1) != vs))
      r = 1u << 28 | (f - 1);
    else if ((LO(vs, pg) & LO_V) &&
             (!f || LO(vs, pg) >> 6 != mx_paddr_of(frame_ptr(f - 1)).v >> 12))
      r = 3u << 28 | pg;
  }
  /* 7 << 28: something was written through a directory entry without a leaf */
  zero_check();
  if (!r && mx__vm_dbg_zero)
    r = 7u << 28 | mx__vm_dbg_zero;
  for (u32 s = 0; s < TLB_N && !r; s++) {
    u32 q = F.slot_page[s];
    if (q) {
      u32 pg = (q - 1) / vm.bpp, b = (q - 1) % vm.bpp;
      if (PSLOT(vs, q - 1) != s)
        r = 4u << 28 | s;
      else {
        u32 pm, hi, lo0, lo1;
        tlb_read(s, &pm, &hi, &lo0, &lo1);
        if (vm.bpp > 1 ? pm != PM4K || (hi & ~0x1FFFu) != page_va(pg) + b * BLK ||
                             (lo0 & ~LO_D) != ((LO(vs, pg) & ~LO_D) + (b * BLK >> 12 << 6)) ||
                             (lo0 & LO_D & ~LO(vs, pg))
                       : pm != PM16K || (hi & ~0x1FFFu) != page_va(pg) || lo0 != LO(vs, pg))
          r = 5u << 28 | s;
      }
    }
  }
  /* any two entries (V or not) whose ranges overlap */
  static u32 lo_va[TLB_N], hi_va[TLB_N];
  for (u32 i = 0; i < TLB_N && !r; i++) {
    u32 pm, hi, lo0, lo1;
    tlb_read(i, &pm, &hi, &lo0, &lo1);
    u32 pair = (pm | 0x1FFFu) + 1;
    lo_va[i] = hi & ~(pair - 1);
    hi_va[i] = lo_va[i] + pair - 1;
    for (u32 j = 0; j < i && !r; j++)
      if (lo_va[i] <= hi_va[j] && lo_va[j] <= hi_va[i])
        r = 6u << 28 | i << 8 | j;
  }
  mx_irq_restore(was);
  return r;
}

static void *table(u32 bytes) {
  void *p = mx__phys_alloc(bytes, 16);
  if (p)
    __builtin_memset(p, 0, bytes);
  return p;
}

/* mx_vm_init failed: what it took goes back (the tables, the swap file,
   the semaphores, the frames), so that the program has the memory as
   without VM and mx_vm_init may be tried again. The VM_RESUME syscall
   stays set: it is only reached from VM's own faults. */
/* The tables (space0's, page_of, frame_space) through MX_PHYS_WIN once
   tlb_init has written it: every process's threads read them, under any
   ASID (the program's core heap is mapped under its own only; mx OS plan
   3a), and the kernel between programs. Back to the heap's addresses to free
   them. */
static int tables_win;
static void *to_win(void *p) {
  return p ? (void *)(uintptr_t)(MX_PHYS_WIN + mx_paddr_of(p).v) : p;
}
static void *from_win(void *p) {
  if (!tables_win || !p)
    return p;
  return (void *)(uintptr_t)((u32)(uintptr_t)p - MX_PHYS_WIN - mx__core_off);
}
static void tables_to_win(void) {
  slab[0].mem = to_win(slab[0].mem);
  vm.page_of = to_win(vm.page_of), vm.frame_space = to_win(vm.frame_space);
  tables_win = 1;
}

static void undo_init(void) {
  mx__phys_free(from_win(slab[0].mem));
  __builtin_memset(slab, 0, sizeof slab);
  space_clear(&space0);
  mx__phys_free(from_win(vm.page_of)), vm.page_of = 0;
  mx__phys_free(from_win(vm.frame_space)), vm.frame_space = 0;
  tables_win = 0;
  mx__phys_free(vm.tr.buf), vm.tr.buf = 0;
  if (vm.lock >= 0)
    mx_bios_delete_sema(vm.lock);
  if (vm.swapsema >= 0)
    mx_bios_delete_sema(vm.swapsema);
  if (bsema >= 0)
    mx_bios_delete_sema(bsema);
  vm.lock = vm.swapsema = bsema = -1;
  if (vm.fd >= 0) {
    xs_close(vm.fd);
    mx_fio_close(vm.fd);
  }
  vm.fd = -1;
  mx__heap_untake();
}

/* The kernel, for a program whose core is at a run of its own: the frames
   are this physical memory, not the heap's top (step 2b). */
static u32 frames_lo, frames_hi;
void mx__vm_frames(u32 phys_lo, u32 phys_hi) {
  frames_lo = (phys_lo + PAGE - 1) & ~(PAGE - 1);
  frames_hi = phys_hi & ~(PAGE - 1);
}

int mx_vm_init(const struct mx_vm_config *cfg) {
  if (vm.active)
    return -1;
  vm.lock = vm.swapsema = -1;
  __builtin_memset(slot_bits, 0, sizeof slot_bits);
  vm.nslots = 0;
  u32 size = cfg->size ? cfg->size : 128u << 20;
  if (size > MX_VM_LIMIT - MX_VM_BASE)
    size = MX_VM_LIMIT - MX_VM_BASE;
  u32 np = size / PAGE;
  if (!np)
    return -1;
  vm.fd = -1;
  if (cfg->swap[0]) {
    /* not emptied: a swap file made ahead keeps its clusters, so paging on
       FAT and exFAT changes no file system data, and a power cut none */
    extern const char *mx__loader_swap;
    const char *swap = mx__loader_swap ? mx__loader_swap : cfg->swap;
    vm.fd = mx_fio_open(swap, 3 /* RDWR */ | MX_FIO_CREAT);
    if (vm.fd < 0) {
      mx_printf("mx_vm_init: cannot open the swap file %s (%d)\n", swap, vm.fd);
      return -1;
    }
  }
  vm.bpp = cfg->trace ? BPP : 1;
  /* the region: all of it; with a trace what slot_page can name (a block +
     1 in 16 bits), in whole pieces */
  u32 nreg = REG_PAGES;
  if (vm.bpp > 1)
    nreg = (0xFFFEu / BPP - VM_PAGES) / LEAF_PAGES * LEAF_PAGES;
  /* the kernel's (mx__vm_boot): its space one page and nothing of the region */
  if (boot0)
    np = 1, nreg = 0;
  __builtin_memset(&zero_leaf, 0, sizeof zero_leaf);
  __builtin_memset(zero_blk, 0, sizeof zero_blk);
  zero_leaf.bslot = zero_blk, zero_leaf.seen = zero_blk + 256;
  space_clear(&space0);
  /* the first blocks for the leaves (64 MiB of addresses touched, less
     with a trace or refill counts): the rest comes from frames */
  __builtin_memset(slab, 0, sizeof slab);
  slab[0].mem = table(PAGE);
  if (cfg->trace) {
    vm.tr.buf = mx__phys_alloc(cfg->trace, 16);
    if (!vm.tr.buf) {
      mx_printf("mx_vm_init: no core memory for the trace (%u bytes)\n", cfg->trace);
      undo_init();
      return -1;
    }
  }
  /* everything above the break is frames but what the VM's last tables
     and the physical allocator's little use after it need; or, the core at
     a run of its own (the kernel, mx__vm_frames), the physical memory the
     kernel gives */
  u32 keep = 64u << 10;
  u32 bytes;
  u8 *mem;
  if (frames_hi > frames_lo) {
    mem = (u8 *)(uintptr_t)(MX_PHYS_WIN + frames_lo);
    bytes = frames_hi - frames_lo;
  } else
    mem = mx__heap_take(keep, PAGE, &bytes);
  if (cfg->frames && cfg->frames < bytes)
    bytes = cfg->frames & ~(PAGE - 1);
  u32 nf = bytes / PAGE;
  if (nf > 0xFFFE)
    nf = 0xFFFE;
  vm.page_of = table(nf * 2);
  vm.frame_space = table(nf);
  if (!slab[0].mem || !vm.page_of || !vm.frame_space || nf < 4) {
    undo_init();
    mx_printf("mx_vm_init: not enough memory (%u frames)\n", nf);
    return -1;
  }
  if (vm.fd < 0 && np > nf)
    np = nf;
  vs->npages = np;
  vs->nreg = nreg;
  vm.pinned_frames = 0;
  /* the frames through MX_PHYS_WIN: the BIOS's mapping of them goes */
  u32 flo = mx_paddr_of(mem).v, fhi = flo + nf * PAGE;
  vm.frames = (u8 *)(uintptr_t)(MX_PHYS_WIN + flo);
  vm.nframes = vm.nfree = nf;
  struct {
    s32 count, max_count, init_count, wait_threads;
    u32 attr, option;
  } sp = {0, 1, 1, 0, 0, 0};
  vm.lock = mx_bios_create_sema(&sp);
  vm.swapsema = mx_bios_create_sema(&sp);
  {
    struct {
      s32 count, max_count, init_count, wait_threads;
      u32 attr, option;
    } bp = {0, 64, 0, 0, 0, 0};
    bsema = mx_bios_create_sema(&bp);
  }
  vm.wsema = -1;

  mx_dcache_flush_all(); /* no dirty line of the frames under the BIOS's mapping */
  int was = mx_di();
  tlb_init(flo, fhi);
  tlb_flo = flo, tlb_fhi = fhi;
  tables_to_win();
  mx_irq_restore(was);
  mx__set_syscall(VM_RESUME_SYSCALL, (void *)mx__vm_resume_k);
  for (int c = 1; c <= 3; c++)
    bios_handler[c] = mx__set_handler(c, mx__vm_vector);
  mx_dcache_flush_all();
  vm.dbit = 1;
  vm.active = 1;

  /* Does a load fault (PCSX2's recompiler does not raise TLB misses), and a
     store to a clean page (PCSX2 ignores D)? Page 0, then free again. */
  volatile u32 *t = (volatile u32 *)mx_vm_base();
  u32 v = t[0];
  t[1] = v + 1;
  int faults = vm.st.zero_fills == 1 && t[1] == 1;
  vm.dbit = vm.modified_seen != 0;
  was = mx_di();
  if (LEAF(vs, 0) != &zero_leaf) {
    if (FRAME_OF(vs, 0)) {
      vm.page_of[FRAME_OF(vs, 0) - 1u] = 0; /* free again */
      frame_freed(FRAME_OF(vs, 0) - 1u);
      FRAME_OF(vs, 0) = 0;
      vm.nfree++;
    }
    FLAGS(vs, 0) = 0;
    unmap(0);
    leaf_drop(vs, 0);
  }
  vm.st.zero_fills = vm.st.faults = 0;
  F.refills = F.refills_i = 0;
  mx_irq_restore(was);
  if (!faults) {
    mx__vm_shutdown();
    mx_exception_init();
    undo_init();
    mx_printf("mx_vm_init: TLB misses are not raised (PCSX2: run with the EE interpreter)\n");
    return -1;
  }
  /* the fast refill (tlb.S): without a trace (a page, one entry) */
  was = mx_di();
  F.dir = vs->dir;
  F.npages = vm.bpp == 1 ? vs->npages : 0;
  F.nreg = vm.bpp == 1 ? vs->nreg : 0;
  mx_irq_restore(was);
  if (cfg->trace) {
    was = mx_di();
    vm.tr.every_ms = cfg->trace_ms ? cfg->trace_ms : 100;
    vm.tr.epoch = 1;
    vm.tr.t_last = mx_count();
    vm.tr.cap = cfg->trace / 4;
    mx_irq_restore(was);
  }
  mx__irq_vbon_hook(vblank);
  /* the VM's threads (the writer, the pager) run above the program's: it
     goes to priority 2 if it was above that (0 when started by PCSX2) */
  if (mx_thread_prio(mx_thread_self()) < 2)
    mx_thread_set_prio(mx_thread_self(), 2);
  if (cfg->clean_frames && vm.fd >= 0)
    writer_start(cfg->clean_frames);
  return 0;
}

/* The kernel at a program's end: the VM's vblank function off (its state is
   set back as linked then, docs/mx-os-plan.md step 2a). */
void mx__vm_unhook(void) { mx__irq_vbon_unhook(vblank); }

/* ---- the kernel's VM (mx OS plan 4e) ----------------------------------------

   The kernel makes the VM at its boot: the frames are the physical memory
   [phys_lo, phys_hi), the tables come from the physical allocator (the
   kernel gives it a range of its own first), and space0 is the kernel's.
   Every program gets a space of its own (mx__vm_space_new) and its core as
   pinned frames. The writer and the pager are made here, threads of the
   kernel at priority prio (above every program's). 0, or -1 (no VM: PCSX2's
   recompiler, no memory). */
int mx__vm_boot(u32 phys_lo, u32 phys_hi, int prio) {
  struct mx_vm_config c;
  __builtin_memset(&c, 0, sizeof c);
  c.size = PAGE;
  boot0 = 1;
  mx__vm_frames(phys_lo, phys_hi);
  if (mx_vm_init(&c) < 0) {
    boot0 = 0;
    return -1;
  }
  wfor = 0;
  writer_make(0, prio + 1);
  pager_make(prio + 1);
  return 0;
}

/* the VM has a swap file */
int mx__vm_has_swap(void) { return vm.active && vm.fd >= 0; }

/* The swap file's device went (the kernel saw it go, mx OS plan 4e): the
   file is not there any more. A resident page whose copy was in it is the
   only copy now (dirty: it goes to the next swap file); one that was only
   in it is lost, and a program that touches it ends with that message
   (PG_LOST). The VM has no swap file from now. */
void mx__vm_swap_gone(void) {
  if (!vm.active || vm.fd < 0)
    return;
  lock();
  int was = mx_di();
  for (u32 k = 0; k < MAX_SPACES; k++) {
    struct vm_space *s = spaces[k];
    if (!s)
      continue;
    FOR_PAGES(s, pg) {
      if (FLAGS(s, pg) & PG_SWAP)
        FLAGS(s, pg) = (u8)((FLAGS(s, pg) & ~PG_SWAP) | (FRAME_OF(s, pg) ? PG_DIRTY : PG_LOST));
      SLOT_OF(s, pg) = 0;
    }
  }
  __builtin_memset(slot_bits, 0, sizeof slot_bits);
  vm.fd = -1;
  swap_owner = 0;
  mx_irq_restore(was);
  unlock();
}

/* Every page the swap file holds back in a frame, so that the file can be
   detached (a host's run's own swap file, which goes with its run: the
   pages of the processes that stay, which went out during the run): each
   resident and dirty from now on (its copy in the file goes), its slot
   given back. 0, or -1 when the frames ran out (the rest stays in the
   file). */
int mx__vm_swap_drain(void) {
  if (!vm.active || vm.fd < 0)
    return 0;
  int r = 0;
  lock();
  /* the pages read without the lock in first: from here on under it */
  for (int again = 1; again;) {
    again = 0;
    for (u32 i = 0; i < NTRANSIT; i++)
      again |= transit[i].s != 0;
    if (again)
      busy_wait();
  }
  for (u32 k = 0; k < MAX_SPACES && !r; k++) {
    struct vm_space *s = spaces[k];
    if (!s)
      continue;
    FOR_PAGES(s, pg) {
      if (r || !(FLAGS(s, pg) & PG_SWAP))
        continue;
      if (!FRAME_OF(s, pg)) {
        int f = frame_take();
        if (f < 0) {
          r = -1;
          continue;
        }
        int was = mx_di();
        FLAGS(s, pg) |= PG_BUSY;
        mx_irq_restore(was);
        swap_io_s(s, pg, (u32)f, 0);
        code_sync();
        vm.st.swap_ins++;
        was = mx_di();
        FLAGS(s, pg) &= (u8)~PG_BUSY;
        frame_give_s(s, pg, (u32)f);
        mx_irq_restore(was);
      }
      int was = mx_di();
      slot_give(SLOT_OF(s, pg));
      SLOT_OF(s, pg) = 0;
      FLAGS(s, pg) = (u8)((FLAGS(s, pg) & ~PG_SWAP) | PG_DIRTY);
      mx_irq_restore(was);
    }
  }
  unlock();
  return r;
}

/* The swap file holds pages (its slots taken) */
int mx__vm_swap_used(void) {
  for (u32 i = 0; i < MAX_SLOTS / 32; i++)
    if (slot_bits[i])
      return 1;
  return 0;
}

/* The swap file closed while it holds no page (another place chosen): 0,
   or -1 when it holds pages */
int mx__vm_swap_detach(void) {
  if (!vm.active || vm.fd < 0)
    return 0;
  lock();
  int fd = -1;
  if (!mx__vm_swap_used())
    fd = vm.fd, vm.fd = -1, swap_owner = 0;
  unlock();
  if (fd < 0)
    return -1;
  xs_close(fd);
  mx_fio_close(fd);
  return 0;
}
