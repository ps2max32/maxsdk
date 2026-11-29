#ifndef MX_PERF_H
#define MX_PERF_H
/* A sampling profiler on the EE's performance counters (kernel version 54;
   EE Core User's Manual, chapter 7). PCR0 and PCR1 each count an event;
   when one passes its period (it overflows: bit 31) the kernel's level 2
   handler writes a sample, the interrupted instruction (ErrorEPC) and $ra,
   and loads the counter again. The level 2 exception is not maskable: code
   with interrupts off and the level 1 handlers (the TLB refills) are
   sampled too; only other level 2 code is not.

   A run on the PS2 or PCSX2 with the runner's PERF= (host:mxperf.txt, read
   by the kernel when it starts a program from host:):
     PERF="e0=6 p0=2000 e1=1 p1=50000 buf=1m flags=u,ra" run.sh prog.elf
   the program is sampled from its first instruction to its end (a crash
   too), and the kernel writes host:<prog>.perf (struct mx_perf_header,
   then nprocs struct mx_perf_proc, then nrecords struct mx_perf_sample;
   little-endian). libs/maxsdk/tools/mxperf.py reads it (report, annotate,
   profgen for clang's -fprofile-sample-use).

   Skid: the manual says the instruction being executed is cancelled and
   ErrorEPC is "the instruction causing the counter overflow" (the branch,
   with bd, when it is in a delay slot): exact. Not measured on hardware: of
   a dual-issued pair the event may be given to the other one, and an
   instruction cache miss is counted at the fetch, so its sample may fall
   on an instruction later in the same line. */

#include <mx/types.h>

/* the events (PCCR.EVENT0 / EVENT1): each counter has its own list */
enum {
  /* PCR0 */
  MX_PERF0_CYCLES = 1,
  MX_PERF0_SINGLE_ISSUE = 2,
  MX_PERF0_BRANCH = 3,
  MX_PERF0_BTAC_MISS = 4,
  MX_PERF0_ITLB_MISS = 5,
  MX_PERF0_ICACHE_MISS = 6,
  MX_PERF0_DTLB_ACCESS = 7,
  MX_PERF0_NONBLOCKING_LOAD = 8,
  MX_PERF0_INSN_DONE = 12,
  MX_PERF0_LOAD_DONE = 15,
  MX_PERF0_NONE = 16,
  /* PCR1 */
  MX_PERF1_CYCLES = 1,
  MX_PERF1_DUAL_ISSUE = 2,
  MX_PERF1_BRANCH_MISS = 3,
  MX_PERF1_TLB_MISS = 4,
  MX_PERF1_DTLB_MISS = 5,
  MX_PERF1_DCACHE_MISS = 6,
  MX_PERF1_INSN_DONE = 12,
  MX_PERF1_STORE_DONE = 15,
  MX_PERF1_NONE = 16,
};

/* flags (struct mx_perf_conf, the header) */
#define MX_PERF_USER 1u     /* count in user mode (the program's code) */
#define MX_PERF_KERNEL 2u   /* in kernel mode (the kernel's calls) */
#define MX_PERF_EXL 4u      /* in the level 1 handlers (TLB refills, interrupts) */
#define MX_PERF_ALL 8u      /* keep the samples of other processes too */
#define MX_PERF_JITTER 16u  /* each period +- 1/16 (a LFSR), not in step with loops */
#define MX_PERF_RA 32u      /* $ra in each sample (approximate: right in leaves and prologues) */
#define MX_PERF_DEFAULT (MX_PERF_USER | MX_PERF_JITTER | MX_PERF_RA)

struct mx_perf_conf {
  u32 event0, period0; /* PCR0; event MX_PERF0_NONE: not used */
  u32 event1, period1; /* PCR1 */
  u32 flags;
  u32 buf_bytes; /* the samples' ring, 16 bytes each; 0: 1 MiB */
};

/* The file (host:<prog>.perf). */
#define MX_PERF_MAGIC "MXPERF1"
struct mx_perf_header {          /* 128 bytes */
  char magic[8];                 /*   0 "MXPERF1\0" */
  u32 version;                   /*   8 1 */
  u32 header_size;               /*  12 128 */
  u32 record_size;               /*  16 16 */
  u32 proc_size;                 /*  20 96 */
  u32 event0, period0;           /*  24 */
  u32 event1, period1;           /*  32 */
  u32 flags;                     /*  40 MX_PERF_* */
  u32 nrecords;                  /*  44 */
  u32 dropped0, dropped1;        /*  48 the ring full, by counter */
  u32 other;                     /*  56 samples of other processes, not kept (without MX_PERF_ALL) */
  u32 cpu_hz;                    /*  60 294912000 */
  u32 kernel_version;            /*  64 */
  u32 nprocs;                    /*  68 */
  u64 count_start, count_stop;   /*  72, 80 the cycle counter (Count), 64 bits */
  u8 kernel_build_id[20];        /*  88 0: none */
  u32 jitter_mask;               /* 108 a period is period + (LFSR & mask) - mask / 2 */
  u32 buf_bytes;                 /* 112 */
  u32 reserved[3];               /* 116 */
};
struct mx_perf_proc {            /* 96 bytes */
  u8 asid, pid;
  u16 flags;                     /* bit 0: the process profiled */
  u32 core_lo, core_hi, fast_lo; /* its core's addresses: interrupt part core_lo..fast_lo, fast part fast_lo..core_hi */
  u8 build_id[20];               /* its ELF's .note.gnu.build-id, 0: none */
  char path[60];                 /* the path it was started from, cut at its start, with its 0 */
};
struct mx_perf_sample {          /* 16 bytes */
  u32 pc;                        /* ErrorEPC: with bd the branch, the sample is its delay slot's */
  u32 ra;                        /* $ra, 0 without MX_PERF_RA */
  u32 info;                      /* MX_PERF_INFO_* */
  u32 t;                         /* Count's low 32 bits */
};
#define MX_PERF_INFO_ASID(i) ((i) & 0xFFu)
#define MX_PERF_INFO_COUNTER (1u << 8) /* PCR1's, else PCR0's */
#define MX_PERF_INFO_USER (1u << 9)    /* in user mode */
#define MX_PERF_INFO_EXL (1u << 10)    /* in a level 1 handler */
#define MX_PERF_INFO_BD (1u << 11)     /* pc is a branch: its delay slot's sample */
#define MX_PERF_INFO_KERNEL (1u << 12) /* pc in the kernel (0x1F00000-0x1FFFFFF, kseg0/1) */

/* Kernel version 54: the caller's process sampled from now (its samples to
   host:<its ELF's name>.perf at its end); -1 when the counters are in use
   or there is no memory for the ring. mx_perf_stop: no more samples (the
   file is still written at its end). */
int mx_perf_start(const struct mx_perf_conf *c);
int mx_perf_stop(void);

#endif
