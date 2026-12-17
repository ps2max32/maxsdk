# mx OS: the plan towards a game OS

Where mx OS goes from "one program at a time" ([mx-os.md](mx-os.md)), in steps that each run on
the PS2 on their own. Chosen 2026-11-07: programs with address spaces of their own, protected
against accidents only (option B). Validating DMA chains in the kernel (option C) is not done.
Changed 2026-11-13 (user): the goal is a game OS, not programs in windows; steps 3 and 4 of
the first plan (windows, full screen) are dropped (see "Not planned").

## Goal

mx OS is an operating system with processes, as Linux is, but made for running games, and it
works as the PS3, PS4 and PS5 do: a game OS, the games, and a shell that comes back at the
home button.

- mxboot always starts the kernel; the kernel starts its services and the shell.
- Several programs run at once, each in an address space of its own (ASID). One of them is in
  front: it has the pad, the sound and the whole graphics path (GS memory, the GS's drawing
  state, GIF, VIF0, VIF1, VU1). The video mode is the system's: the shell's setting, and the
  most a game gets (step 5).
- A game in front runs as if it were the only program: all of main memory but the kernel's
  and what the others must keep, and all of the graphics hardware. This is measured: at most
  4 % slower than the same game alone, and as little as can be reached (step 7).
- The shell uses every resource too while it is in front, and gives them up when it starts a
  game. The graphics path is handed over (step 5). Main memory is not handed over by a call:
  it leaves through the VM, whose one LRU sends what is not used to the swap file (step 6).
- The home button brings the shell back over the paused game. The shell is in front again
  with the whole graphics path, and shows the game's last picture as a texture, made smaller
  and turned aside, with its menu beside it. At resume the picture grows back to the full
  screen, the game loads its GS memory again and goes on from that same picture.
- Protection stays against accidents only (step 8's open point).

## What the hardware gives and does not give

| | |
|---|---|
| Address spaces | EntryHi's 8-bit ASID and the G bit (EE Core User's Manual, EntryHi): one virtual address on other physical memory per process, no TLB flush at a switch |
| No IOMMU | the DMAC uses physical addresses: a wrong tag reaches all memory. Address spaces protect against wild CPU stores, not against DMA |
| GS memory | no protection: a GIF packet can set FRAME or BITBLTBUF anywhere. Windows share it by agreement (libgl, maxsdk), not by force |
| Display | PMODE, DISPFB, DISPLAY, SMODE are on a page of their own (0x1200_0000): the kernel can keep them for itself |
| Overlay | the merge circuit blends read circuit 1 over circuit 2 with circuit 1's alpha (0x80 = 1.0, doubled and clamped) or PMODE.ALP (GS manual 5.2.3): a menu over a program's picture without drawing into it |
| A frame buffer as a texture | a frame buffer is GS memory as any other: FBP is its word address / 2048 and TBP0 a texture's / 64 (GS manual, FRAME and TEX0), so TEX0 with TBP0 = FBP x 32 and the buffer's width and format reads it as a texture in place, without a copy. Step 5's picture of the paused game |

## Steps

### Step 1: the home menu (option A)

Done, and what the PS2 runs now. Step 5 replaces the kernel's menu by the shell: the kernel
keeps the combination and the pause at a frame boundary (1a-1c), 1d's menu goes.

One program at a time, as now. Held together, Select + Start + L1 + R1 open the kernel's menu
over the program, which waits meanwhile: resume, quit, the pad's settings. Only for programs
on `libmxk` (the kernel's pad); the others keep the combination as quit.

- **1a. The pad is the kernel's.** `mx_pad_*` in `libmxk` call the kernel (table version 6,
  optional: a `libmxk` program still runs on a kernel of version 5, with its own pad code).
  The kernel opens the ports when a program asks, reads the records, applies the pad's
  settings (ports swapped, Cross and Circle swapped) and sees the combination. It closes the
  ports when the program ends, as now, so programs with their own pad code find them free.
  Done 2026-11-07: `tests/ps2/vm23_pad.c` passes on the PS2 on kernels 5 (its own pad) and 6
  (the kernel's), and `tests/ps2/pad.c` (libmx) after it finds the ports free.
- **1b. The display through the kernel.** maxsdk writes the display registers in one place
  (`apply`, `ee/src/gs/gs.c`); under a kernel of version 6 it hands them to the kernel, which
  writes them and keeps a copy, and keeps circuit 1 while its menu is up.
- **1c. The pause at a frame boundary.** The kernel asks; the program stops at its next
  `mx_frame_begin` with the GS idle, lends the kernel GS memory for the menu (free pages, else
  the texture cache's, which it then drops) and waits. A program that does not come within a
  second is not paused: the combination held for 2 s ends it, as now.
- **1d. The menu.** Drawn by the CPU, a band of lines at a time, and copied into the lent GS
  memory by IMAGE transfers through the GIF FIFO: only BITBLTBUF, TRXPOS, TRXREG and TRXDIR
  change, which every upload sets anew. It is shown on circuit 1 over the program's last
  picture on circuit 2. Circuit 1 covers the whole screen (320 x 224 CT32, 35 pages), so its
  alpha outside its rectangle does not matter.

  1b-1d written 2026-11-07 (kernel table version 7; `apps/mxos/ee/home.c`,
  `ee/src/gs/home.c`). `tests/ps2/vm24_home.c auto` passes on the PS2 (240 frames, their flips
  through the kernel). The menu works on the PS2 and a TV (`vm24_home` without `auto`, PAL
  640 x 512 interlaced: opened over the picture, the pad's settings, quit ending the program
  with status 0; 2026-11-07, seen by the user), and over Quake (menu, Cross and Circle
  swapped, resume, quit). Found with Quake: maxsdk had room for two functions at each vblank,
  both taken by the SIF waits and the VM, so the menu's was silently not added and it waited
  for good (now four, and a full table is refused aloud); audsrv played its ring over and over
  while the program waited (the stream is stopped for the menu now).

### Step 2: processes

**2a. A program ends without the restart** (`libmxk` programs; the others keep the ExecPS2
restart, they run alone). What ExecPS2 does now, the kernel does itself:
- *Threads, semaphores*: the kernel knows its own (the command thread, the VM's pager and
  writer, its semaphores); every other BIOS thread and semaphore is the program's
  (ReferThreadStatus / ReferSemaStatus over all ids), terminated and deleted.
- *Interrupt handlers*: `mx_irq_intc`, `mx_irq_dmac`, the vblank functions and
  `mx_timer_*` of `libmxk` go through the kernel (a table version), which keeps them per
  program and removes them at its end. A program that calls AddIntcHandler itself is not on
  `libmxk`'s rules (mx-os.md) and is not covered.
- *The units*: the DMAC's channels stopped and their interrupts cleared, VIF0/VIF1/GIF and
  VU0/VU1 reset, timers 0 and 1 stopped, the INTC mask as the kernel had it; the GS set up
  again by the kernel's screen.
- *Memory*: the VM's state, the heaps and the physical allocator reset by an explicit reset
  (now the restart clears them as `.bss`); the TLB written back as now.
- *Files, sockets, pad, sound*: the cleanup there is now, then without a restart.
- Test: the same program 50 times in a row (VM, threads, sound, network), and the BIOS's
  thread and semaphore counts the same after each.

  Done 2026-11-08 (kernel table version 8): on the PS2 `vm23_pad` 40 times, `vm24_home` 11,
  the VM tests (`vm11`, `vm12`, `vm13`, `vm16`) and `vm21_crash` (status 255) between them,
  Quake 600 frames twice, all without a restart; `tests/ps2/vm25_ids.c` (`probe/p34_ids.c` in
  VM) finds the same threads and as many semaphores after them as before. Interrupt handlers
  are removed from the program's own slots (`irq_tables`) rather than routed through the
  kernel: that comes with step 2's interrupts as events.

  The shell's game, then the shell, found three more things ExecPS2 did (Quake from USB, its
  swap on USB, quit from its menu; `tests/ps2/vm26_launch.c` starts programs as the shell does):
  the data cache held Quake's dirty lines, written back over the shell after its load (the
  shell ran its font); a `libmxk` from before version 8 does not show its interrupt slots, so
  its handlers stayed with the BIOS and ran in the shell's memory (such programs take the
  restart now); and calls to the IOP that the program's threads were waiting for, and their
  packets, are waited for before the next program is loaded.

**2b. An address space of its own** (one program at a time still). Every `libmxk` program of
table version 9 gets an ASID. Its core (text, data, bss, stack: what DMA may read, at
0x10_0000 up to its end) gets a physical run of its size from the kernel's frame pool and is
mapped there by entries of its ASID (G = 0), its uncached and UCAB views too; the run stays put
while the program lives, since its DMA chains hold physical addresses. Its VM is paged as now,
under its ASID. The kernel's memory below 1 MiB keeps the BIOS's global entries. Virtual to
physical is one place in maxsdk, `mx_paddr_of` (DMA tags, SIF transfers): it adds the core's
offset; so does the kernel for a program's pointers (file reads, SIF calls, the frame's chains).
A program whose run starts at its own addresses is as now.
- Test: the VM tests and Quake with their core run at another physical address, everything as
  before; a store through a wrong pointer past the program's end faults instead of reaching
  other memory.
- Programs on `libmx`, ps2sdk's and `libmxk` from before version 9 run alone on the BIOS's
  entries, as now.

  Started 2026-11-08: the ASID (2b-1). The kernel gives each `libmxk` program an ASID (1-255
  in turn) at its first call, and the VM's entries are written under it, not global
  (`tests/ps2/vm28_asid.c`: two runs in a row get 1 and 2, their VM entries carry them). On the
  PS2 the VM tests, the VM-inside tests (ASID 0) and Quake as before.

  2b-2, the core at a physical run of its own (kernel table version 9, 2026-11-08): a note in
  `libmxk` tells the kernel before the load, the kernel maps the core at the top of memory under
  the program's ASID and writes the offset into it; `mx_paddr_of`, `MX_UNCACHED` and `MX_UCAB`
  add it; the VM's frames are below the run; the main stack moved into the core (at the top of
  memory it was outside). On the PS2 the VM tests, `vm24_home auto` (the frame pipeline's DMA)
  and Quake (core at 0x1D0_0000) with moved cores, `tests/ps2/vm28_asid.c` (a DMA through the
  scratchpad finds the core's data). Found: a program cannot read the TLB itself, `tlbr` sets
  the CPU's ASID and its own code is then not mapped. Still open: a store past the core's end
  faults only above the run's 1 MiB rounding.

  2c-1 and 2c-2 (2026-11-08): a program without VM asks for a run with `MX_CORE_HEAP` (a second
  note); `mx_loader_launch` from such a program keeps it (`exec_park`): its kernel state saved
  in its core heap, its interrupt handlers taken from the BIOS and added again after (the slots'
  entry functions in `irq_tables`), its pad's ports closed, its other threads suspended; the
  other's run goes below it, and the call returns the other's exit status. mxshell asks for
  512 KiB and sets the GS, its font and covers and the pad up again after a game. On the PS2:
  `tests/ps2/k29_stay.c` with `vm26_launch` and Quake as the other (its memory, core offset and
  ASID as before), a missing program (-1), mxshell from `host:` starting Quake (back at once,
  its picture whole) and a program without a run (`vm5_tlb`: mxshell given up, as before), no
  thread or semaphore left (`vm25_ids`). mxshell's VM pages giving way to the game's (one frame
  pool for all) is not done: mxshell has no VM yet.

**2c. Processes side by side.** No program is limited to a share: mxshell (the shell,
`MXSHELL.ELF`) may grow as large as a game. Only the cores take fixed memory (mxshell's about
1.5 MiB, Quake's 1.7 MiB, each with its pinned memory); everything else is VM, paged from one
frame pool for all processes, with one swap file. mxshell stays when it starts a game: the
kernel suspends its threads (and saves VU0's registers), runs the game under the game's ASID,
and at its end sets mxshell's ASID again and resumes it, back at once and as it was. While
the game runs mxshell's VM pages give way to the game's (LRU over all processes).

**2d. The kernel's own scheduler.** The BIOS's threads know no processes: switching from one
process's thread to another's it keeps the ASID (the CPU's) and no VU0 register (`bios.md`), so
two processes cannot both have threads that run. The kernel schedules the threads of `libmxk`
programs itself: a thread list per process, the ASID and VU0's registers set at each switch, a
whole process suspended or resumed at once, its end without searching the BIOS's ids. For that
it takes over the interrupt dispatch and the return from an interrupt, where a switch happens
(the BIOS's level-1 vectors are in RAM; a `SetSyscall` handler runs in kernel mode). Its own
semaphores and sleep with it. Interrupts become the kernel's: a process's handlers run in its
address space, or as events (the frame pipeline waits for its vblank).

  The way there, each on the PS2 on its own:
  - *2d-1, the interrupt entry.* A probe puts the kernel's code at the interrupt vector
    (0x8000_0200, written from a `SetSyscall` handler, which runs in kernel mode), which saves
    what the BIOS's own entry saves, counts, and goes on into the BIOS's: nothing changes but
    that the kernel is first. Measured: the cost per interrupt.
    Probed 2026-11-08 (`probe/p37_irqhook.c`, `bios.md`): the vector takes its handler from a
    table in RAM (0x8001_5380: INTC index 2, DMAC 3), so the kernel only writes two words; a
    stub there saw every vblank, at no measurable cost. In the kernel the same day
    (`apps/mxos/ee/kirq.S`, `kirq.c`): its entry saves the registers C may change, runs
    `kirq()` on a stack of its own and goes on into the BIOS's handler; on while the kernel or
    a program built for it runs, the BIOS's table again before a program without the note or a
    loader. On the PS2 the VM tests, Quake, k29 and mxshell's paths as before, the entry
    counting every INTC and DMAC interrupt.
  - *How (chosen 2026-11-08: all threads the kernel's).* The BIOS's INTC handler
    (0x8000_0380, dumped) handles one cause per interrupt: it clears EXL, IE and KSU, saves the
    thread's context through BIOS routines, acknowledges the cause in I_STAT, clears a
    "reschedule" flag (0x8001_55B4) that the `i…` calls set, runs the cause's handlers and then
    switches BIOS threads if the flag is set. A kernel dispatch that only took the handlers over
    would still need that switch, at BIOS addresses of one version. So dispatch, threads and
    semaphores become the kernel's together: every thread of the kernel and of `libmxk`
    programs is a kernel thread, run on one BIOS thread (the carrier: the BIOS sees one thread
    and never switches); the kernel's interrupt entry dispatches the causes it owns itself (EPC
    and Status saved, EXL cleared as the BIOS does, so a TLB refill in a handler works), its
    handlers wake and signal with plain functions (no syscalls), and at the end of the entry, if
    a thread of higher priority is ready, it saves the interrupted thread's whole context, sets
    the next one's ASID and VU0 registers and returns into it by ERET. Causes it does not own go
    on into the BIOS's handler. A thread that waits switches in its own call (user mode). With
    nothing ready, an idle thread. maxsdk's `mx_bios_*` thread and semaphore calls are weak, the
    kernel's own replace them in the kernel; `libmxk` gets them as kernel services. Programs not
    on `libmxk` keep the BIOS's threads: they run alone, the carrier asleep meanwhile.
    Probed 2026-11-08 (`probe/p38_ksched.c`): the kernel's own switch at the return from an
    interrupt, two threads on one BIOS thread switched at each vblank by ERET into the other's
    saved context, works on the PS2.
  - *2d-2, the kernel's threads.* A thread record per thread (all registers, 128-bit GPRs, HI/LO,
    SA, the FPU; VU0's per process), ready queues by priority as the BIOS's, the switch at the
    return from an interrupt and in the kernel's calls (sleep, wake, wait, signal). The BIOS's
    threads stay for the kernel's own start and for programs not on `libmxk`; a `libmxk`
    program's threads are the kernel's (`mx_thread_*`, `<mx/sched.h>`, and the semaphores
    maxsdk uses: SIF waits, the VM lock, `mx_sleep_us`).
    Done 2026-11-08 (kernel version 10; `kernel.md`, Interrupts and threads): the threads,
    semaphores and interrupt handlers of the kernel and of `libmxk` programs of version 10 are
    the kernel's (`apps/mxos/ee/ksched.c`, `ksched.S`), on one BIOS thread; the kernel owns
    both interrupt lines and goes into the BIOS's handler no more; other programs run after a
    restart with the BIOS's threads. On the PS2 the VM tests (vm11-vm30), k29 with vm26 and
    with Quake as the other, and Quake itself. Learned: `mx_di` clears EIE, not IE (a context's
    interrupt state is both); the BIOS's `EnableIntc`/`EnableDmac` leave a cause off that has
    no BIOS handler; the handlers' order is the BIOS's (`next` 0 first: the kernel's screen
    acknowledges the GS's FINISH before a program's handler saw it, and the frame pipeline
    stopped); `SetupThread` gives the carrier's arguments.
  - *2d-3, processes.* A process is its threads, ASID and core run: the switch sets the ASID and
    VU0's registers when the next thread is another process's; a process is suspended and
    resumed whole (2c's `exec_park` on it), and its end is its list, not a search of the
    BIOS's ids.
    First part done 2026-11-08: every thread and semaphore has a process (the maker's; a
    program's first thread a new one, 0 the kernel's), and a program's end takes its process's
    instead of what was not there at its start. Before, the first program after a restart into
    the kernel's threads took a semaphore the kernel made while it ran, and left five.
    A parked process (2c) is suspended whole by the same lists. The switch itself (the ASID,
    the core's TLB slots, VU0's registers at a change of process) moves to 2f: until then one
    process runs and the other is parked with all its threads, so no switch goes from one to
    the other and the code could not be tried.
  - *2d-4, interrupts per process.* The INTC and DMAC handlers of a process run under its ASID
    when it is the current one, else its event is counted and seen when it runs again; the
    kernel's own (SIF, VM, home menu) always run. Moved to 2f with the switch, for the same
    reason: today the parked process's handlers are removed with it.

**2e. mxlink a program.** Worked out in [mx-os-apps-plan.md](mx-os-apps-plan.md) (the app model, the
kernel's interface for every app, the repos `apps/mxos`, `apps/mxlink`, `apps/mxshell`), whose steps
2e-1 - 2f-2 replace what follows here. `MXLINK.ELF` is the kernel and the host link in one. Split: the
kernel (`MXOS.ELF`: the boot, its services, processes, the scheduler, the home menu) and mxlink,
a `libmxk` program started at the boot beside mxshell: ps2link's protocol with ps2client,
`host:` files, the console and its screen. With 2d's threads it answers the host while a game
runs (now it cannot), and in step 3 it is a window like the others.

**2f. Both run.** mxshell draws while a game is paused (its threads suspended, its GS memory
kept), and the game goes on when mxshell gives it back: the base of step 3's windows.
Here two processes first run side by side, so 2d-3's switch (ASID, core TLB slots, VU0) and
2d-4's interrupts per process come with it (done in the apps plan's step 2e-2).

**2g. The BIOS only at the boot.** After 2d what the kernel still asks of the BIOS is its own
too: the SIF DMA queue (SifSetDma), the video mode (SetGsCrt), the caches, the program's start
(SetupThread, SetupHeap). Then the BIOS's memory (0x0 - 0x7_FFFF, its code and tables) is the
kernel's, all of the first MiB: room the kernel needs (mxlink's area 0x8_8000 - 0xF_F800 is
full). Programs on ps2sdk and `libmx`, which call the BIOS themselves, then run only after a
restart into the BIOS (ExecPS2 from the boot ROM again), or not.
  Done 2026-11-11 on the PS2 (kernel version 22): the caches, GS IMR and memory size without
  the BIOS (step 1); the video timing computed and written by the kernel (`<mx/crtc.h>`,
  `apps/mxos/ee/kvideo.c`); SIF1 through the kernel's own ring (`ee/src/base/sifdma.c`); a
  program on the kernel's threads starts without `SetupThread` and `SetupHeap` (crt0 sets its
  stack). Still the BIOS's: the threads' carrier, the exception and interrupt vectors' first
  level, `ExecPS2` for programs not on `libmxk`, and the kernel's own boot.

**2h. Only MXOS programs; the BIOS only boots** (decided 2026-11-11). Every program the kernel runs
is an MXOS program (`libmxk`, virtual memory); backwards compatibility with ps2sdk's programs and
with `libmx` programs under the kernel goes. One source builds two ways:

| | MXOS program (`libmxk`) | Standalone ELF (`libmx`, the portability library) |
|---|---|---|
| Started by | the kernel (the shell, the host link) | mxboot, a legacy loader, PCSX2's `-elf`, ps2link; not by the kernel |
| Memory | virtual only (`maxsdk-vm*.ld`), more than 31 MiB possible | physical, at most 31 MiB, no VM |
| BIOS | none while it runs | its threads, SIF, SetGsCrt (as `libmx` now) |
| IOP | the kernel's modules, shared | its own reset and modules |
| Kernel-only calls (processes, ports, launch, home menu) | yes | return -1 |

Steps, each on the PS2 on its own:
- *2h-1, two targets.* `MX_TARGET=mxos` (the default: `libmxk`, VM) or `standalone` (`libmx`,
  physical) in `mk/maxsdk.mk`. Tests that need no kernel (hardware, drivers, GS, VU) stay
  standalone and run on PCSX2 with `-elf`. Until every process has a VM of its own (the address
  space plan's phase 3) a program that stays while another runs cannot be VM: the kernel has
  one VM, the program in front's (a kernel test linked into VM that started another was dropped
  and started again, in a loop). Those (mxshell, mxlink's app, the kernel tests that start
  others or run beside them) are `mxos-core` until then; every other MXOS program is VM. In the
  end every MXOS program is VM (decided 2026-11-11).
  Done 2026-11-11: `MX_TARGET` (`mxos`, `mxos-core`, `standalone`); the kernel tests k37, k43,
  k44, k45 and `examples/display` are VM programs, k29-k36, k38, k40-k42, mxshell and mxlink's
  app `mxos-core`; the BIOS's programs (mxboot, the kernel) and the demos standalone. Found: a
  VM program that opened a path in its `.rodata` hung (the page fault under the file lock read
  the page through the file server, which waited for that lock): paths are copied into core
  before the lock now. Data the DMAC reads (the frame pipeline's MFIFO ring) must be marked
  core (`MX_DMA_LINES`) in a VM program. On the PS2 the kernel tests that start a program
  beside them fail while the host link's service runs: the kernel parks one program, and the
  service takes that place (on PCSX2, without the service, they pass).
- *2h-2, the kernel runs MXOS programs only.* An ELF without the MXK note is refused;
  `bios_mode` (the restart with the BIOS's threads) and the Exit hook go. Standalone ELFs are
  not started from MXOS for now (once the BIOS's memory is the kernel's there is no ExecPS2;
  later perhaps through a reset into mxboot's one-shot). A new kernel is tried through mxboot's
  one-shot, or a start of the kernel's own without ExecPS2.
  First part done 2026-11-11: `execee` of a new `MXKERNEL.ELF` replaces the running kernel
  (`kernel.md`; mxkernel-high is not needed for it any more). A software restart of the PS2
  through the ROM's reset vector was tried (`probe/p40_reboot.c`): the EE alone, with the IOP
  reset to the ROM's modules, gave a black screen (the ROM's EE path starts with the RDRAM's
  initialisation, which may fail on a warm machine; not followed further).
  Done 2026-11-11: the kernel refuses an ELF without the MXK note of version 10 and a loader;
  `bios_mode`, the loader's ExecPS2 and the Exit hook are gone (`kernel.md`). Tested on the PS2
  (booted by the one-shot, and by a replace): a standalone hello is refused, `k44` passes, the
  replace comes back with the shell on the screen. Card files are written with mxboot's
  `mxboot-install-mxos.elf` from now on.
- *2h-3, `libmxk` calls the kernel only.* The kernel counts the BIOS syscalls that still come
  in, by number; each `mx_bios_*` left in `libmxk` becomes a kernel service or goes.
  2h-3a done 2026-11-11 (the count, `kernel.md`), measured on PCSX2 over the MXOS tests (k29-k45,
  vm11-vm36, display): none makes a BIOS syscall but SetGsCrt (0x02: once in vm11, vm12, vm13,
  vm16, 18 times in display), which `gs.c` calls in the program when the kernel's video timing
  does not know the console (PCSX2's). Threads, semaphores, interrupt handlers and SIF DMA all
  go through the kernel already. Next (2h-3b): the BIOS's paths out of `libmxk` (they are
  `libmx`'s), SetGsCrt through the kernel only, and a build check that `libmxk.a` calls no
  `mx_bios_*`.
  2h-3b done 2026-11-11: so (`kernel.md`); `libmxk` keeps only the BIOS's `Exit`, for its stop
  without a kernel. Left for 2h-4: the BIOS under the kernel itself (its threads on the BIOS's
  carrier thread, its handlers in the BIOS's tables, its SIF software registers).
  2h-3c done 2026-11-12: an MXOS program does not build when it calls the BIOS (`kernel.md`):
  `<mx/bios.h>` only for standalone ELFs, no BIOS stubs in `libmxk`, the link checks the ELF
  for syscalls. What apps took from the BIOS: `<mx/thread.h>`'s sleep, wakeup and rotate (the
  kernel's threads), `mx_video_board_offset` through the kernel (version 23; the kernel asks
  the BIOS's GetGsDxDyOffset for every mode code once at its start and answers from that).
- *2h-4, the kernel without the BIOS.* Its own vectors (refill, common, interrupt) and syscall
  entry, its threads without the BIOS's carrier thread, the SIF's software registers its own.
  In parts, each tested alone (the kernel counts what still goes into the BIOS, `kernel.md`):
  - 4a, its own syscall entry: the exception table's syscall entry is the kernel's dispatcher,
    which runs its own numbers (the scheduler's switch, the poke, the VM's resume) and sends the
    rest on to the BIOS's; the TLB and exception handlers written into the table by the kernel
    (no SetSyscall, SetVTLBRefillHandler, SetVCommonHandler after its start). Done 2026-11-12:
    after `kirq_on` the kernel calls the BIOS only for SifGetReg (twice, at its start) and, on
    PCSX2, SetGsCrt; tested on PCSX2 (the MXOS tests, the standalone VM tests).
  - 4b, the SIF's software registers its own (SifGetReg/SifSetReg with bit 31). Done
    2026-11-12: a copy of the BIOS's table while the kernel has the SIF; after `kirq_on` the
    kernel's only BIOS call left is SetGsCrt on PCSX2.
  - 4c, the restart without ExecPS2: the kernel starts itself again (its `.data` back, `.bss`
    cleared, its threads and handlers anew), as the replace's trampoline does.
    Done 2026-11-12 for every restart but the first (which sheds the loader's state; 4e):
    tested on PCSX2 with the MXOS tests, `vm26_launch` and a chain of 20 `mx_loader_launch`es
    (the emu build follows a launch now). Left: `kirq_off` sets the poke by SetSyscall once a
    restart (gone with 4d-1).
  - 4d, its own level 1 vectors (refill, common, interrupt) and tables, out of the BIOS's
    memory; the BIOS's kernel stack and save area its own.
    4d-1 done 2026-11-12 on PCSX2 (`kernel.md`): the vectors and their tables are the kernel's,
    the BIOS's tables are no longer written, `kirq_off` puts the BIOS's vector code back. The
    MXOS tests pass on PCSX2 as before (k41_present and vm24_home stall in the frame pipeline
    on PCSX2 with any kernel, and standalone too: PCSX2's). Not yet on the PS2: the first try
    hung at the replace, with the instruction cache invalidated by kseg0 addresses (against the
    hardware restrictions; now by index).
    4d-2 done 2026-11-12 on PCSX2 (`kernel.md`): the vectors' save area and the syscall
    entry's stack are the kernel's; line 7 (the COP0 timer) still goes to the BIOS's handler,
    through a stub that gives it the BIOS's save area and counts it (0 on PCSX2: to check on
    the PS2, then a handler of the kernel's or the line off); exception codes 0, 11, 14 and 15
    to the kernel's crash report.
  - 4e, its threads without the BIOS's carrier thread, and its start without the BIOS's calls
    before `kirq_on` (the IOP's reset, the SIF's set-up).
    4e-1 done 2026-11-12 on PCSX2 (`kernel.md`): the kernel's own restart keeps its vectors and
    tables and calls no BIOS (SetupThread, SetupHeap, the handler and syscall sets, DisableDmac
    gone). 4e-2 done 2026-11-12: the first start's restart is the kernel's own jump too, no
    ExecPS2 (only the kernel's replace still uses it). Tested on PCSX2 with the PS2 build
    itself (not the emu build): a card image with `mc0:/MXOS`'s modules written by
    `mxboot-install-mxos` (format, copydir), PCSX2's sockets network for mxeth; it boots to
    ready and runs a program from the card (`vm38_vmbeside`'s waiting part; its part beside
    another fails there with and without 4e-2: the PS2 build relies on ASIDs, which PCSX2's
    TLB ignores; since the kernel measures that at its start, the PS2 build runs it whole on
    PCSX2). The first start reads its configuration after `kirq_on` and `ksched_init`, and its
    restart keeps the vectors: after the first `kirq_on` the kernel calls the BIOS only for
    the board's offsets (once) and, on PCSX2, SetGsCrt (measured with the PS2 build from a
    card image). The vectors go on in the start-up itself (start.c's weak `mx__kernel_early`,
    before `mx_exception_init`, in place of SetupHeap): the kernel's bootstrap is two BIOS
    calls, SetupThread (its arguments, the boot path) and the poke's SetSyscall (its way into
    kernel mode). Left: those two, and the BIOS thread the kernel's threads run on.
- *2h-5, the first MiB.* Replaced 2026-11-16 by step 4a: the kernel moves to the top of main
  memory and the first MiB goes to the VM's frames. What was found for it: on PCSX2 the
  kernel keeps calling SetGsCrt, whose code is in the BIOS's memory (SCPH-70004's image:
  syscall 2 at 0x8000_BD58), and PCSX2 needs that call for the PAL rate (`pcsx2.md`). On the
  PS2 the kernel's own CRTC timing makes it free.
- Then the address space plan's phase 3: VM in the kernel, one frame pool, one swap file
  (`mc0:/MXOS/SWAP.CFG`, no swap without it). Proposed steps (2026-11-12, not started):
  - 3a, a VM per process: vm.c's and image.c's state (about 28 KiB in the kernel now, the front
    program's only: resident.ld) becomes one instance per process, switched with the ASID
    where `kproc.c` switches the rest of a process's state; the refill already writes the
    process's ASID (G = 0). Test: a VM program beside another (`k31_beside` as `mxos`).
    Step 1 done 2026-11-12 (PCSX2): vm.c's tables of an address space are a `struct
    vm_space` (one, `space0`, through `vs`), apart from the VM's frames, swap file, threads,
    stats and trace; no change in behaviour. Next, as worked out: `vs` follows the running
    thread's process (switched where `kproc.c` switches the ASID), and at each switch the VM's
    TLB entries are cleared as at a vblank, so the TLB's table (`slot_page`) and `tlb.S`'s
    fast refill are always the current space's; the LRU (`oldest`, `evict`) and the writer
    take the victim's space explicitly (a frame's space next to `page_of`; stamps per space,
    `refills` the VM's). Where a space's tables live: the program's core heap (`table()`) is
    mapped per ASID, but tlb_init maps all of main memory globally at `MX_PHYS_WIN` (G = 1,
    cached), where the frames are reached; so a space's tables are pinned frames of the pool
    (`mx__vm_frames_take`), readable by every process's threads.
    Step 2 done 2026-11-12 (PCSX2): several spaces in vm.c (`mx__vm_space_new`, `_switch`,
    `_now`, `_free`): a frame's space next to its page (`frame_space`), stamps per space, the
    LRU, the writer and the moves (`vacate`, `gather`, `pin_run`) over the pages of every
    space; a switch clears the VM's TLB entries and points `tlb.S`'s fast refill at the new
    space. `tests/ps2/vm37_spaces.c`: two spaces over the same addresses on 20 frames, every
    word right after each switch (744 pages out, 680 in), a third space made and freed,
    `mx__vm_check` consistent.
    Step 3 done 2026-11-12 (PCSX2, `kernel.md`): a VM program may wait for or run beside
    another VM program. The kernel keeps its VM (`exec.c`'s `vm_kept`; `end.c` leaves
    resident.ld's `__vm_*` as they are), the next program's `mx_vm_init` makes it a space of its
    own (`kvm_init`), its core is a MiB-aligned run of the pool's frames, pinned, and `kproc.c`
    switches the space with the ASID. `tests/ps2/vm38_vmbeside.c`: 2 MiB of a pattern in VM,
    the same program started as a child that writes the same addresses, waited for and beside:
    the pattern intact after each. Found on the way: `mx_loader_launch` of libmxk shut its VM
    down before the kernel's launch (now the kernel does, only when it starts the other in its
    place); the kernel's `tlb_restore` at a program's end undid the VM's TLB (`mx__vm_tlb_again`
    after it); a core mapped while the VM is on lay in the VM's ring of TLB entries
    (`mx__vm_tlb_fix`); a child's `mx_exception_init` took the VM's handlers
    (since 2026-12-17 a program's start does not set them: `kernel.md`, Crashes).
  - 3b: done for VM programs (one pool, one LRU over every space; a program's core pinned
    frames of it); the `mxos-core` programs keep their own run below the cores until 3d.
  - 3c done 2026-11-12 (PCSX2, `kernel.md`): `mc0:/MXOS/SWAP.CFG`, its size (64 MiB by
    default) a limit on the VM's slots, which a freed space gives back.
  - 3d begun 2026-11-12: the kernel tests that stay beside another (k29-k36, k38, k42) and
    mxlink's app (the service) are VM programs and pass on PCSX2 with and without the service.
    mxshell too (its DMA and IOP buffers in core): on PCSX2 it starts and reaches its game list
    as the core build did; to be seen on a TV before it goes on the card. `k40_frame` and
    `k41_present` too (k40 passes on PCSX2; the frame pipeline without VM is the standalone
    `frame` and `fpresent`'s). `MX_TARGET=mxos-core` is gone (`mk/maxsdk.mk` stops with a
    message): every MXOS program is VM.
  - 3b, one frame pool: frames from one pool for every process's VM, in place of each
    process's own run below the core of the one beside.
  - 3c, one swap file for all processes, from `mc0:/MXOS/SWAP.CFG`.
  - 3d, every MXOS program VM: mxshell, mxlink's app and the kernel tests that start others
    leave `MX_TARGET=mxos-core`, which goes.
  Decided (user, 2026-11-12): one LRU over the frames of all processes (the one in front gets
  the most by itself, the background shrinks); one swap file for MXOS, its size configurable,
  64 MiB by default.

- Then the address space plan's phase 4: no core. Decided (user, 2026-11-12): all programs are
  equal, as on Linux: the shell and mxlink's app too run at the same addresses on the same VM,
  a program that starts another waits for it (done for VM programs, `kernel.md`), and all
  memory is swappable but some of the kernel's.
  - Now: a program is two parts at the same virtual addresses in every process. Its core, from
    0x0010_0000 (`ee/ld/maxsdk-vm.ld`): crt0, every archive member (libmx, libmxc, picolibc,
    compiler-rt), the VU and HLSL objects, what is marked `MX_CORE_FN` / `MX_CORE_DATA`,
    packets, `MX_DMA_LINES` buffers, the main stack and the core heap; a MiB-aligned run of the
    pool's frames, pinned for the program's life (mxlink's app 1 MiB, mxshell 2-3 MiB, Quake 3
    MiB). Its VM, from 0x0800_0000: the program's own objects, 32 KiB pages, read from its ELF
    or zero filled, evicted by the one LRU to the one swap file. A parked program keeps its
    whole core in physical memory.
  - Why the core is there, and what takes its place:
    - DMA sees physical memory only (no IOMMU). In place: pinned pages, which the VM has
      already (`mx_vm_pin`, `mx_vm_lock`: resident, one physical run, `mx_paddr_of`). Packets,
      `MX_DMA_LINES` buffers and the IOP's RPC buffers become pinned at the load.
    - Code that runs with interrupts off (interrupt handlers, their callees, code under
      `mx_di`) may only touch resident pages: a fault there that needs the swap file ends the
      program. In place: such code and its data pinned (`MX_CORE_FN` / `MX_CORE_DATA` become
      "pinned"), pinned by the kernel at the load.
    - Thread stacks (the rule in `mx_thread_start`) and the main stack: pinned pages, pinned
      when the thread is made, unpinned at its end.
    - The libraries were core because the VM's own code ran in the program. The VM is the
      kernel's now (resident.ld's `__vm_*`), so libraries may be paged but for what the points
      above pin.
  - Kept fixed: the kernel below 1 MiB (code, data, vectors, its TLB entries), each address
    space's tables (pinned frames, read through `MX_PHYS_WIN`), and pages in a transfer.
  - Proposed steps (2026-11-12, not started):
    - 4a, measure: what each program has in core and why, by kind (libraries, stacks, DMA
      buffers, packets, handlers, the core heap), from its map file; mxlink's app, mxshell,
      Quake, the tests. The TLB's cost of paged code: refills now (Quake's timedemo on the PS2,
      code in core: 1.02 M refills, 178 k of code, about 610 ms).
      Done 2026-11-12 (`tools/core-report.py <map>`): every game has about 2.7 MiB of core, a
      3 MiB run (Half-Life 4): its 1 MiB main stack (Descent 3 512 KiB), libgl (`MX_CORE_OBJS`,
      928 KiB: `mxgl.o`'s bss 720 KiB, its code 205 KiB) and libmxk (about 665 KiB: `vcache.c`
      305 KiB, its bss 268 KiB; `snd.c` 95 KiB, its DMA lines 49 KiB; `frame.c`, `gs.c`,
      `hires.c`, `vu.c` 25-37 KiB each; `trace.c`'s 32 KiB bss, the VM trace, in core for no
      reason now), picolibc 44-127 KiB. mxlink's app: 224 KiB (its 128 KiB stack, libmxk 63
      KiB, 32 KiB of `MX_CORE_DATA`), a 1 MiB run. mxshell: 1.6 MiB (1.3 MiB `MX_CORE_DATA`:
      its pictures and font for the GS, its 128 KiB stack, libmxk 138 KiB), a 2 MiB run. The
      games' VM: 0.5-28 MiB of bss, 0.5-3.6 MiB of code.
      Stacks: `mx_thread_start` refuses a stack in VM because a fault on it comes where nothing
      can wait (the kernel's thread switch, the VM's fault path, which runs in the faulting
      thread on its stack). Measured (`tests/ps2/vm40_stackdepth.c`, PCSX2, 2026-11-12):
      interrupts and syscalls run on the kernel's stacks (`kirq_stack`, `ksys_stack`), the VM's
      exception (refill, zero fill) on its own (`mx__vm_xstack`); only the slow path (eviction,
      the swap file) runs on the faulting thread's stack, at most 2.1 KiB deep (zero fill 1.2
      KiB, swap out 2.1, swap in 1.7, the test's own frame included). So no kernel stack per
      thread (a pinned page and TLB entries for 2 KiB): a thread's stack is paged with 32 KiB
      pages as the rest; only the page with its sp (and the one below when sp is within about 3
      KiB of that page's start) must be resident while it runs: made so before it is switched
      to (the scheduler waits for the page-in as for a semaphore), with a frame kept free for a
      new stack page's zero fill in the exception.
    - 4b step 1 done 2026-11-12 (PCSX2, PS2): the libraries' code is VM but for the objects that run
      with interrupts off or before the VM is on (`ee/ld/maxsdk-vm.ld`'s list; libmxk's eight
      interrupt handlers `MX_CORE_FN`). `tools/pinned-check.py`, run at each MXOS link, follows
      the calls (`jal`) from `MX_CORE_FN` functions and from after each `di` (until the `ei` or
      `mx_irq_restore`'s branch over it) and fails the link on one that is VM. Rodata, data and
      bss stay core in this step (some are sent by DMA). Quake's core 2.7 to 2.5 MiB.
    - 4b step 2 done 2026-11-12 (PCSX2, PS2): the libraries' rodata, data and bss are VM too but
      for the pinned objects' (the frame pipeline's, the DMA queue's, the debug screen's, ...).
      `pinned-check.py` follows the data the roots read (the links keep their relocations), and
      found glue.c's and Descent 3's cycle counters read under `di` from VM. `mx__phys` (so
      `MX_UNCACHED`, `MX_UCAB`) of a VM address goes through the VM: pinned works, not pinned
      ends the program; a refused handler argument or DMA address now ends only the program
      (the kernel's own `mx_exit` ran before and hung the PS2: `tests/ps2/vm42_corefault.c`).
      Quake's core 2.5 to 2.25 MiB; left: its 1 MiB main stack and libgl's bss (720 KiB, its
      DMA buffers among it).
    - 4b, pinned in place of core: `MX_PINNED_FN` / `MX_PINNED_DATA` (the `MX_CORE_*` names
      kept as aliases), sections the kernel pins at the load; a pinned heap from the pool's
      frames in place of the core heap (`<mx/mem.h>`); stacks pinned in VM. Archives move to
      VM in `maxsdk-vm.ld` but for the pinned sections. Test: every k/vm test, Quake's timedemo
      against 4a.
    - 4c, the core gone: the kernel's loader maps every segment as pages (from the ELF or zero
      filled) in place of `core_place`; crt0's first page is made resident before the jump; the
      virtual range from 0x0010_0000 is VM too. A program's physical memory is its pinned pages
      and the frames the LRU leaves it.
    - 4d, the background shrinks: a parked program keeps only what must stay (its handlers'
      code and data, buffers in a transfer); its packets and stacks of held threads may go.
  - Decided (user, 2026-11-12): all of it is paged, code too and in front too; what is used
    often stays in memory by itself (the one LRU). The TLB's refills it costs are measured
    (4a, 4b), not avoided by pinning.
  - Open: a check that
    finds code reached with interrupts off that is not pinned (a fault there is a crash, not a
    wait); VU microcode (`.vutext`) is sent by DMA: pinned or locked for the upload; programs
    without VM (only old binaries now) leave the kernel with this phase.

- The kernel no longer restarts (ExecPS2) after each program: it cleans up per process
  (threads, files, sockets, pad, sound, GS memory, interrupt handlers, VM frames).
- Each `libmxk` program gets an ASID; its core memory (now at the BIOS's fixed mappings from
  0x10_0000) is mapped per process, and `mx_paddr_of` adds the process's offset. The kernel's
  memory (below 1 MiB) stays global. The windows on all of main memory (`MX_PHYS_WIN`,
  uncached, UCAB) are only the kernel's.
- The kernel switches processes itself (the BIOS's scheduler does not know them): it suspends
  one's threads, sets the ASID, resumes the other's. Interrupts (vblank, GS, DMAC, timers)
  are the kernel's and reach programs as events.
- The shell (the GUI) and mxlink's host link screen run as processes beside a program. A
  program left in the background stays in memory, or goes to the swap file (16 MiB: about
  3.5 s to `host:`, 20 s to USB).
- Measured (`probe/p33_asid.c`, PS2, 2026-11-07; `bios.md`): ASIDs work (G = 0 entries match
  only their ASID, G = 1 all); the ASID survives syscalls and interrupts but is the CPU's, not
  a thread's: the kernel sets it at each process switch. The BIOS keeps no VU0 register (VF,
  VI) at a thread switch, the FPU's it does: the kernel saves VU0's at a process switch.
- Done: the VM's refill writes the process's ASID (`tlb.S` keeps EntryHi's, `vm.c`'s
  `tlb_write` ORs `mx__asid`; its entries G = 0); the BIOS's TLB entries for core memory are
  global and stay so for the kernel's memory below 1 MiB.

### Step 3: stable on the PS2

Since 2026-11-11 several steps (the VM's phases 3 and 4, the kernel without the BIOS) were
tested on PCSX2 only. On the PS2 a program's start or end with a service beside now and then
lost one answer of the IOP, and its caller waited for good. No later step starts before this
one is done, and from here on a step counts as done only once it ran on the PS2.

- Found 2026-11-13: SIF0 has two handlers in the kernel, sif.c's (the packets in its buffer)
  and the host link's (`apps/mxos/ee/cmd.c`, the packets at `0xFF800`; not in the PCSX2
  build). The host link's ran first and started the channel again after every packet, its own
  or not, before sif.c had copied the packet out of its buffer: the IOP's next packet landed
  on top of it. With a process beside, the kernel's state is swapped between the two
  handlers, which made the gap wide enough to be hit. Now only the handler that took a packet
  starts the channel again, and sif.c leaves its buffer alone while the channel runs.
  `tests/ps2/k46_spawnloop.c` (a program in front started 60 times beside the service): three
  runs passed on the PS2; before, every run hung within 43 starts.
- Found 2026-11-13, by the series: a handler entered inside another had no way back of its
  own (`apps/mxos/ee/kproc.c` kept one address space to return to). The kernel's timer
  handler runs in the front's space, and a process's timer callback, called by it, in that
  process's: when the timer came in while a process beside ran its own thread, the outer
  return was lost and that thread went on in the front's space (a crash at address 0 on
  PCSX2, a black screen on the PS2). Now each handler entered returns to the space it was
  entered from. `tests/ps2/k42_timers.c` runs 100 ms in its own thread beside the other
  process and counts its ticks: before, it failed in every run on PCSX2; after, it passed five
  times on the PS2. The series on the PS2 with both fixes: all 35 runs passed.
- Found 2026-11-13, by the shell (a game from USB, quit, the next game): at a program's end
  the kernel told the file server to close every file (`MXIO_CLOSE_ALL`), the VM's too: the
  swap file and the ELFs of the programs that go on. The exception for the VM's files
  (`mx__vm_uses_fd`, 2026-11-12) covered only FILEIO's descriptors, and on the PS2 files go
  through mxio. The first game ran; the second one's swap file was a file of its own with the
  same number ("swap file write failed"), and the shell, back in front, could not read its
  code from its ELF. Now the file server closes what the VM does not use.
  `tests/ps2/vm43_keep.c` (pages in the swap file and in the ELF, read
  after a program it started has ended): failed on the PS2 before, passed three times after.
  It passes on PCSX2 either way: no mxio there. That was the cause for `host:` files only;
  the shell's case failed the same way after it. The second cause: the kernel also closed
  every FILEIO descriptor 3..31, which are ioman's numbers, and mxio holds ioman handles of
  its own for its files on `usb0:` and `mc0:` (the swap file, the shell's ELF): they were
  closed behind mxio's back. Now, while the VM keeps files, only the FILEIO descriptors the EE
  opened itself are closed (`mx__fio_cleanup` in sif.c). `tests/ps2/vm44_keepdev.c` (a file on
  the card mapped, read again after a program it started has ended) passes on the PS2 with the
  fix; it was not run there without it. With the fix the shell comes back after a game from
  USB and starts the next one.
- Found 2026-11-13, by the shell: Quake 2 ended with "Hunk_Begin: no memory for 16777216
  bytes", also as the first game and on PCSX2. Every address space had the size of the first
  one, and the first is the host link's service, which has no swap file: its VM is cut to the
  frames (30 MiB). Now a program with a swap file gets the size it asks for, 128 MiB if it
  does not say (`mx__vm_space_new(size)`, `exec.c`'s `kvm_init`). Quake 2 runs on the PS2 from
  USB with it.
- Found 2026-11-13: the shell started a game again right after it ended, when the button that
  ended the game was still down (the shell's `input_wait`: no button counts until all are let
  go).
- Found 2026-11-13, by `+timedemo demo1` in a row from the host (it hung within 1 to 8 runs:
  no message, no crash report, the home button dead, the host's reset still works): two
  pages of the VM with one TLB entry. The kernel's report of a hang (kernel.md) showed the
  main thread at one instruction, a load, whose code page and another page both had entry
  5 in `page_slot` while `slot_page` gave it to one of them: each refill of the one put the
  other out, 22 million refills. Now a page whose entry is not its own gets a new one
  (`vm.c`'s `stale`: at each sync, and a check at each vblank), counted and reported at a
  program's end. With it ten runs in a row passed, seven such pages put right in them, the
  same pair each time (pages 699 and 731 of Quake's space, at the same points of the demo).
  Where the tables came apart (found the same day, with a log of every change to them):
  after a file read into a large buffer the kernel invalidates the buffer's cache lines
  (CACHE DHIN, a loop over its addresses); each first line of a page not in the TLB takes
  a refill, and the fast refill's last stores (`page_slot` of the page that had the entry:
  cleared) were lost when the handler returned to the CACHE instruction: the handlers of
  vm.c returned with `sync.p; eret`, and a CACHE instruction must have a SYNC.L directly
  before it (EE Core Restrictions, 12). With `sync.l` before each `eret` of `tlb.S`,
  `exception.S` and the kernel's `ksys.S` (its interrupt and thread returns had it): 22
  runs in a row without one such page (before: about 7 runs in 10 had one). The check
  stays. The other form seen before (the main thread asleep
  in sif.c's `wait_answer`) was not seen again and is not explained.
- Found 2026-11-13: the same timedemo got slower with every run on one kernel (79.8 to 71.1
  frames a second in 7 runs, the eighth did not end in 60 s): the pinned memory a program's
  heaps take from the VM's pool (`mem.c`, 92 frames a run of Quake) stayed pinned after its
  end, and from the fourth run on the VM swapped. Now a pinned frame knows the address space
  that was in use when it was taken and goes back to the pool with that space
  (`mx__vm_space_free`). Ten runs in a row after it: 79.6 to 80.0 frames a second, no swap,
  the pool at 959 free and 0 pinned before each.
- Open, 2026-11-13: in the runs where memory ran out, a program now and then ended with
  status 255 while it loaded: the kernel's `ksched_pick` found no thread to run, not even the
  idle one (a store at address 0x2c0). Not seen since the pool is given back; the kernel now
  keeps the idle thread's state for the next start's log when it happens, and counts a
  wait asked for inside an interrupt handler. After three of
  these crashes the kernel once did not come through its own restart (a black screen).
- Found 2026-11-13, while adding that count: `k_sleep_thread` and `k_wait_sema`
  (`apps/mxos/ee/ksched.c`) may keep nothing on the stack over their switch of threads. A
  call to a function that was not inlined made the compiler save ra and s0-s3 there, and a
  program that started another and waited for it came back at address 1 or 2 (`vm26_launch`,
  `k29_stay`; the same on PCSX2, where it was found). The build now fails when either uses
  the stack (`apps/mxos/tools/wait-stack-check.sh`). Cause found 2026-11-14 (on PCSX2, by
  putting the frame back): not the syscall stack. The program that waits for the one it
  started is parked while that one has the core; its thread, asleep in the kernel's loop
  `while (!done) sleep`, is woken by anything (the loop expects it), runs, and a frame
  read on return comes from the waiter's stack, which maps the other's memory then. Without
  a frame the thread only loops back to sleep. Now the waiter holds itself while parked
  not beside (`ksched_hold_self_unless`, main.c's launch; `exec_unpark` releases it), and
  `vm26_launch`, `k29_stay` pass on PCSX2 with the frame back. The build check stays for
  the kernel's own threads. The other calls that switch with a frame are the same case.
- Found 2026-11-14 (a photo of the SCPH-90006 after Quake 3, and before after MXSHELL2):
  the kernel's restart after a program that changed the IOP hung at "IOP modules: reading"
  with "SIF stuck send": it reads its modules from the card through the IOP as the program
  left it, and that IOP took nothing more on SIF1. Now that try waits at most a second a
  call (`mx__sif_wait_limit` bounds the send too), then the IOP is reset with the ROM's card
  drivers; a SIF1 transfer that does not end is dropped before the reset
  (`mx__sif1_abort`). Not reproduced on demand: the series, the launch tests, Quake and
  module-loading programs in a row pass with it on the SCPH-70004.
- The series on the PS2 with all of the above (2026-11-13, a SCPH-70004): 34 of 35 passed;
  `vm22_net` fails without its peer on the host, as before.
- Fixed 2026-11-13: replacing the kernel through the host crashed the old kernel while a
  service with VM ran. Now the kernel restarts without the services first (kernel.md, "Another
  kernel replaces this one").
- 2026-11-13: a second console (ROM 2.20, a SCPH-90006) boots the kernel from its card: its
  BIOS has its data 0x5C0 higher, and its video encoder is on another bus (kernel.md, "Other
  consoles"; `docs/bios.md`). `examples/display` is to be run on every console the kernel is
  brought to.
- The gate: `k46_spawnloop` as above; every `k*` and `vm*` test on the PS2; the shell, a game
  from USB, quit, ten times; only then is the kernel installed as the card's default.
- After the gate, what the review of 2026-11-13 found in the SIF code and has not failed yet:
  - one handler for SIF0 (sif.c's; the host link's packets handed on by it), so the order of
    two handlers cannot matter;
  - an answer for a client in a program beside is handled in the front's address space
    (`sif.c`'s END branch reads the client through the program's pointer): in the client's
    space, or the client's record in the kernel;
  - the kernel's static clients (`rdc`, the pad's) are used by several threads without a lock;
  - at a program's end a packet number may be given up while its request is still under way
    (`mx__sif_calls_finish`): the IOP's answer then shares a slot with a later one.

- Closed 2026-11-14 by the user's decision (stable enough to build on), with open: the gate's
  "a game from USB, quit, ten times" was not done (a host-driven pad for it exists as a
  patch, not in the kernel); the four SIF items above; "no thread to run" in `ksched_pick`
  under memory pressure (seen once); a swap file that once named the program's ELF
  (reported by a Quake 3 run on the SCPH-90006, not reproduced).

### Step 4: a process table

Today a process is a place in a stack: one program in front, at most two waiting for it
(`MAX_PARK`) and two beside (`MAX_SIDES`). The kernel's state of a program is the `.data` and
`.bss` of the object files `resident.ld` lists, copied word by word at each switch (3272
bytes). A process beside that ends or crashes ends the program in front. The shell and the
host link's service are known to the kernel by their paths.

- One table of processes (8 to start with). An entry has what is the process's: its address
  space (ASID, VM space), its state (running, held), its threads, semaphores, handlers,
  files, sockets, sound, ports, timers, its first thread's stack and its exit status. The
  kernel's state of a process is in its entry, reached through one pointer to the current
  one: nothing is copied at a switch.
- "In front" is a role the kernel gives to one process and can move to another and back (step
  5 needs that for the shell over a game), not the top of a stack. A process that starts
  another chooses to wait for it or to go on beside it, as now.
- Every process can end or crash alone. What it leaves is cleaned up by its owner tag (files,
  sockets, sound, IOP memory), not by address ranges (`program_memory`: 1 MiB and up), fixed
  file numbers (3 to 31) or "close all".
- The VM's own parts (its lock, the swap file's semaphore, the pager and writer threads, the
  tables) are made by the kernel at its boot, not by the first program that turns the VM on
  and handed on at its end.
- The shell and the services are roles from the card's configuration (`SERVICES.CFG`, and
  the shell's path beside it), not paths in the kernel's code: the shell is the process the
  kernel brings in front at the home button and when the program in front ends.
- Tests: the `k3x` and `k4x` tests as they are; new ones for a service that ends or crashes
  beside a running program, and for three processes that take turns in front.
- Order of work (2026-11-14), each part on PCSX2 and then the PS2 before the next:
  - 4a: one table (`kproc.c`): the park slots (`exec.c`) and the sides (`kproc.c`) become
    entries of it, with their role (front, waits, beside, service), parent and exit status;
    the stack order kept for now. No change of behaviour: the tests as they are.
    Begun 2026-11-14: `apps/mxos/ee/ptab.c` (8 entries, kept over the restart): state, the
    service flag, parent, exit status, core, name; `mx_proc_list` reads it. The park slots
    and sides still hold the memory and kernel state. The `k3x`/`k4x` process tests pass on
    PCSX2. The kernel's data is nearly full (about 1 KiB left below its stack, after the
    hang report went from 48 to 40 lines): what later parts keep per process has to come
    out of something else (the 35 KiB of `mxio_frames`, the stacks) or above 1 MiB.
    4b done 2026-11-14: a waiting or beside program's records (exec.c's park slot, end.c's,
    kproc.c's side with its VU0 registers) and the copy of its kernel state are one block
    in its own core heap, reached through MX_PHYS_WIN under any ASID and freed when it is in
    front again; the kernel keeps pointers. 2 KiB of the kernel's data free again. The series
    (`k46_spawnloop` 60 rounds) and Quake on the SCPH-70004, `k31_beside` above a service on
    PCSX2. The stacks (at most two waiting, two beside) are still there: 4c and 4d.
    4c begun 2026-11-14: a process beside ends or crashes alone (kernel.md); `k47_sideend`
    (exit and crash, also above a service) and the process tests pass on PCSX2. Not yet by
    tag: files, sockets, IOP memory.
    4d begun 2026-11-14: kernel version 24, `mx_proc_front` (the one in front paused, the
    other in front, back when that ends); up to six waiting and four beside. `k48_turns`
    (two processes taking turns) and the process tests pass on PCSX2, also above a service.
    Three in turn: `k49_three` (PCSX2 and both PS2s). Kernel version 25 (2026-11-15): the home
    button brings a waiting or beside shell in front (`MX_EVENT_HOME`), `mx_proc_kill` ends a
    paused process; `k50_home` passes on PCSX2 (as the shell, `poll`) and on both PS2s with the
    frame pipeline, the shell and the game each in their own video mode.
    4e begun 2026-11-15: kernel version 26, the shell's path from `SHELL.CFG` and the roles in
    `mx_proc_list` (`MX_PROC_SHELL`, `MX_PROC_SERVICE`); PCSX2. Decided for the VM at the boot
    (user, 2026-11-15): a program without VM that takes all memory (no `MX_CORE_HEAP`) is
    refused, and only MXOS's swap file is used (a program's own swap path is ignored). The VM
    at the boot (`kvm_boot`, `mx__vm_boot`): the process tests and the VM tests pass on PCSX2
    (with a `host:swap.txt`). Devices, notifications and the swap file as a setting (user, 2026-11-15:
    hotplug with a message both ways, the swap file's device a warning, no swap file a warning;
    agreed with MXSHELL): `<mx/dev.h>`, `<mx/notify.h>`, `MX_EVENT_DEVICE/NOTIFY/PAD`; USB
    drives, memory cards in both slots and controllers checked on a SCPH-70004 (`k51_notify`).
  - 4b: the kernel's state of a process in its entry, exchanged per entry rather than front
    and one side (still copied: libmxkern's heaps, threads, pad keep their statics; moving
    those behind a pointer is a maxsdk change of its own, after this step).
  - 4c: a process beside ends or crashes alone: its threads, handlers, files, ports, timers
    and VM space go by its owner tag, the one in front goes on. Test: a service that ends,
    and one that crashes, beside a running program.
  - 4d: "in front" a role moved by the kernel: three processes taking turns in front (the
    test), the home button bringing the shell in front (what step 5 builds on).
  - 4e: the VM's own parts made at the kernel's boot (lock, swap semaphore, writer, pager),
    not by the first program with VM; the shell and services as roles from the card's
    configuration.

### Step 4a: the kernel at the top of memory, the first MiB for paging

Decided 2026-11-16 (user). Two problems, kept apart:
- The kernel has no room: its code fills 0xC0000-0xFF7FF but for 128 bytes, between the
  BIOS below it and the programs above it.
- The BIOS's memory (0x0-0x87FFF) is used only at the first start, and is no one's after.

The kernel is the one thing at a fixed physical address (a program's core is virtual:
`tlb_core_map`), with virtual = physical: its vectors and handlers reach it through kseg0.
So it moves as it is, to the last MiB, and what is below it is one run of frames.

| Range | Use |
|---|---|
| `0x00000-0x07FFF` | the vectors (the first frame is not used) |
| `0x08000-0x1EFFFFF` | the VM's frames: programs' cores (virtual from 0x100000) and pages; one frame at 0xF8000 holds the host's commands |
| `0x1F00000-0x1F7FFFF` | kernel code and constants, read-only for programs (one TLB entry) |
| `0x1F80000-0x1FFFFFF` | kernel data, `.bss`, stacks, the VM's tables, the host's commands (one TLB entry) |

- mxboot is not changed: it runs at 0x1FC0000 and loads an ELF that ends below that. The
  kernel's loaded segments (code, `.data`) end below 0x1FC0000; `.bss`, the stacks and the
  tables above it are in no segment (the kernel clears its own `.bss`).
- Programs stay linked at 0x100000; a core ends below 0x1F00000 (`MX_CORE_HI`), where the
  kernel's first TLB entry starts.

Parts, each tested alone:

1. **The kernel at 0x1F00000, the BIOS as it is.** Done 2026-11-16: the kernel tests pass on PCSX2 and on a
   SCPH-70004 and a SCPH-90006 (k29, k31, k33, k35, k38, k42-k44, k46-k49, k58, k60, k61),
   and a kernel replaces another from memory. Not yet run: a game with a swap file.
   The kernel before this one does not start it from RAM (to it, it is a program in the
   programs' memory), so the first try on a PS2 is mxboot's one-shot, with the service and
   the shell built again beside it (a program built before does not find the kernel: its
   `libmxk` looks for the table below 1 MiB). The frames are 0x100000-0x1EFFFFF, so
   0x88000-0xFFFFF is unused for now. On PCSX2 first, then on the PS2 from RAM (the running
   kernel replaced), then installed through the one-shot. What takes the old address for
   granted:
   - the link: `resident.ld` (code first, then data; `.bss` out of the segment), the
     Makefile's `LOW_LDFLAGS`; `mxkernel-high` goes;
   - the TLB (`tlb.c`): the BIOS's entry 13 (0x80000-0xFFFFF) held the kernel; now two
     entries of its own, in place of the top of the BIOS's entries over main memory;
   - "below 1 MiB is the kernel": `ksys.S` (whose syscall), `ksched.c` (whose handler),
     `sif.c` (a kernel's packet, a program's server), `kirq.c`, `exec.c` (`LOW`,
     `LOADER_LOW`, the kernel over itself), `main.c`'s note check, `vm.c`'s stack check,
     `exception.c`, `start.c` (libmxk's check of the kernel's table: every program is built
     again), `cpu.h`'s `MX_CORE_HI`, the link scripts' length, `frame.c`. One pair of
     symbols for the kernel's range in place of the numbers;
   - the host's commands stay at 0xFF800 for now (mxlink's IOP module writes them there by
     DMA, `PKO_DMA_DEST`): moved in part 3, when that memory becomes frames;
   - `kvm_boot`: the frames' range; the tables' 64 KiB in the kernel's own MiB;
   - `kreplace.h`'s addresses, the cache's index base (`cache.c`), `core-report.py`,
     `symbolize.py`, the docs' memory maps.
2. **No BIOS after the first start.** Done 2026-11-16 (kernel.md): the kernel leaves the BIOS
   before its first restart and replaces another without ExecPS2. With the BIOS's memory
   filled with breaks, nothing was written there on either console (`k62_bios`), so the
   IOP writes nothing below 1 MiB after its reset; 0x80000-0x87FFF is not used either. Open:
   one start on the SCPH-70004 stayed at the IOP's reset (after a game had run and with a
   Bluetooth pad connected), not seen again in four more starts. As planned:
   - The kernel replaced without ExecPS2: `kreplace.S`'s trampoline started by the kernel.
   - Nothing put back for the BIOS: `kirq_off`'s vectors, `mx__sif_dma_give`'s table.
   - What still jumps into the BIOS ends in a crash report: interrupt line 7
     (`kvec_irq_bios`), an unknown syscall (`ksys_orig`), the level 2 vectors at 0x80 and
     0x100.
   - `kvideo.c` reads the board from the BIOS's data at every start: read once, kept
     (`.kept`); its write of `BIOS_HD_CLOCK` goes.
   - The BIOS stays where the kernel needs its SetGsCrt: PCSX2, and a console `kvideo.c`
     does not know. A PCSX2 test build without it (PAL at 60 vblanks) runs the same path.
   - To find out first: whether the IOP writes below 1 MiB after an IOP reset (the BIOS's
     SIF buffer), and what is at 0x80000-0x87FFF.
3. **The first MiB to the frames.** Done 2026-11-16: from 0x8000 where the BIOS is gone
   (991 frames; 990 were there before the kernel moved), from 0x100000 where it stays. The
   host's commands stay at 0xFF800 and their frame is kept out of the pool: moving them into
   the kernel's data would change mxlink's IOP module with the kernel, for 32 KiB. Tested on
   both consoles: `k63_frames` writes and reads every free frame (20 to 27 of them below 1
   MiB), before and after the other kernel tests and IOP resets. Not yet run: a game with a
   swap file, as a soak test.
4. **The kernel's code paged.** Measured 2026-11-16, not started: it is not worth its risk
   for memory, and the room is there without it.
   - The kernel is 225 KiB of code, 18 KiB of constants, 195 KiB of `.bss` and 30 KiB of
     other data, in 1 MiB; about 250 KiB of the code's half and 220 KiB of the data's are free.
   - What must stay resident (it runs while a page fault cannot be served: the vectors and
     refill, interrupt handlers, the scheduler, code with EXL set, the VM, the swap file's path
     through SIF and mxio, what holds the VM's or the file lock, the crash report and the
     console) is about 130 KiB of the code: `vm.c` 36, `sif.c` and `sifdma.c` 30, the
     scheduler, interrupts and processes 22, the console, printf and the crash report 13, the
     pad 11, the rest in small pieces.
   - What could be paged is about 80 KiB of code and 10 KiB of constants (the loader, the
     command thread, the devices, settings, video, network and time, the home menu): 3 frames
     of 991. Without a swap file `.bss` cannot leave, and that is the larger part: `sif.c` 49
     KiB, `vm.c` 29, the scheduler 24, the loader and the command thread 18 each, the home
     menu 11 (it goes with step 5).
   - Against that: a region of the kernel's own in every address space, a second table in
     the refill, the file its pages come from that can go or change (the card pulled, the
     kernel's ELF written over at an install, a kernel tried from host:), a test mode that
     drops its pages all the time to find a fault taken where none may be, and boot code that
     cannot be paged (no files yet).
   - If the kernel grows past its MiB: first what runs once (the boot's code, given up after
     it and loaded again for a restart), then what is a program's business moved out of the
     kernel (the home menu to the shell, step 5), then paging.

### Step 5: graphics and sound have an owner, and home is the shell

Today nothing owns the graphics hardware: every program writes the GS, GIF, VIF and VU1
itself, the end of any program resets all of them (`units_off`), and only VU0's registers
are switched between processes. The home menu is the kernel's own (step 1d), drawn by the
CPU on read circuit 1 over the program's picture.

- **The owner** is the process in front: GS memory, the GS's drawing registers, GIF, VIF0,
  VIF1, VU1, the scratchpad's and the graphics' DMA channels. A process that is not in front
  does not touch them: `libmxk`'s frame calls wait until it is in front again. Services stay
  text only (decided 2026-11-09). The units are reset at a process's end only when it is the
  owner. The display's registers and the video mode stay the kernel's, set for the owner.
- **Sound** belongs to the process in front as the graphics do (user, 2026-11-13): the SPU2's
  voices, its stream and its memory. It is handed over with the graphics path: the old
  owner's voices and stream are stopped, the new owner plays what it likes, and the old one
  loads its samples again and starts its stream again when it is back.
- **The video mode.** The shell has a resolution setting (kept by the kernel with the pad's
  settings): the system's video mode. It is also the most a game gets. A game asks for
  "auto" and gets the system's mode; a game that cannot draw in it gets the highest mode it
  can that is not above it. So the shell and a game are in the same mode as a rule and the
  television sees no change at home; after a fallback the mode changes at home and back.
- **The hand-over**, done by the kernel when the front changes while the old owner lives:
  1. The owner is asked to stop at its next frame boundary (`mx_frame_begin`, as step 1c:
     the GS idle, its transfers done). One that does not come within a second is not paused;
     the combination held for 2 s ends it, as now. Before it stops it is told, so it can
     read back what only GS memory holds (below).
  2. The kernel holds its threads, stops its sound stream, and keeps what the program cannot
     make again: its display registers and video mode (the kernel's copy), VU0's registers
     and memory.
  3. Its displayed picture stays where it is in GS memory: the pages DISPFB names (known to
     the kernel: base, width, format, the DISPLAY rectangle). Nobody writes these pages
     until the owner has shown a new frame. Everything else in GS memory, VU1's memory, the
     GIF's and VIFs' state belong to the new owner from here on, and are lost for the old.
  4. The new owner is told (an event) and gets the description of the kept picture.
  5. Back the same way. The old owner goes on in `mx_frame_begin` with "graphics lost":
     maxsdk sets the GS's drawing state up again, loads VU1's programs again and empties its
     texture cache, and the program is told for what it keeps in GS memory itself. It draws
     its next frame into its other buffer and flips: until then the kept picture is on the
     screen.
- **What can be loaded again, and what cannot.** Textures are no problem: maxsdk's texture
  cache (`<mx/vcache.h>`) treats GS memory as a cache that may lose any entry, and libgl
  keeps every texture's levels in main memory in the GS's format (`struct tex`'s `m`), also
  those made by `glTexSubImage2D` and `glCopyTexSubImage2D`. They are sent again as they are
  used. Lost for good is only what the GS itself drew and nobody read back: a render target
  that is kept over frames. Today that is the PS1 emulator's video memory (`apps/pcsx`,
  gpu_gs: the PS1's 1024 x 512 buffer is drawn in GS memory, and only the tiles the PS1's
  CPU asked for are in main memory). Such a program reads its buffer back when it is told of
  the hand-over (step 1 above; gpu_gs has the code: `renderer_sync_vram`) and uploads it when
  it is back. Depth buffers and a frame's own targets (supersampling) are drawn anew each
  frame.
- **Home.** At the home combination the kernel hands the graphics path to the shell and gives
  it the pad. The shell has every resource then, as when no game runs. It draws its home
  screen: the kept picture as a texture in place (TBP0 = FBP x 32: no copy), smaller and
  turned aside, and its menu beside it (resume, quit, the pad's and the resolution's
  settings, the services, whatever the shell offers). It draws in the system's video mode,
  which as a rule is the game's too.
- **Resume.** The shell lets the picture grow back to the full screen; its last frame shows
  the kept picture one to one. The kernel then puts the game's display registers back (the
  same pages: nothing changes on the screen) and hands the graphics path over. The game
  loads its GS memory and takes over at its first flip, without a visible step.
- **Quit** from the home screen: the kernel ends the game, the shell stays in front.
- What goes: the kernel's menu (`apps/mxos/ee/home.c`), its GS memory lent by the program
  (`ee/src/gs/home.c`) and the overlay on circuit 1. The pad's settings are changed in the
  shell; the kernel keeps applying them.
- GS memory (512 pages): a kept picture of 640 x 448 is 140 pages as CT32, 70 as CT16; the
  shell has the other 372 or more.
- Changed 2026-11-16 (user, with the video settings): at home the screen is black at once and
  the game's whole picture is read back into memory, which the shell copies into a buffer of
  its own; the small view on the home screen is made from that, and "Screenshot" saves it.
  So the picture does not stay in GS memory as a texture, and the shell has all of GS
  memory. The kernel's and the library's side of it is kernel version 32 (kernel.md,
  2026-11-16); the shell's side is MXSHELL's.
- Sub-steps, each on the PS2 with a television:
  - 5a: the owner, the reset only at the owner's end, frame calls of the others wait; the
    system's video mode and "auto" for games.
    State 2026-11-16: a process beside ends without the reset (since 4c); frame calls of a
    process that is not in front wait (kernel version 33, `k65_frontwait`); the system's video
    mode and what a game may take are the video settings (kernel version 31,
    `<mx/screen.h>`). Open: a program that sets a mode it may not take is not refused, and
    one that writes the GS without the frame pipeline is not held.
  - 5b: the hand-over and "graphics lost" in maxsdk and libgl. State 2026-11-16: maxsdk's part
    is kernel version 34 (kernel.md): the stream, the GS's counts, the microprograms and the
    texture cache are taken up again at the next frame boundary, tested with a child that
    was in front (`k66_lost`). Open: libgl's own function (`mx_frame_on_lost`), hires mode,
    the test over the home button with a shell that draws.
    As planned: Test: a program in front hands
    over to a second one that overwrites all GS memory but the kept picture, and VU1; back,
    its next frames are the same as without the hand-over.
  - 5c: the shell's home screen with the kept picture; the kernel's menu removed.
  - 5d: the picture's way in and back out, and the game taking over at its flip.
- A kept picture that leaves the shell too little GS memory (a supersampled frame) is made
  smaller by a GS draw at the hand-over (user, 2026-11-13); the game's first frame after the
  resume then replaces a picture that is less sharp.
- Open: the order of the video modes for "not above the system's" (interlaced, progressive,
  720p, 1080i; 50 and 60 Hz), and what a game gets that knows only modes above it.

### Step 6: all of main memory for the program in front

Decided 2026-11-17 (user): a program chooses itself what of it is resident and fast (core
sections, pinned heaps, files mapped resident: kernel version 36, kernel.md) and what is paged;
what it chose resident stays so while it is in front, and can leave like all else once it is
not. So this step also covers core and pinned memory of a process that is not in front: its
frames stay where they are while there is room, the LRU may take them, and they are put back
in place when it is in front again.

The plan is the address space plan's phase 4 (above, in step 2): 4c, the core gone, and 4d,
the background shrinks. With both, a process that is not in front keeps only buffers in a
transfer; it has no interrupt handlers of its own (part 4 below), and all of it leaves
through the one LRU when the game needs the frames. No call hands main memory over (user, 2026-11-13).

- Today, beside a game: the waiting shell keeps a core of 2 MiB, the host link's service 1
  MiB, the kernel 478 KiB below 1 MiB.
- Decided 2026-11-17 (user): the core of a process that is not in front becomes ordinary
  pages the pager may take, and is joined into large pages again when it is in front; with
  page sizes chosen as they fit. The parts, in order:
  1. A core at its true size, covered by the largest pages that fit and an entry with one
     half at its end (done, kernel.md: "a core is no longer whole MiBs").
  2. The core laid out in two parts, by the link script. No change in what runs yet; the
     kernel knows the border and counts both parts for each process.
     - The interrupt part: the code and data of the drawing handlers (below), and what a
       thread touches with interrupts off. `MX_IRQ_FN`, `MX_IRQ_DATA`, `MX_IRQ_BSS`; the
       link's check (`tools/pinned-check.py`) refuses code that runs with interrupts off
       outside it.
     - The fast part, from a 32 KiB border: what is in the core for its speed only, and the
       core heap. `MX_FAST_FN`, `MX_FAST_DATA`, `MX_FAST_BSS`, `MX_FAST_OBJS`,
       `MX_FAST_TEXT_OBJS` (the names `MX_CORE_*` go).
  3. A frame allocator by page size (done, 2026-11-17): runs of frames (a core, pinned memory)
     came from the top already (`pin_run`, aligned to the largest page); single frames now come
     from the bottom (`frame_take`, a hint at the lowest free frame), so a run finds fewer
     pages in its way. The kernel's "VM pool" line counts the pages moved out of a run's way
     ("moved"). `tests/ps2/k71_framerun.c` (850 pages of a child that ended, then 700 pages
     and 4 MiB pinned of another): 70 pages moved with frames taken round the pool, 0 from
     the bottom (SCPH-70004). The VM's refill needs nothing for an entry with an invalid
     half: such an entry is only a core's last one, whose invalid half is no VM page (a
     touch there is a crash report), and the split fast part (part 5) is pairs of 32 KiB.
  4. Interrupts by one rule (decided 2026-11-17, user): only the process in front gets
     interrupts itself, and only those of drawing; all else comes through the kernel.
     Done (kernel version 39, kernel.md): the kernel's filter, the session's lost
     functions (`mx_draw_open`), beam racing paused at a handover and started again after,
     the DMA queues finished on a loss, the parent's video mode at a child's end. Left as it
     is (user, 2026-11-17): a program that does not come to a frame boundary keeps the
     graphics, and the home button ends it after 2 s; the kernel taking them by force would
     pause its threads wherever they are, a kernel lock held among them. The timers are
     left too.
     - Drawing is a session (`<mx/draw.h>`, a working name): a program asks for the drawing
       hardware, registers its handlers in the session, and names a function for "lost" and
       one for "back". In a session: the GS, GIF and VIF interrupts, the DMA channels'
       ends, the vblank as the moment a picture is shown, the IPU, the timer a program may
       claim (hires), and the scratchpad, whose contents go with the front.
     - Losing the front: the kernel waits for the program to end its frame (as now), for a
       limited time; then it stops the channels itself and the program is told all is lost.
       A program that hangs does not hold the home button.
     - Timers (`mx_timer_add`) are no interrupt of a program: the kernel offers sleeping
       and waits with a time limit, and libmxk runs a timer's function in a thread. One
       service more: where a thread is (for a program's watchdog, in place of
       `mx_timer_epc`). The vblank as a clock (frames counted, `mx_frame_begin` woken) is
       the kernel's for every process.
     - Showing a picture stays a handler of the process in front. The kernel showing it
       (a program says "show this buffer at the next vblank") is a possible later step;
       hires mode shows by a timer inside the frame and keeps its own handler either way.
  5. Rewritten 2026-11-28 (user: as Linux and a game OS do it, and no more complex than
     needed): a pin is a flag of a page that holds only while its process is in front. The
     core's addresses get tables in the process's space, 32 KiB pages on the frames they have.
     When the process leaves the front, the pins of its core and pinned heaps stop holding
     (nothing moved, nothing copied); the one LRU takes the frames only when the program in
     front needs them (`pin_run`/`vacate` already move pages out of a run's way, to free
     frames or the swap file). When it comes in front again (the command thread, which can
     wait), each page that left comes back to its own frame (what is there now goes
     elsewhere), the pins hold again and its large entries are the same as before
     (`tlb_core_map`). No joining into a new run. Buffers of an IOP transfer stay pinned
     while it runs, as any page.
  6. Rewritten 2026-11-28: no pager thread and no "wake set". A slow fault runs on the
     faulting thread's own stack (a VM stack is refused already), as Linux's runs on a
     kernel stack that is always there: so a process's thread stacks stay resident beside,
     and the rest of it is paged like any memory. The kernel's copy of a side's state goes to
     kernel memory (its `__proc_*`, about 4 KiB, not all of the program data, 87 KiB), so a
     switch touches nothing that can be out: done 2026-11-28 (kernel.md, "Also under version
     52"), with the side's record (ASID, VU0 registers). The host link's main stack is 16 KiB;
     the shell's (128 KiB, libgl on its main thread) is to be measured before it shrinks. A thread beside that wakes (a host command, the
     home button) faults its pages in, as on Linux. Without a swap file nothing more: only
     clean pages leave.
  7. Regions a program names beside its core (sections at a page size's multiple, a heap, a
     mapped file), through the same.
  8. Only if a program then still refills much in spread data: joining what the refill count
     calls hot.
- The count is there (kernel version 37, `mx_proc_memory`, `k69_procmem`; also in the kernel's
  log at each program's start). Measured 2026-11-17 on a SCPH-90006, a test program beside
  its child, of 991 frames: the kernel 5 frames in the pool (and its own MiB), the host
  link's service 32 of core and 8 pinned, the waiting program 32 of core: 72 frames (2.3
  MiB) held by what is not in front. The shell beside a game is to be read from the log.
- Measured 2026-11-27 on a SCPH-90006, the shell (MXSHELL2, 1080i) beside Quake 3 PS2 and the
  host link's service below it (kernel 51; the kernel's log at the start and a debug dump of
  the parked programs' handler slots):
  | | core | of it fast | pinned | paged | INTC handlers | DMAC handlers | threads |
  |---|---|---|---|---|---|---|---|
  | MXSHELL | 36 frames | 24 | 20 | 36 | GS, VBON, TIM0 (hires) | VIF1 | 2 |
  | MXLINK  | 16 frames | 0  | 0  | 1  | none | none | 4 |
  | kernel  | 32 frames | -  | 3  | 0  | | | |
  The shell and the service hold 2.25 MiB (72 frames) and 4 of the 8 core TLB entries (13-20;
  the shell 3, the service 1). The shell's handlers stay registered beside the game: the kernel
  filters the drawing ones (part 4) and its hires timer is stopped (`mx__hires_pause`), but they
  are its. The service has none.
- What that costs now: the core TLB entries are a limit, not a reservation (unused ones are the
  VM's), but the program in front gets only those the processes beside leave: 4. Quake 3 PS2
  1.1.2's core of 6 MiB needs 5 (two of 256 KiB up to 0x200000, then 1 MiB pairs; 4 entries
  cover 5 MiB at most), so the shell's launch is refused ("no memory for its core"; before
  2026-11-27 the kernel planned for 8 and hung). With parts 5 and 6, a process beside holds no
  core entries and no pinned frames: the one in front gets all 8 entries and its 2.25 MiB.
  First steps for that (user, 2026-11-27: the background holds as little as it can; only the
  kernel and the program in front keep entries and locked memory; DMA needs no TLB entry, only
  what runs at interrupt level does):
  - A process beside registers no handlers of its own: the shell's GS, VBON, TIM0 and VIF1 go
    out when it leaves the front (as for a waiting one, `end_park`), back when it returns.
  - Its pinned heaps (the shell's 640 KiB: libgl's uploads and packets) are given back at the
    handover and taken again at `mx__frame_lost`, which uploads what was in GS memory anyway.
  - Its core as pages (parts 5, 6): no fixed TLB entries beside; a thread that runs there
    refills from the core's table like any page (the frames are not moved while there is room,
    so a refill reads nothing).
    The entries are done (2026-11-27, kernel.md, "part 5, its first half"): a side's core is
    reached by 32 KiB refills from the VM's ring, which leave the TLB when the kernel switches
    away from it; the program in front has all 8 core entries. The fast part's frames to the
    pager (part 5's second half): done 2026-11-28, kernel version 53 (kernel.md): split into
    pages when it leaves the front, whole again in its own frames when it is back. Beside
    k69's child the processes not in front hold 15 frames resident (were 36), its interrupt
    part each. The interrupt part leaving (part 6) is not done: every DMA into a program would
    have to pin its pages (user, 2026-11-28: first the fast part).
- What wakes those beside (kernel version 52, 2026-11-28): the host link's service read the
  log (every piece of every process's output) and got every hint; it ran 48 times beside k69's
  child in about 1.5 s (SCPH-90006). With `mx_proc_event_mask` (the service: none, the shell:
  DEVICE, NOTIFY, SETTING) and no log reader: 0 times (PCSX2, and SCPH-90006 with kernel 52 and
  the new service on its card). The kernel's log says per
  process "ran N times" beside. `k69_procmem` takes all the pinned memory it can in front: 27648
  KiB with the service and k69's parent beside (SCPH-90006, 991 frames).
- A test that says, with a game in front, how many frames each other process and the kernel
  keep pinned. The number is written down with each step; the aim is the kernel's memory and
  a few pages for each process.
- Open: without a swap file only pages with a copy in a file (code, constants) can leave.
  What the shell does then (builds its data again when it comes back, or ends and is started
  again) is to decide.

### Step 7: as fast as alone

- The test, on the PS2: a game's timedemo (Quake first) under the whole OS (the shell
  waiting, the services beside) against the same game alone (no shell, no service).
  At most 4 % slower; the aim is the smallest difference that can be reached.
- Measured first right after step 3, as the starting point, and again with each later step.
- Where to look: the TLB's refills (Quake's timedemo: 1.02 M, about 610 ms), the services'
  threads, the interrupt path with handlers of several processes, the state copied at a
  process switch (gone with step 4).
- The decision of 2026-11-12 (all code is paged, also in front; refills are measured, not
  avoided by pinning) stands while the 4 % holds. If paging alone costs more: larger pages or
  resident code for the program in front, decided with the numbers.

### Step 8: open, not planned now

- **Protection.** A program runs in user mode, but so does the kernel's code it calls
  through the table: the kernel's data (0x88000-0xBFFFF) is writable by programs, all of
  main memory is through `MX_PHYS_WIN`, and COP0 can be used. A program's wild store can
  damage the kernel. A real boundary means a system call for every service and the kernel's
  memory out of the programs' reach, and costs speed in calls that are frequent. Decided
  2026-11-13 (user): not now; looked at again after step 7, with its numbers.
- **The kernel and the SDK are one body of code.** Nine of maxsdk's files are built twice
  (kernel side, program side), ten of its sources are the kernel's only (`vm.c`, `sifdma.c`,
  `exception.c`, ...), and what is a program's state in the kernel is chosen by object file
  name in `resident.ld`. Step 4 ends the last; where the kernel's sources live is to decide.

### Step 9: every process the same

Decided 2026-11-30 (user): processes as in an OS like Linux. A service, a converter in the
background, the shell and a game are the same kind of process. The only difference is that one
of them holds the front. The front has video and the GS, sound, the pads, interrupt handlers
and pinned memory. The others have none of these and can, in principle, be swapped out
entirely.

**Today (2026-11-30).** The kernel has a separate path for each kind of process:
- **The lists.** Four lists hold a process's state, and none of them is the whole truth: `ptab.c`
  (a ledger), `exec.c`'s `parks[6]` stack, `end.c`'s `parked_at`, and `kproc.c`'s `sides[4]`. A
  process's parent is the top of the stack, and END goes there.
- **Starting.** Every start goes in front.
  - A waiting program without VM is not possible above another one: the kernel restarts
    instead.
  - Only the program in front, or one that waits, can be killed. The service can never be
    killed, paused or brought in front.
  - The service's spawn, the shell flag (`shell`, `next_shell`, `no_shell`), INIT.ELF and the
    end marker each have their own code.
- **Memory.** A core without VM is a physical run under the parked ones. A process that is not
  in front keeps its interrupt part, its stacks and its pinned heaps, and a parked one keeps
  its whole copy of the kernel's state (about 87 KiB) in its core.
- **Restarts.** `restart()` ends every process, the service too. It follows a change of the
  IOP, a program that takes all memory, and the service killing the shell.

**The decisions:**
- **Two properties per process.** In front or not, and running or paused. "Service", "shell"
  and "converter" are roles: a setting for what starts at boot, and who gets the home button.
  They are not states in the kernel.
- **A process in the background keeps running beside a game, at low priority.** It gets the
  time the game leaves, and its memory goes through the one LRU.
- **Sound is the front's only.** Media's music stops when another program comes in front.
- **Every MXOS program has VM**, the host link's app too. Cores at physical runs without VM go.
- **The kernel manages the IOP.** Programs do not reset it and do not load modules of their own:
  the kernel loads those they need. No program's end needs `restart()` any more.

**The parts, each tested and committed on its own:**
1. **One table of processes.** `ptab` becomes a set, not a stack, and holds the rest: the
   state, the space, the core, the `__proc` state in the kernel's memory (the 87 KiB copy goes),
   and VU0. `parks`, `sides` and `parked_at` go. Behaviour does not change.
   - 2026-11-30, first half: each process's record (park slot, end.c's part, VU0, a packed
     copy of its kernel state, 4.3 KiB in place of 87 KiB) in the kernel's memory, a pool of 6
     (kernel.md, "Since 2026-11-30"); a side's state is that copy's first part. The core's
     split keeps only the thread stacks.
   - Second half, the same day: exec.c's list of records is the only one (end.c's `parked_at`
     and kproc.c's `sides`/`side_mem` gone). Its order is still a stack (the parent is the top):
     part 2 replaces it with the front history. `ptab` keeps the ledger (state, exit status).
2. **The same end for every process.** Done 2026-11-30 as kernel version 55 (kernel.md); the
   service is not brought in front yet (it has no VM until part 4).
   - Kill, end and crash work for any process.
   - `mx_proc_front(id)` works for any process that is not paused.
   - Who comes in front after an end follows a front history (the process that gave the
     front, else the shell), not the stack.
   - An END event goes to the process's parent by id.
3. **The front is claimed; a manager in user space decides (as Linux's DRM master and
   logind).** Decided 2026-12-01 (user, option 3). Done before it: zombies (kernel version 56,
   kernel.md), a full table refusing a start, starts only from the front.
   - What Linux does. The kernel has no foreground: one process at a time is DRM master (the
     picture) and input devices can be taken away (`EVIOCREVOKE`); who gets them is a user-space
     process's policy (systemd-logind between sessions, the compositor within one; on Android
     the activity manager), which tells the processes (PauseDevice/ResumeDevice, onPause). Every
     process starts without them; one that loses them goes on running unless user space stops it
     (SIGSTOP). Without logind or a compositor a program opens the screen itself, and when no one
     has it the kernel's console (fbcon) shows.
   - MXOS the same way. The kernel only keeps who owns the front (the GS and the picture, sound,
     pads, pinned memory and the core as large TLB pages), makes the switch, and tells. Calls:
     - claim the front: granted when it is free, or when the manager gave it to the caller;
     - release it;
     - (manager only) give it to process X, take it back;
     - become the manager (one at a time; it ends with its process).
     The end of the owner frees the front and tells the manager (`MX_EVENT_END` already). The
     home button is an event to the manager (`MX_EVENT_HOME`), no longer the kernel's switch.
   - Without a manager (no MXSHELL: a host's run, INIT/RC.SH, another loader) a claim of a free
     front is granted: a game started so opens the screen and has it, and frees it at its end.
     When no one has the front the kernel's text screen shows (as fbcon). The home button does
     nothing then; the kernel's pad combination that ends a program stays. Standalone programs
     (libmx) do not use the kernel and are not affected.
   - A start never gives the front: `mx_proc_spawn` starts a process beside, all the same (no
     background flag). The shell spawns a game, then gives it the front; a converter it does not.
     libgl's and maxsdk's frame pipeline claim the front when they open the screen, so a program
     only needs a rebuild; one that never draws never claims it.
   - Stopping a process (its threads held, as paused today) is its own call, apart from the
     front (Linux's SIGSTOP/SIGCONT): the manager decides whether a game that loses the front
     stops or goes on.
   - Priorities: the owner's threads above every other process's (the others as SCHED_IDLE
     against real time); the kernel's own threads above all. A game that sleeps until its vsync
     leaves the rest of each frame to the others; one that never sleeps starves them, as Linux's
     real-time.
   - What goes from the kernel: the front history (`ptab_giver`, `exec_park_next`), the
     service's own spawn path and exceptions (MXLINK becomes an ordinary process, and the
     manager for a host's run when no shell is one), "the shell waits/stays" special cases.
     What stays: the switch itself (`core_join`/`core_split`, pinning, the picture's handover),
     the home button as an event.
   - Steps, each a kernel version with kernel.md and mx-os.md, tested on PCSX2 and both PS2s:
     a. Priorities: threads of processes not in front strictly below the front's (alone it
        already helps every case; step 7's timedemo with MXLINK and the shell beside). Done
        2026-12-01 as kernel version 57.
     b. Spawn without the front, and claim/release/give/take/manager calls (`<mx/proc.h>`), with
        today's behaviour kept by the kernel as the default manager until c. In three parts:
        b1 the front given, the giver going on beside (kernel version 58, `mx_front_give`, done
        2026-12-01); b2 a spawn in the background (started in front, the front back to the
        starter before its main: kernel version 59, `mx_proc_spawn_bg`, done 2026-12-01;
        loading straight into the background later); b3 the manager and the rules (claim,
        release, take: kernel version 60, done 2026-12-01).
     c. libgl and the frame pipeline claim; MXSHELL becomes the manager (the MXSHELL session's
        part: give a game the front, take it at the home button, stop or not); MXLINK the
        manager for a host's run; the kernel's front history and service exceptions go. In
        three parts:
        c1 the front free (kernel version 61, done 2026-12-02): no front history; an end gives
           the front to the program's starter if it is still there (until c3's manager; today's
           shell sets up its graphics before its next frame and waited black for interrupts),
           else leaves it free (the text screen) and any process may claim it; the frame and sound
           code of one beside claims it there (`front_wait`), so today's shell gets it back after
           its game without a rebuild; starters go on beside (no pause), `mx_loader_launch*`
           claim the front back after their wait; a release without a manager frees it.
        c2 MXLINK an ordinary process (kernel version 62, done 2026-12-02): a service is a role
           from the boot's configuration; the kernel starts it in the background and the boot
           goes on by itself; its starts are ordinary ones (it claims the free front);
           proc_service is information only. MXLINK as the manager for host runs moved to c3:
           while a spawn gives its program the front, no manager is needed for them.
        c3a a start never gives the front (kernel version 63, done 2026-12-03): `mx_proc_spawn`
           starts beside; a program claims the front when it opens the screen (maxsdk's
           `crt()`), from an ancestor without a manager; `mx_loader_launch*` give it; the host
           link gives its runs the front.
        c3b the home button the manager's (kernel version 64, done 2026-12-03): with a manager
           the kernel sends it MX_EVENT_HOME and switches nothing; the game waits at its frame
           boundary until the manager takes the front and gives it back. The host link's
           threads rank with the front's (it sleeps but for the host's packets: a shell menu
           that never waits starved it). Without a manager the kernel's switch to the shell
           stays until MXSHELL is the manager.
        c3 the manager in charge: libgl and the frame pipeline claim explicitly when they open
           the screen; `mx_proc_spawn` starts beside; MXLINK the manager for host runs; the home button an event to the manager
           (the kernel's switch to the shell goes); MXSHELL the manager (with the MXSHELL
           session).
     d. Stop/continue apart from the front.
   - Progress of a background process (the games' converters, game.ini `setup=`) goes to the
     shell as messages on a port of the shell's (`<mx/msg.h>`), not through the kernel (as
     desktops do over D-Bus): the shell shows it (a toast, its history), a cancel goes back the
     same way.

Decided 2026-11-30 (user): closer to a real OS such as Linux is always good, as long as it costs
the program in front no speed. Where MXOS differs from Linux, that is the reason: the front (its
graphics, sound, pads and pinned memory) is the kernel's, where Linux leaves it to the compositor,
the terminal's job control or Android's activity manager.
4. **Memory.** When a process leaves the front, its interrupt part and pinned heaps become
   pageable too, as the fast part is since step 6. A paused process can then leave entirely. A
   running one keeps only the stacks of its threads, because a slow fault runs on the thread's
   own stack. `MX_CORE_HEAP` cores without VM go.
5. **The kernel's threads in the kernel's space.** The command thread and the VM's vblank run in
   the front's space now: they get the kernel's own space.
6. **The IOP is the kernel's.** There is no `.iop_reset` for programs. Modules are loaded
   through the kernel, by name, kept loaded and shared. The restart paths for a changed IOP go.

Each part updates kernel.md and mx-os.md, and step 7's timedemo is run after parts 3 and 4 (a
process in the background beside a game).

### Step 10: the screen is the OS's

Decided 2026-12-07 (user): the display is managed by the OS, as Linux does with DRM/KMS, GBM and
EGL, with a small part of GS memory for the OS's own notifications (a pad plugged in, a battery
low). The OS sets the video mode; programs use it (or another mode the OS offers) and do not
change it; going from the shell to a game in the same mode shows no change of mode and no
stripes.

**Today (kernel 64).** The kernel writes the CRTC timing (`kvideo.c`) and keeps each process's
display registers (`gs_display`). A program's start resets the GS and writes the timing again,
also when the mode is the same, and turns the display on before its first picture: the
television syncs again and shows stripes for a frame. At every program's end the kernel's
console sets the mode up again (`con_init` → `mx_gs_init_video`, a GS reset and the timing) and
shows itself, also when the shell takes the front back at once. Circuit 1 is the home menu's
(lent pages, `ee/src/gs/home.c`, kept from step 1) and `mx_gs_smooth`'s.

**As Linux does it.** Only the master (the compositor) sets a mode; a mode set to the mode
already there is no change (no resync). A client shows a buffer by a page flip: nothing is on
the screen before its first flip. The console (fbcon) shows only while no master has the
screen. Planes: the hardware puts a cursor or overlay over the main picture, set apart from it.

**The design (option D with a fixed reservation, option 1).**
1. **Mode.** The kernel writes the timing only when it is not the one the television has
   (`video_set`, kernel 65). A program does not reset the GS for a mode: libmxk's own reset and
   SMODE2 go.
2. **Present.** After a start and after each change of front the display stays off (PMODE's
   circuits off) until the front's first picture: a change of DISPFB (a flip), or
   `MX_DISP_SHOW` for a picture without a flip (one buffer: the debug screen, beam racing,
   hires). Every program is built against this kernel (no fallback for older ones: they stay
   black).
3. **The console as fbcon.** The kernel's console draws only while no process has the screen:
   at a program's end the front goes to its parent (the shell) without a GS reset or a mode
   write, and the console is not shown. It is shown when nothing comes to the front (no shell,
   a host run, a crash), in the mode the television has.
4. **Planes.** Read circuit 2 is the front program's, read circuit 1 the OS's. A program does
   not set circuit 1 (the kernel masks EN1 and DISPFB1/DISPLAY1 out of `gs_display`).
   Circuit 1 shows only its own rectangle (DISPLAY1), blended by its own alpha (PMODE MMOD=0,
   SLBG=0); outside it OUT2 is shown as it is (the GS manual 5.2.3 says this for circuit 2's
   alpha; checked on the PS2 first).
   - `mx_gs_smooth` (circuit 1 over circuit 2, half a pixel off; only `apps/model` uses it)
     is turned off by the kernel while a notification is on, and on again after it.
   - The home menu's lent pages and its overlay on circuit 1 go (step 5 had already planned
     this); home is the shell's.
5. **GS memory: a fixed reservation.** The top of GS memory belongs to the OS: 8 pages
   (64 KiB, pages 504-511) at most, 2 pages (16 KiB) if 10b shows that a program needs them.
   `mx_vram_reset` marks them with an owner of their own (`MX_VRAM_OS`, in place of
   `MX_VRAM_KERNEL`); render targets, `mx_vram_alloc_at`, hires and the texture cache's ring
   never get them. A program sees 504 pages in place of 512. No allocator in the kernel: the
   kernel hands out the rest at once, and libmxk divides it as now (per buffer in the kernel
   would cost nothing in time, but would fragment and gives nothing back at a change of front).
   - What fits: 256 × 64 in CT32 (8 pages, alpha per pixel for soft edges), or 256 × 32 in CT16
     (2 pages, alpha 0 or 1). Circuit 1's MAGH/MAGV make it larger on the screen, DISPLAY1
     places it.
6. **The notification's picture.** The shell (it has the design: toasts) draws the picture on
   the EE into a small buffer of its memory and gives it to the kernel with a place and a time
   (`mx_notify_show`, a kernel call; a port message is not needed). The shell does not draw on
   the GS while a game is in front.
   - The upload: at the front program's next frame boundary libmxk's frame pipeline sees the
     kernel's flag (one word read, no call when nothing is pending) and calls the kernel. The
     kernel then sends the picture to the OS's pages by an IMAGE transfer (PATH3) while the
     GIF is idle, and turns circuit 1 on. The program's drawing state is not touched: only
     BITBLTBUF, TRXPOS, TRXREG and TRXDIR change, which every upload of libmxk sets itself.
   - A program without the frame pipeline (one buffer, beam racing) gets the upload from its
     `MX_DISP_SHOW` or from the vblank of the kernel when it is between frames; that is
     decided in 10c.
   - The kernel turns circuit 1 off when the time is over. One picture at a time; a new one
     replaces it.

**Sub-steps, each on the PS2 with a television (the .11).**
- 10a: mode and present (points 1-3): kernel 65 as built and tried from RAM on 2026-12-07
  (shell, Quake 1 and 2 without a change of mode), with the console fixed (point 3), kernel.md
  and mx-os.md. All programs on the cards and sticks rebuilt.
- 10b: the reservation (point 5): measure the GS memory of the largest users first (Quake 3 at
  1080i, hires, PCSX's 1024 × 512, the shell at 1080i); `MX_VRAM_OS`, the masks of point 4.
- 10c: the notification (point 6) with a test program that shows one over a running game;
  `mx_gs_smooth` off while it is on.
- 10d: the shell's side (MXSHELL session): a pad plugged in, a battery low, a background job
  done, as notifications over a game.

State 2026-12-07: built as kernel version 65 (kernel.md). 10a: as planned; the console is hidden
at a program's end and drawn only when nothing comes to the front (with a manager the display
stays off until the next picture). 10b: 8 pages (504-511); beam racing at 1080i and 720p (CT16)
ends near page 450, render targets start at 0, the texture cache takes what is free. 10c: the
picture stays in the caller's pinned memory, read by DMA (a 64 KiB copy in the kernel's .bss
left its heap too small: the IOP's start hung); a program without the frame pipeline shows none
(the notice waits for one that has it, however long). The kernel's home menu is gone. Tests:
`k107_osd` (PCSX2), `k108_osdtv` (the .11: 61 frames a second with and without notices). 10d:
MXSHELL's `notes_over_game` (toast.c). On the .11 the cards were soft (a 640-wide picture
enlarged 3 × at 1080i) and the shell's own toast showed beside the kernel's after a game: the
user chose (A) the shell draws the card at the place and scale it wants within the same 8 pages,
in CT32 or CT16 (twice the pixels, one alpha bit), with `mx_osd_state` and `mx_osd_screen`; not
(B) the shell drawing into the game's frame (one GS, shared registers and CLUT that the game's
packets write and nobody can read back, context 2 in use by render targets and beam racing, no
whole frame in beam racing). The shell hides the kernel's notice when it is in front again.
Then (2026-12-08) the kernel's notice became a canvas and a window, at the user's wish that the
shell decides what is shown and for how long (the shell as display manager), also a loading
picture over the black between the shell and a game: `mx_osd_load` (a picture into the OS's
pages, in the front program's frame stream), `mx_osd_view` (the rectangle shown, its place,
scale and alpha: display registers only, so the shell moves, fades or animates it without GS
traffic, also beside the game) and `MX_EVENT_PICTURE` to the owner at the front program's first
picture; the kernel's time (`ms`, `mx_osd_state`) is gone. An animation costs the shell a run
beside the game per step: fine while a game loads; a list of windows the kernel steps through by
itself only if that is needed later.
Found meanwhile: maxsdk's ring (MFIFO) frame pipeline hangs
on PCSX2's interpreter at its second frame, at HEAD too (k64_homepic); chain mode runs.

### Step 11: priorities chosen by the programs

**Why.** The shell's notice over Quake 1 on the PS2 never went off (2026-12-08): the shell's
thread that ends it (`mx_sleep_us`, then `mx_osd_view` off) never ran, because since kernel
version 57 a thread of a process not in front runs only when every thread of the front waits
(ksched.c's `rank`, "the front first"), and Quake 1 never waits. On PCSX2 the fake game waits for
its vsync each frame, so the shell got its turn there. The service is the one exception
(`ksched_service`, its threads rank as the front's). Everything the shell does beside a game
(the notice, a loading picture's animation, a pad's battery warning) is hit the same way.

**Decided (user, 2026-12-08).** No fixed rules in the kernel about who runs before whom: the
kernel orders all threads by their priority alone, as an OS does, and each program chooses its
threads' priorities by design. A process beside may run a small thread of high priority that
sleeps nearly always, as an interrupt service routine. The front-first rule and the service's
exception go. Chosen with it:
- **1a:** the programs keep the order themselves. A program beside that would compute at the
  main threads' priority lowers itself (the shell, as front manager, sets its main thread to
  the background band when it gives the front away and back when it takes it). The kernel does
  not cap a process beside.
- **2, a resident budget:** what such a handler thread runs and reads stays resident while its
  process is beside, so that it runs on time; the rest of the process stays pageable (step 6).
  The budget is small and checked, as Linux's `mlock` against `RLIMIT_MEMLOCK`.

**The bands** (a lower number runs first; no time slicing; equal priorities in the order they
became ready):

| Priority | For | Today → then |
|---|---|---|
| 0–15 | the kernel's threads | VM writer and pager 0, 1 (stay); command thread 20 → 8 |
| 16–31 | system handlers: short, asleep nearly always, resident | MXLINK's threads 40 → 24; the shell's notice and event threads (now main − 1) |
| 32–63 | a program's own time-critical threads | the games' sound threads (main − 1 = 63, stay) |
| 64 | a program's main thread (the default) | stays |
| 65–127 | background work | the store's downloads, the shell's main thread while beside |
| 255 | the idle thread | stays |

The kernel keeps one right, as Linux's `RLIMIT_RTPRIO`: priorities 0–15 are the kernel's (a
program's thread asking for one is refused), and 16–31 are for the processes the kernel itself
started as service or shell (`ptab`'s `service` and `shell`); any other process is refused
there. 32–127 are every program's.

**Parts** (each built, tested and committed on its own, with kernel.md and mx-os.md):
1. **Kernel.** `rank` becomes the priority alone (the idle thread last); `ksched_service` and
   the front-first rule go. `k_create_thread` and `k_change_thread_priority` check the right
   (−1 for a band the process may not use). The command thread to 8. `kproc_handler_enter`
   stays: a process beside registers no interrupt handlers of its own; its handler is a thread.
2. **maxsdk.** `<mx/thread.h>`: the bands as constants (`MX_PRIO_HANDLER`, `MX_PRIO_RT`,
   `MX_PRIO_MAIN`, `MX_PRIO_BACKGROUND`) and the rules above in its comment. `mx_thread_start`
   refuses what the kernel refuses.
3. **The resident budget.** What stays resident beside now: the core's interrupt part and the
   thread stacks (vm.md, "The core's two parts"). A handler thread's code and data go there:
   `MX_RESIDENT_FN` / `MX_RESIDENT_DATA` (the interrupt part's sections), and
   `tools/pinned-check.py` follows such a function's calls as it does an `MX_IRQ_FN`'s (what it
   calls must be resident, libmxk's `mx_sleep_us` and `mx_osd_view` included, else the link
   fails). First measure the interrupt part of the shell and of MXLINK (`mx_proc_memory`: core
   − fast), then set the budget by those numbers; the kernel's log says each process's resident
   part when it leaves the front, and `k69_procmem` checks it against the budget.
4. **MXLINK.** Its threads to 24 (they sleep but for the host's packets: as before the service's
   exception, now by their own priority).
5. **The shell** (MXSHELL's part, handed over with the API): its notice and event threads in
   16–31 and resident; its main thread to the background band while it is not in front, back at
   `mx_front_take`; downloads and other work beside in 65–127.
6. **Tests.** `k97_prio` is rewritten: a process beside at 100 takes no moment of the front's 64
   while that counts; a thread beside at 40 that sleeps 20 ms at a time wakes on time (about 50
   wakes a second) while the front never waits; a program's thread asking for 10 or 20 is
   refused. Again: k31 (vm32_side), k32 (vm33_msg), vm38, k69, k97, k106, k107 on PCSX2; then on
   a PS2 (a kernel on the card, with the user's approval): Quake 1 from the shell with a notice
   that goes off, MXLINK answering during a game, and Quake 1's timedemo with and without the
   shell beside (step 7: at most 4 %).

State (2026-12-08): parts 1 and 2 built as kernel version 66, with the host link at 24 (part 4).
`rank` alone was not enough: the old order had hidden three races of a process beside against
the command thread (a front switch's held process, an end during a switch, the process list's
two passes) and a test that relied on it (kernel.md, version 66). On PCSX2 34 runs of the
process tests pass (k29-k49, k58, k69, k75, k92-k107, k96's four, vm32, vm34, vm38); those
that fail there fail the same with the old order (k50, k51, k52, k55, k56, k65, k72, k77: the
home button, frames on the interpreter, a shell config). On a SCPH-90006 (kernel 66 booted once
from its card, 2026-12-09) the same 35 runs pass, with k97 three times. Next: part 3 (the
resident budget), the Quake 1 check with MXSHELL's shell.

Found with MXSHELL's shell on that PS2 (2026-12-09), done before part 3:
- `ps2client reset` after a host's program left the text screen: a restart with the IOP reset
  took the system folder (a USB stick) as there before the stick came back, and found no shell.
  The restart waits for it as the boot does (kernel.md, version 66).
- The shell's 1080i picture flickered at Play: its spawn of a converter parked it while the
  child was loaded in front (its strips' timer out for about 200 ms). Kernel version 67: a spawn
  is started beside, the caller stays in front (kernel.md, version 67; `k99_bg`).

A rule for programs that MXSHELL's part 5 met (2026-12-08): nothing at a lower priority than a
handler's takes a lock the handler needs. The shell's main thread at 65 held the lock of the
notice's handler, the game at 64 kept it from running, and the handler waited 2 s (priority
inversion; the kernel has no priority inheritance).

Open: a thread beside in 16–63 that does not sleep takes the CPU from the front; by decision 1a
that is the program's fault, not the kernel's to prevent. If that is ever needed, a watchdog
that reports such a thread (not a rule that orders it).

### Not planned

- **Windows** (steps 3 and 4 of the first plan): programs drawing into render targets
  through the kernel's queue, shown by the shell as textures, with a change to full screen
  and back. A game always has the whole screen; the shell shows it only as the kept picture
  of step 5. The text is in this file's history.
