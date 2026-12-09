#ifndef MX_PROC_H
#define MX_PROC_H

/* Processes under mx-kernel (kernel version 13, spawn and wait 14, events 15, services 18; docs/kernel.md,
   docs/mx-os-apps-plan.md step 2e-3): a program started by the kernel is a
   process, with an address space of its own. libmxk only: libmx's calls
   return -1. */

#include <mx/types.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  MX_PROC_FRONT = 1,   /* the program the kernel started last */
  MX_PROC_BESIDE = 2,  /* goes on beside it (mx_loader_launch_beside) */
  MX_PROC_WAITING = 3, /* waits for it to end (mx_loader_launch) */
};
/* kernel version 26: mx_proc_info.flags, its roles (from the card's
   configuration: the shell's path, SERVICES.CFG) */
enum {
  MX_PROC_SHELL = 1,   /* the kernel's shell */
  MX_PROC_SERVICE = 2, /* a service (mx_proc_service) */
};

struct mx_proc_info {
  u8 id;        /* the process (1-255) */
  u8 state;     /* MX_PROC_* */
  u16 flags;    /* MX_PROC_SHELL, MX_PROC_SERVICE (kernel version 26; 0 before) */
  u32 core_lo;  /* its core: physical, 0 when at the kernel's default place */
  u32 core_hi;
  char name[44]; /* the path it was started from, cut to fit (48 before version 55) */
  /* kernel version 55: the process its end goes to (MX_EVENT_END), 0:
     none. When a process ends, its children's become its own parent's
     (as Linux gives orphans on) */
  s32 parent;
};

/* Who holds main memory (kernel version 37): for the kernel (id 0, the
   first) and each process, in frames of 32 KiB. core: its core (the
   kernel's: its own MiB, which is not in the pool). pinned: what else it
   holds resident (pinned heaps, files mapped resident, its VM's tables;
   the kernel's: all pinned frames that are no process's). paged: frames
   that hold pages of its now, which the pager may take. A process that is
   not in front keeps core and pinned (mx OS plan step 6: they are to leave
   too). fast (kernel version 38): of core, the frames of its fast part
   (docs/vm.md, "The core's two parts"), with its core heap; the rest of
   core is its interrupt part. */
struct mx_proc_mem {
  u8 id, state; /* as mx_proc_info */
  u16 flags;
  u32 core, pinned, paged;
  u32 fast;
};
int mx_proc_memory(struct mx_proc_mem *m, int max);

/* this program's process (1-255); -1 without a kernel that knows */
int mx_proc_self(void);
/* the processes, at most max of them in p: how many there are */
int mx_proc_list(struct mx_proc_info *p, int max);

/* Kernel version 14. Start a program in front, as mx_loader_launch_beside
   (args: argc words, each with its 0; swap: the swap file or 0), but come
   back at once: its process (> 0), -1 if it did not start (this one is in
   front again then). This program goes on beside it, and may start the next
   once this one ended. Since kernel version 56 only the program in front
   starts one (-1 for one beside, but one whose child in front has just
   ended: its start waits until it is in front again, as Linux's fork right
   after a child's exit), and -1 also when the process table is full (8
   entries: the living, and the zombies whose status is not asked for yet;
   as Linux's fork, EAGAIN). Since kernel version 63 (mx OS plan step 9,
   part 3c3) it never gives the front: the program runs beside from its main
   (as mx_proc_spawn_bg's), and this call returns once the caller is in front
   again. The program takes the front when it opens the screen (the GS's
   mode, maxsdk's gs.c: as a job takes its shell's terminal, from an
   ancestor in front when there is no manager; with a manager when it gives
   it); a starter that wants it in front at once gives it (mx_front_give).
   Since kernel version 67 it is started beside, its start-up too: the
   caller stays in front all along (its interrupt handlers and timers go
   on), and this call returns once the program's thread runs. */
int mx_proc_spawn(int argc, const char *args, u32 args_len, const char *swap);
/* Kernel version 40: as mx_proc_spawn, the program's working directory dir
   (<mx/sif.h>: in the caller's, as mx_fio_chdir takes it); mx_proc_spawn
   gives it the caller's, as Linux's fork and exec. A shell starts a game in
   the game's directory. */
int mx_proc_spawn_in(const char *dir, int argc, const char *args, u32 args_len, const char *swap);
/* The end of a program this one started: 1 and its exit status in *status
   (0: not wanted) when it ended (the last one only), 0 while it runs (only
   with nohang; without, the thread waits for its end), -1 not such one.
   Since kernel version 56 an ended child is a zombie, as Linux's: its entry
   (its status) is kept for a new start until this one has it here, was
   told of its end by an event (mx_proc_events: as a Linux parent that
   ignores SIGCHLD), or ends; then a new start may take it when the table
   is full (until then it still answers here; Linux: ECHILD at once).
   mx_proc_list does not list zombies. */
int mx_proc_wait(int id, int *status, int nohang);
/* End the program in front, as if it called mx_exit(status): 0, or -1 when
   id is not that one, is the caller, or cannot end without a restart. Its
   end follows soon after: mx_proc_wait for it. Since kernel version 25 also
   one that waits or is paused: it is brought in front and ended there, the
   caller paused meanwhile (it comes back when that one has ended). Since
   kernel version 55 also one beside (the service too): it ends alone, as
   when it ends itself there. */
int mx_proc_kill(int id, int status);
/* Kernel version 24 (mx OS plan step 4d): process id (one that waits or runs
   beside, not the service) in front. The program in front until now is
   paused: its threads stop, its interrupt handlers are taken out, and it is
   in front again when the new one ends or another mx_proc_front brings it
   back, with its memory, kernel state and VU0 registers. 0, or -1 (id not there, or no
   program in front that can wait). Called by the program in front itself,
   it comes back when it is in front again. */
int mx_proc_front(int id);
/* Kernel version 58 (mx OS plan step 9, part 3b): the caller, the program in
   front, gives the front (the picture, sound, pads, pinned memory) to process
   id (one that waits, is paused or runs beside, not the service) and goes
   on beside it: its threads run on, below the front's (as Linux's DRM
   master given up; mx_proc_front pauses the caller instead). When id ends,
   the caller is in front again. 0, or -1 (not the one in front, id not
   there). */
int mx_front_give(int id);
/* Kernel version 59 (mx OS plan step 9, part 3b): start a program in the
   background, as mx_proc_spawn_in (dir: its working directory in the
   caller's, 0 or "": the caller's): its process (> 0), or -1. It runs
   beside the caller, which stays in front (since kernel version 67 from
   its start, as mx_proc_spawn's; before, it was started in front and gave
   the front back before its main). */
int mx_proc_spawn_bg(const char *dir, int argc, const char *args, u32 args_len, const char *swap);
/* Kernel version 60 (mx OS plan step 9, part 3b): who is in front, decided
   in user space as Linux's logind and compositor do. A switch never pauses:
   the one that loses the front goes on beside (below the front). */
/* The caller becomes the front's manager: 0, or -1 when another one is.
   The role ends with its process. */
int mx_front_manager(void);
/* The manager only: the front to process id (one that waits, is paused or
   runs beside, not the service; the manager itself too). 0, or -1. */
int mx_front_take(int id);
/* The front to the caller: allowed for the manager, and without one for an
   ancestor of the one in front (a shell from its game). 0 (also when it is
   in front already), or -1. */
int mx_front_claim(void);
/* The one in front gives the front up: to the manager, without one (kernel
   version 61) the front is free: the kernel's text screen until a process
   claims it. It goes on beside. 0, or -1 (not in front). */
int mx_front_release(void);

/* Kernel version 15: the kernel's events to this process, as messages on
   one of its ports (<mx/msg.h>): from process 0, a struct mx_event each,
   no reply wanted. 0 to stop them. 0, or -1 for a port not its own. An
   event that finds the kernel's message slots full is dropped. */
enum {
  MX_EVENT_END = 1, /* a program it started ended: proc, its exit status
                       (kernel version 55: also one beside, and one whose
                       parent ended before it: mx_proc_info.parent) */
  /* kernel version 25: the home button was pressed in process proc, which
     is now paused; this process (the shell) is in front. mx_proc_front(proc)
     brings it back, mx_proc_kill(proc, status) ends it. Since kernel version
     64, with a front manager (mx_front_manager) it goes to the manager
     only, and the kernel switches nothing: proc is still in front, waiting
     at its frame boundary until the manager takes the front (mx_front_take,
     within 2 s, else it goes on) and gives it back (mx_front_take(proc)) or
     ends it. Without a manager as before. */
  MX_EVENT_HOME = 2,
  /* kernel version 26, hints (read the state again; while a process is not
     in front they are coalesced): a device came or went (<mx/dev.h>;
     status: mx_dev_gen), a notification was added or changed
     (<mx/notify.h>; status: mx_notify_seq) */
  MX_EVENT_DEVICE = 3,
  MX_EVENT_NOTIFY = 4,
  /* a controller came or went, or its battery runs low (status: a counter
     of such changes) */
  MX_EVENT_PAD = 5,
  /* kernel version 27: a setting changed (<mx/setting.h>; status:
     mx_setting_seq; mx_setting_list(seq seen before) says which) */
  MX_EVENT_SETTING = 6,
  /* kernel version 30: the network changed: the link, the address
     (<mx/net.h>'s mx_net_status; status: its gen) */
  MX_EVENT_NET = 7,
  /* kernel version 65, to the owner of the OS's picture (<mx/osd.h>) only:
     the program in front (proc) shows its first picture, after its start or
     a change of front; until then circuit 2 was off (black) */
  MX_EVENT_PICTURE = 8,
};
struct mx_event {
  u32 type; /* MX_EVENT_* */
  s32 proc;
  s32 status;
  u32 pad;
};
int mx_proc_events(int port);
/* Kernel version 52: of the hints (DEVICE, NOTIFY, PAD, SETTING, NET),
   only those in hints come to this process's event port from now on, a
   bit (MX_EVENT_BIT) each; END and HOME always come. A process that waits
   beside another (a service, the shell beside a game) is then not woken
   for what it does not use. 0, or -1 without an event port. */
#define MX_EVENT_BIT(t) (1u << (t))
int mx_proc_event_mask(u32 hints);

/* A service: a program the kernel starts at the boot from mc0:/MXOS/SERVICES.CFG
   (kernel version 18). Since version 62 that is a role, not a state: the
   kernel starts it in the background (it runs beside from the first line of
   its main, as mx_proc_spawn_bg's), and the boot goes on by itself (the
   shell; on PCSX2 host:mxload.txt's). Its mx_proc_spawn is an ordinary one
   (it claims the free front; -1 while another program is in front:
   mx_proc_kill it first). The kernel prints no test end marker while a
   service runs: that is the service's. This call, for a service and once:
   the process the boot started after it (waits for that start), 0 none;
   -1 for another program or again. A service that calls it still in front
   (a libmxk before version 59) gives the front up first. */
int mx_proc_service(void);
/* Kernel version 21: the EE's physical memory (0 up to its size, 32 MiB), as
   the kernel sees it, read into or written from this program's core memory
   (not VM). Writing is for a service only (the host link's writemem): the
   caches are written back and emptied after it. 0, or -1. */
int mx_phys_read(u32 phys, void *to, u32 n);
int mx_phys_write(u32 phys, const void *from, u32 n);

#ifdef __cplusplus
}
#endif

#endif
