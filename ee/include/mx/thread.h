#ifndef MX_THREAD_H
#define MX_THREAD_H

/* Threads and semaphores (phase 8), on the EE kernel's (BIOS) threads:
   fixed priorities (a lower number runs first), no time slicing, a thread
   runs until it waits, yields or a higher-priority thread wakes up.

   Fences: mx_event_sleep() puts the thread to sleep until a DMA queue
   passes the event; the queue's end interrupt wakes it (iSignalSema) only
   when a thread sleeps on it, so polling code pays nothing. One sleeping
   thread per queue. */

#include <mx/dma.h>
#include <mx/types.h>
#include <mx/vu.h>

/* Priorities under the mx OS kernel (kernel version 66, mx OS plan step 11):
   one order for the threads of every process, the number alone, in front or
   not. Each program chooses its threads' numbers by design, in these bands:
     0-15   the kernel's threads (refused for programs)
     16-31  MX_PRIO_HANDLER: short handlers that sleep nearly always (a shell's
            notice, the host link): only the service and the shell may use
            them; their code and data resident (core memory)
     32-63  MX_PRIO_RT: a program's own time-critical threads (sound)
     64     MX_PRIO_MAIN: a program's main thread, as it starts
     65-127 MX_PRIO_BACKGROUND: background work, and a program's main thread
            while it is not in front and has nothing to do there
   The kernel does not put a program beside the front after it: a thread at
   16-64 that keeps computing beside a game takes the CPU from the game. A
   program not in front lowers itself (its work to 65-127) or waits. A number
   the process may not use is refused (mx_thread_start, mx_thread_set_prio:
   < 0). Standalone programs (on the BIOS) have the BIOS's 1-127. */
enum {
  MX_PRIO_HANDLER = 16,
  MX_PRIO_RT = 32,
  MX_PRIO_MAIN = 64,
  MX_PRIO_BACKGROUND = 65,
  MX_PRIO_LAST = 127,
};

/* Create and start a thread running fn(arg) on the stack [stack, stack +
   bytes) (core memory: not VM, <mx/vm.h>) at priority prio (the bands above;
   the main thread's is mx_thread_prio of mx_thread_self()). Returns the
   thread id, or < 0 (also for a priority the process may not use).
   Returning from fn ends the thread. */
int mx_thread_start(void (*fn)(void *), void *arg, void *stack, u32 bytes, int prio);
int mx_thread_self(void);
int mx_thread_prio(int id);
/* the old priority, or < 0 (also for one the thread's process may not
   use) */
int mx_thread_set_prio(int id, int prio);
/* Let the other ready threads of the same priority run. */
void mx_thread_yield(void);
/* Let the ready threads of priority prio run in turn (one goes to the end of
   its queue): the EE's threads are not time-sliced. */
void mx_thread_rotate(int prio);
/* Sleep until another thread wakes this one up (mx_thread_wakeup); a
   wake-up that came first is kept, and taken. */
void mx_thread_sleep(void);
void mx_thread_wakeup(int id);
/* Sleep at least us microseconds while other threads run (0: mx_thread_yield).
   From a thread, not an interrupt handler. Takes EE timer 0 (<mx/timer.h>); up
   to 16 threads sleep at once, more wait in mx_delay_us. */
void mx_sleep_us(u32 us);
/* Wait until thread id has ended (sleeps, so lower-priority threads run),
   then delete it. */
void mx_thread_join(int id);

int mx_sema_create(int init, int max);
void mx_sema_delete(int s);
void mx_sema_wait(int s);
void mx_sema_signal(int s);
/* Take the semaphore if its count is above 0; returns 1 if taken. */
int mx_sema_try(int s);
/* From an interrupt handler. */
void mx_isema_signal(int s);

/* Sleep until event e of a DMA queue (mx_dmaq) has passed. */
void mx_event_sleep(mx_event e);
/* The same for a VU queue batch (single buffer, DMA): sleeps until its DMA
   has ended, then polls the batch's MARK (a few hundred cycles at most). */
int mx_vuq_sleep(struct mx_vuq *q, mx_event e);

#endif
