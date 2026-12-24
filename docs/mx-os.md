# mx OS: design, for porting games and apps

The kernel (`apps/mxos`, `MXKERNEL.ELF`; mxlink until 2026-11-10) is growing into a small resident OS for the PS2. A program uses what it
offers and keeps the graphics. Library split and service state: [kernel.md](kernel.md). Virtual
memory: [vm.md](vm.md). Where it goes (a game OS): [mx-os-plan.md](mx-os-plan.md).

## Model

- One foreground program at a time. A `libmxk` program runs under an ASID of its own, its VM
  entries only its own; one linked into VM (`MX_MEMORY=vm`) and built for kernel version 9 also
  has its core at a physical run of its own (the top of memory: `mx-os-plan.md`, step 2b). The
  DMAC uses physical addresses, so a program can still write anywhere: protection is against
  accidents only, and the kernel's code is read-only for user mode.
- The IOP boots once. Its modules live in `mc0:/MXOS/`; storage drivers are loaded for the
  device in use by the shell. The network runs on maxsdk's drivers (mxdev9, mxeth, mxnet:
  `docs/iop-drivers.md`), and only on them: none on a PCMCIA PS2 (SCPH-1xxxx). The fast path for
  `host:` files is its own module beside mxnet (mxfast, which is the console too: to the
  ps2client that serves the fast path, without loss, else by broadcast as udptty sent it).
  Between programs the kernel closes the ended program's files (not the swap file, nor the
  ELFs of the programs that go on: their pages come from them, nor the files and sockets of
  the programs that go on, a parent that waits for its child among them: kernel versions 50
  and 51), pad ports and sound, and
  keeps the IOP and the network. USB pads (DualShock 3, DualShock 4, DualSense) run on usbd and
  maxsdk's `mxpad`, loaded at the boot (`docs/pad-bt-plan.md`), and with a Bluetooth dongle on USB
  the pads paired with it (over USB, as a PS3 or PS4 pairs them), kept in `mc0:/MXOS/BTPADS.DAT`. The internal HDD (`mxata`, `docs/iop-drivers.md`) is a FAT32 or exFAT
  disk like a USB stick: `ata0:`, with `PS2MAX/` as on the other devices. The shell's fourth
  device is `host:`: the directory of a `ps2client listen` on the PC.
- Boot: the memory card's system update is mxboot (`apps/mxboot`): its phase 1 starts
  `mc0:/MXBOOT/MXBOOT.ELF`, which starts the ELF that `MXBOOT/BOOTONCE.CFG` names (once: the file is
  removed first) or `MXBOOT/BOOT.CFG` (`mc?:/MXOS/MXKERNEL.ELF`). A new kernel or program is tried as
  the one-shot: if it hangs, a reset boots the default again. The kernel's directory is the one it
  was started from (`argv[0]` up to its last `/` or `:`: `mc0:/MXOS/`, `mc1:/MXOS/`, a one-shot's):
  its IOP modules, its settings and its shell are there. For a kernel started from `host:` (tried
  from the PC), or without `chime.irx` there, it is `MODULE_DIR`, `mc0:/MXOS/` (`make
  MODULE_DIR=...` for another). New IOP
  modules are tried the same way: a kernel with them in a directory of its own, as the one-shot.
- Memory cards: `mxmc.irx` (`iop/sio/mxmc`), MXOS's fork of ps2sdk's mcman with 16 open files for
  both slots in place of 3 (`docs/mxmc-plan.md`); the device and MCSERV's interface as mcman's. A
  card's size and free space are in the device list (`mx_dev_list`).
- Consoles: the kernel knows two (ROM 2.00, a SCPH-70004; ROM 2.20, a SCPH-90006: `kernel.md`,
  "Other consoles"). On those it sets the video modes itself, 576p (`mx_video_576p`) among them;
  on another a mode is the BIOS's or fails (`mx_video_set` returns -1: set another one). Run `examples/display` on each console the kernel is brought to.
- Settings (kernel version 27, `<mx/setting.h>`): one store of the system's settings,
  `mc0:/MXOS/SETTINGS.DAT` (keys such as `system.root`, `net.ip`, `swap.path`, `shell.path`,
  `service`, `storage.mx4sio`, `storage.mmce`, `pad.swap_xo`, `video.mode`; values are text). Any program reads them
  (`mx_setting_get`, `mx_setting_list`); only the shell changes them (`mx_setting_set`), and every
  process with events gets `MX_EVENT_SETTING`. The kernel writes the file a few seconds after the
  last change. The files below (`SERVICES.CFG`, `SHELL.CFG`, `SWAP.CFG`, `IPCONFIG.DAT`) are only
  imported once, when there is no store yet.
- Services: the kernel starts the program `mc0:/MXOS/SERVICES.CFG` names (a path and its
  arguments; a path without a device is in the kernel's directory, kernel version 68) at the boot and after a restart; it stays beside every program in front
  (kernel version 18). Since version 62 that is a role: the kernel starts it in the background
  and goes on with the boot; its starts are ordinary ones (it claims the free front), and
  `mx_proc_service` only tells it which program the boot started after it. Since version 63 a
  spawn never gives the front: a program takes it when it opens the screen (from its starter when
  no manager decides, else when the manager gives it); the host link gives its runs the front. The host link is one (kernel version 20):
  `mc0:/MXOS/MXLINK.ELF` takes ps2client's commands but the reset (version 21; 20: execee
  and the ping), ends the shell for them (with the processes it started, as a process group: its
  downloader beside it) and starts the host's program; without it the kernel
  serves only the reset, execee and the ping.
- Devices (kernel version 26, `<mx/dev.h>`): the kernel loads the storage drivers at its boot
  (bdm, its FAT/exFAT file system, USB drives, the HDD, MX4SIO and MMCE) and keeps them; a
  program never loads a storage IRX. Which ones the settings say (kernel version 47): `storage.usb`,
  `storage.ata` and (version 68) `storage.mmce` are on unless `off`; MX4SIO is off unless
  `storage.mx4sio` = `on`: it hides slot 2 from the memory card driver, so a memory card there is
  not seen. MX4SIO (`mx4sio0:`) and MMCE (the SD card of a memory card emulator such as SD2PSX:
  `mmce0:` in slot 1, `mmce1:` in slot 2, kind `MX_DEV_MMCE`) share the SIO2 with the pads and the
  memory cards through one lock (sio2hub, version 68); an MMCE is a memory card too (`mc0:`/`mc1:`). The driver of the system folder's device is always
  loaded. A change takes effect at the next boot. Devices come and go at any time: `mx_dev_list` (name,
  kind, present, file system, size, free, flags `MX_DEV_SWAP`, `MX_DEV_BUSY`), `mx_dev_gen`,
  `mx_dev_eject` (refused while the swap file or open files are on it), and the hint
  `MX_EVENT_DEVICE` to every process with `mx_proc_events`. Free space of FAT and exFAT is not
  known yet (0).
- Controllers (kernel version 28, `<mx/pad.h>`): `mx_pad_info` (kind, link, battery, charging,
  light colour, id) for each of `MX_PAD_PORTS`, `mx_pad_gen` and `MX_EVENT_PAD` on a change,
  the Bluetooth pairings (`mx_pad_paired`, `mx_pad_pair_state`); the shell pairs, forgets and
  turns pads off (`mx_pad_pair`, `mx_pad_forget`, `mx_pad_disconnect`). Settings: `pad.idle_off`
  (minutes), `pad.brightness` (0..100), `pad.<id>.colour` (`rrggbb`).
- Time (kernel version 29, `<mx/time.h>`): `mx_time` (UTC seconds; 0 when the PS2's clock could
  not be read), `mx_gmtime`, `mx_localtime` (settings `time.zone` in minutes, `time.dst`); the
  shell sets it with `mx_time_set`, which writes the PS2's clock too.
- Network (kernel version 30, `<mx/net.h>`): `mx_net_status` (link, speed, address, DHCP,
  lease, MAC) for any program, `MX_EVENT_NET` on a change. The shell sets it up with the
  settings `net.mode` (`dhcp` or `manual`; without it DHCP, unless `net.ip` is set), `net.ip`, `net.mask`, `net.gw`, `net.dns`; the
  kernel applies them a second after the last change.
- Video (kernel version 31, `<mx/screen.h>`): the shell's settings say what the TV shows:
  `video.mode` (240p, 288p, 480i, 576i, 480p, 576p, 720p, 720p50, 1080i, 1080i50, 1080p24,
  1080p25, 1080p30; default the region's 480i or 576i; the 50 Hz and 1080p modes are the
  kernel's own timing, not the BIOS's), `video.out` (`component`, or `rgb`: 240p, 288p, 480i
  and 576i only), `video.scale` (`stretch`: every
  program's own choice in `video.mode`; `native`: a program may take any mode of
  `video.allowed` by itself; a mode its user chooses in a program, a game's video setting, may
  be any of `video.allowed` either way: `mx_screen_modes`), `video.beam` (1, the default: beam
  racing), `video.depth` (32, the default: 24-bit colour with beam racing; 16), `video.deflicker`
  (`on`: 480i and 576i softer, without beam racing; these three are how the system draws in a
  mode, `mx_screen_style`: a game's "auto" takes them),
  `video.aspect` (4:3 or 16:9, for 240-576 line modes), `video.overscan` (`on`: 640 wide, 224,
  256, 448 or 512 lines; `off`: all of 704 x 240, 288, 480 or 576). The kernel's own screen is
  in `video.mode` (170 columns on 720 and 1080 line modes). A change of `video.mode` or `video.out` is on trial: unless the
  shell writes `video.confirm` = "<mode> <out>" within 15 s, the kernel puts back the confirmed
  ones. L1 + L2 + R1 + R2 held in the first 30 s after the start sets the region's 480i or
  576i. A program shows its picture at whole factors (MAGH, MAGV) in a mode it may take:
  `mx_screen_pick` for the size it draws, `mx_screen_video` for the mode to set; `mx_gs_init`
  does it for its w x h (480i the same as before). The GS scales by whole numbers only, so
  other sizes get black borders. A program that sets a mode of its own (`mx_gs_init_video`)
  still can: that is not checked.
- Notifications (`<mx/notify.h>`): the kernel keeps the last 32 and adds its own (a device came
  or went, a controller came or went or its battery is low, the swap file); any program adds one
  with `mx_notify`. The shell shows them (`mx_notify_read`, `MX_EVENT_NOTIFY`); over a running
  game as an OS notice (kernel version 65, `<mx/osd.h>`: the shell draws the card on the EE and
  loads it into the OS's canvas, which the game uploads in its own frame stream; the kernel shows
  the window the shell sets on read circuit 1 over the game, for as long as the shell wants; the
  shell also shows a loading picture that way until a game's first picture, `MX_EVENT_PICTURE`).
  `MX_EVENT_PAD` tells of a controller's change. The controller ports
  (SIO2) are watched while a program has them open (`mx_pad_init`), USB and Bluetooth pads always.
- The swap file (`mx_swap_set`, `mx_swap_info`; the shell only): attached when its device is
  there, at the boot or when it comes, never waited for. Notifications: created, in use (urgent:
  do not remove the device), its device removed (urgent: a program whose pages were only in it
  ends with "its page was in the swap file of a device that was removed"), none set (urgent:
  MXOS soon runs out of memory).
- Memory (kernel version 26, plan step 4e): the kernel turns the VM on at its boot. All memory
  from 1 MiB is its frames; each program's core is a run of them (pinned) and its VM an address
  space of its own. A program that would take all memory (without VM and without a core heap
  of its own) is not started.
- The system folder (kernel version 47): the setting `system.root` names the folder MXOS's
  files are in, on any device: `usb0:/PS2MAX`, `ata0:/PS2MAX`, `mx4sio0:/PS2MAX`,
  `mmce1:/PS2MAX`. One setting
  moves all of them: `shell.path` and `swap.path` without a device (`MXSHELL/MXSHELL.ELF`) are
  in it, and programs that install or keep files (the store) put them there
  (`mx_setting_get("system.root")`). The memory card holds only the kernel, its modules and
  the settings. Without the setting the kernel takes the first of `usb0:/PS2MAX`,
  `ata0:/PS2MAX`, `mx4sio0:/PS2MAX`, `mmce1:/PS2MAX`, `mmce0:/PS2MAX` that is there, for this boot only (the notification
  "System folder found"; the shell keeps it by setting `system.root`). A change of
  `system.root` takes effect at the next boot.
- The boot, in this order (kernel version 47): the IOP and its drivers; then the kernel waits
  for the system folder, at most 15 seconds (a USB drive after a cold start, an HDD spinning
  up); then it attaches the swap file; then `INIT.ELF`, the service and the shell. The
  notification "System folder ready" says it is there. Not there in time: the urgent
  notification "No system folder", and the boot goes on without it (the swap file and the
  shell wait for it); when it comes later the swap file is attached and the shell started. A
  program the host link starts (execee) does not wait for it.
- The shell: the program the setting `shell.path` names (kernel version 27; before, `SHELL.CFG`),
  in the system folder when the path names no device (kernel version 47), with the words of
  `shell.args` as its arguments (kernel version 46). Without the setting, or when its file is
  not there, there is no shell: the text screen (since kernel version 47 the kernel no longer
  falls back to `mc0:/MXOS/MXSHELL.ELF`).
  It is a role, not a file name: the kernel starts it when nothing else
  is in front and brings it in front at the home button, and `mx_proc_list` marks it
  (`MX_PROC_SHELL`; a service `MX_PROC_SERVICE`). Without a shell to go back to, and for a program
  not on maxsdk's frame pipeline, the home button does nothing (version 46; since version 65 the
  kernel has no menu of its own).
  Since version 64 a front manager (`mx_front_manager`, the shell once it is one) gets the home
  button as `MX_EVENT_HOME` and decides: the kernel switches nothing, and the game waits at its
  frame boundary until the manager has taken the front and given it back.
- The boot script (kernel version 46): with `INIT.ELF` in the kernel's directory (`apps/mxos`
  `make init`; a kernel tried from `host:` takes the card's, as its modules: `host:` is there only
  while ps2client is connected) the kernel starts it once at
  its first start, before the service and the shell, in that directory. It runs `RC.SH` there,
  lines in a shell's style, then ends: `set`/`$NAME` (also `$KDIR`, `$ROM`, `$?`), `echo`,
  `cd`, `setting KEY value`, `net dhcp` or `net IP MASK GW`, `swap PATH [MiB]`,
  `service PATH args`, `shell PATH args` (a game may be the shell), `run PATH args` (waited for,
  `$?` its status), `if [not] exists PATH | equal A B | match PATTERN* TEXT` / `else` / `fi`,
  `exit`. What it sets with `mx_setting_set` holds for this boot only: read before the store,
  never written to `SETTINGS.DAT`. It runs after the system folder is there (kernel version
  47). The kernel then starts the service and the shell as the settings say and attaches the
  swap file again if it changed. An error stops the script with
  its line in a notification; the boot goes on as without it. Example, a game on a USB drive
  beside the kernel:

      net 192.168.0.50 255.255.255.0 192.168.0.1
      swap Q3/SWAP.SWP 64
      if exists Q3/demoq3/pak0.pk3
        shell Q3/QUAKE3.ELF +set com_basegame demoq3
      else
        shell Q3/QUAKE3.ELF
      fi
- Start: the kernel loads the ELF (from `host:`, `usb0:`, `mx4sio0:`, `mmce1:`, `ata0:`, ...) and runs it in a thread
  at priority 64: one of the kernel's own threads for a `libmxk` program of version 10, which
  uses the kernel's threads, semaphores and interrupt dispatch (`kernel.md`, Interrupts and
  threads); any other ELF (a standalone one on `libmx`, ps2sdk's, an older `libmxk`, a loader
  such as ps2link) is refused: mxboot or a legacy loader starts those. End: back to the kernel, then the shell (`shell.path`, by default `MXSHELL/MXSHELL.ELF` in the system folder) if it started
  the program. A `libmxk` program (version 8 on) ends without a restart: the kernel removes its
  threads, semaphores and interrupt handlers, waits for its IOP calls, resets the units and
  empties the caches (`kernel.md`, The end of a program).

| Who | Owns |
|---|---|
| Kernel (mxkernel) | IOP, SIF, program start and end, TLB and VM, heaps, files, exceptions, the pad, threads, semaphores and interrupt dispatch (`libmxk`), the video timing (`mx_video_set` writes it through the kernel from version 22: any timing `<mx/crtc.h>` describes, not only the BIOS's modes); later sound |
| Program | GS, VIF, VU, DMAC, its frame loop |

## Memory (EE)

| Range | Use |
|---|---|
| `0x00000-0x07FFF` | the vectors; not a program's |
| `0x08000-0xFFFFF` | VM frames, but the one at `0xF8000` (host commands at `0xFF800`). The BIOS, where the kernel still uses it (PCSX2, a console it does not know: kernel.md) |
| `0x100000-0x1EFFFFF` | VM frames: a program's core (virtual from `0x100000`) and its pages |
| `0x1F00000-0x1F7FFFF` | kernel code, read-only for programs |
| `0x1F80000-0x1FFFFFF` | kernel data, stack and the VM's tables |

A program's addresses (virtual; kernel version 42):

| Range | Use |
|---|---|
| `0x00100000-0x01EFFFFF` | its core: what must be resident (interrupt code, stacks), under its ASID |
| `0x01F00000-0x01FFFFFF` | the kernel |
| `0x08000000-0x0FFFFFFF` | the VM window: the program (`MX_MEMORY=vm`) and `malloc`, up to 128 MiB |
| `0x10000000-0x1FFFFFFF` | the hardware's registers, VU and GS memory, ROM |
| `0x20000000`, `0x30000000` | main memory uncached and uncached accelerated (`MX_UNCACHED`, `MX_UCAB`) |
| `0x40000000-0x5FFFFFFF` | the region: mapped files and heaps of pages, each a free run of 2 MiB pieces; no sizes to set, and only the pages touched cost memory (`vm.md`) |
| `0x60000000-0x61FFFFFF` | main memory cached (`MX_PHYS_WIN`): pinned memory |
| `0x70000000-0x70003FFF` | the scratchpad |

Retail PS2s have 32 MiB; never count on more.

## Rules for a port

1. **Link.** `MX_TARGET=mxos` (the default; `MX_MEMORY=vm` says the same): an MXOS program on
   libmxk, linked into VM (128 MiB virtual; `MX_VM_TEXT=core` keeps its code in core), the only
   kind the kernel runs. `MX_TARGET=standalone` (`MX_MEMORY=phys`): a standalone ELF on libmx, the
   portability library: the same API on the BIOS, all in physical memory (at most 31 MiB, no VM),
   started by mxboot, a legacy loader or PCSX2's `-elf`, not by the kernel; the kernel's own calls
   (processes, ports, launch, the home menu) return -1. Same source for both, no `#ifdef`.
   libmxk calls no BIOS (a build check, `kernel.md`); libmx is the one with the BIOS's paths.
   An MXOS program makes no BIOS calls either, and does not build with one (plan step 2h-3c):
   `<mx/bios.h>` is for `MX_TARGET=standalone` only (an `#error` otherwise, and `<mx/mx.h>` no
   longer includes it), libmxk has no BIOS stubs (a link error), and the link checks the ELF
   for syscall instructions (`tools/mxos-bios-check.sh`, from `$(call link)`). What a program
   needs of the BIOS is the kernel's: threads in `<mx/thread.h>` (`mx_thread_sleep`, `_wakeup`,
   `_rotate`), the board's video offsets in `mx_video_board_offset` (kernel version 23).
   Every MXOS program is VM (`MX_TARGET=mxos`): one that stays while another runs (the shell,
   a service, one that starts others and waits) has an address space of its own on the
   kernel's frames and swap file (plan phase 3a, `kernel.md`); what the DMAC, the VUs or the
   IOP read is in core. Since plan phase 4b the libraries' code and data are VM too, but for
   what runs with interrupts off or before the VM is on; each link checks that
   (`tools/pinned-check.py`: what a handler or code after a `di` calls or reads must be in the
   core's interrupt part). The core has two parts (kernel version 38, `vm.md`): the interrupt
   part (`MX_IRQ_FN`, `MX_IRQ_DATA`, `MX_IRQ_BSS`) and the fast part
   (`MX_FAST_FN`, `MX_FAST_DATA`, `MX_FAST_BSS`, `MX_FAST_OBJS`, `MX_FAST_TEXT_OBJS`): what is
   core only to be fast, or only read by the DMAC and the VUs while the program draws, goes in
   the fast part, which is to leave when the program is not in front. `mxos-core` (all in core) went with phase 3d; all in physical
   memory is a standalone ELF.
2. **Paths are relative.** A path without a device is in the program's working directory, which
   is the directory of its ELF when the shell or the host starts it (each process has its own,
   kernel version 40: `<mx/sif.h>`), so one ELF runs from `host:` and `usb0:`. Never write
   `host:` or a device name in a game; make engine base directories `.` (`./baseq3` works: `.`
   and `..` are taken out). A program that starts another (`mx_proc_spawn`,
   `mx_loader_launch`) gives it its own directory, or the one it names (`mx_proc_spawn_in`).
3. **No IOP work.** No IOP reset, no module loading, no `rom0:` drivers: `mx_pad_init` and
   `mx_snd_init` bind to what runs (the kernel boots mxsnd: `kernel.md`, Sound). Loading a
   module forces a full IOP reset at return.
4. **No loader calls.** No `ExecPS2`, `LoadExecPS2` or BIOS `Exit`. End with `mx_exit`, `exit()` or
   a return from `main`; to start another program, `mx_loader_launch`. `mx_exit` ends the threads
   of `mx_thread_start`, without a chance to clean up. No `SetupThread` or `SetupHeap` either:
   maxsdk's crt0 sets the main stack, and on the kernel's threads (`libmxk`, kernel version 10 and
   up) the start-up asks the BIOS nothing (`kernel.md`).
5. **Leave the TLB and the exception handlers alone.** Interrupt handlers only through `mx_irq_*`
   (`<mx/irq.h>`): the kernel removes those when the program ends, not ones added to the BIOS directly.
6. **Swap.** There is one swap file, MXOS's: the settings `swap.path` and `swap.size` (MiB, 64 by
   default; before kernel version 27 `mc0:/MXOS/SWAP.CFG`) name it, shared by all address spaces,
   and the VM uses at most that size. Since kernel version 47 a `swap.path` without a device is in
   the system folder, without the setting it is `SWAP.SWP` there, and `none` means none:
   a program that needs more ends with "the swap file is full" (plan phase 3c). Since kernel
   version 26 a program's own `mx_vm_config.swap` (and a launch's) is not used; without
   it VM programs have only the frames. Never truncate or assume its size. A program the host
   link starts may bring its own file on `host:` for that run (`host:mxswap.txt`, read by
   mxlink's app at execee; kernel version 28): MXOS's is used again after it.
   With the setting `swap.iop` (`on`; kernel version 49, read at the boot and at each attach, off
   without it) the pages go through `mxswap.irx` on the IOP, compressed, and a write does not wait
   for the drive (`kernel.md`); not for a file on `host:`.
   After a level's load (or another point where a wait is fine) call `mx_vm_clean` (kernel
   version 43): the pages the load wrote go to the swap file then, so evicting them while the
   level runs costs no write (a write is about 7 ms, a lost field).
7. **DMA.** Tags, chains, DMA buffers, thread stacks and interrupt handler data must be core or
   pinned (`mx_vm_lock`, `mx_vm_pin`, `MX_IRQ_*`, `MX_FAST_*`), never plain
   VM: `mx_paddr_of`, `MX_UNCACHED` and `MX_UCAB` of VM that is not pinned end the program with a
   report (status 255; before phase 4b `MX_UNCACHED` of VM reached other memory). A physical
   address only from `mx_paddr_of` / `mx_paddr_range`, an uncached view only from `MX_UNCACHED` /
   `MX_UCAB`: a program's core need not be at its own addresses (`mx__core_off`), so never mask a
   pointer (`& 0x0FFFFFFF`) or OR in `0x20000000` yourself. Nor read the TLB (`tlbr` changes the
   CPU's ASID while your own code is under it).
11. **Starting another program.** `mx_loader_launch` waits: an MXOS program (VM) stays, also
    with a service beside (the host link on the PS2; since 2026-11-12, kernel 23), and the call
    returns the other's exit status when that ends (only an old program without VM may still be
    ended and replaced): then set up again what the other had (the GS and the display, the pad's ports:
    `mx_pad_init`, files). The main stack is in the core after `.bss` (128 KiB, or
    `--defsym=__mx_stack_size=<bytes>`; not `__stack_size`), not at the top of memory.
    `mx_loader_launch_beside` (kernel version 12) is the same, but the program's other threads
    go on while the other runs: they may not use the pad meanwhile, and the other runs in
    front. Its interrupt handlers do not: they are out while it is beside and back when it is
    in front again (since 2026-11-27, mx OS plan step 6: only the program in front has
    interrupts of its own; the kernel's timers and sleeps go on). Its own timers (`mx_timer_add`)
    wait until it is in front too, and its core has no TLB entries while it is beside (its
    memory stays where it is, reached by refills). A program beside should give back the pinned memory it can: libgl's `mxgl_suspend`
    frees its arenas and moves its textures to pageable memory, `mxgl_resume` brings them back
    (it returns -2 while there is no pinned memory for them yet: try again later). Since 2026-11-14 (mx OS plan step 4c) a program beside may
    end (`mx_exit`, returning from `main`) or crash while the other runs: it ends alone and
    the one in front goes on; before, its end ended the one in front. `mx_proc_front(id)`
    (version 24) brings a process that waits or runs beside in front; the one in front is
    paused (threads stopped, its memory, kernel state and VU0 registers kept) until that one
    ends or it is brought back. While a program waits (for the one it started, or paused),
    its interrupt handlers do not run and its timers fire only when it is in front again.
    `mx_proc_spawn` (version 14) starts it without a waiting thread: `mx_proc_wait` for its
    end and exit status, `mx_proc_kill` to end it. `mx_proc_events` (version 15) sends the
    kernel's events, such as that end, as messages to a port of yours. Since version 55 (mx OS
    plan step 9) every process ends the same way: `mx_proc_kill` ends one beside too (the
    service as well), the end of any process (in front or beside) goes to its parent by id,
    and a process whose parent ended first is its grandparent's child from then
    (`mx_proc_info.parent`). Who comes in front when the one in front ends is the one that
    gave it the front (its starter, or the one `mx_proc_front` paused for it), else the shell.
    Since version 56 an ended child is a zombie, as in Linux: its status stays in the process
    table (8 entries) until its parent has it (`mx_proc_wait`), was told (`MX_EVENT_END`) or
    ended; with the table full of the living and such zombies a start fails (-1, as fork's
    EAGAIN). Only the program in front starts one in front; one beside whose child has just
    ended waits until it is in front again, then starts. Since version 66 the threads of all
    processes, in front or not, are ordered by their priority alone, and each program chooses
    its threads' priorities by design (`<mx/thread.h>`'s bands): 16-31 for the service's and
    the shell's short handlers (they sleep nearly always: a notice's end, the host's packets),
    32-63 a program's time-critical threads, 64 a main thread, 65-127 background work; 0-15 are
    the kernel's. A program not in front that has work to do lowers it to 65-127 or waits: a
    thread at 16-64 that keeps computing beside a game takes the CPU from the game. A child
    runs beside from its start, before it is given the front. (From version 57 to 65 a process
    not in front ran only when all of the front's threads waited.)
    `mx_front_give(id)` (version 58) gives the front to another process and goes on beside it
    (`mx_proc_front` pauses the caller); when that one ends, the giver is in front again.
    Since version 61 there is no such history: when the program in front ends its starter has
    the front again if it is still there and no manager decides, else the front is free (the
    kernel's text screen) and any process may claim it; a program beside that draws or
    plays sound claims it at its next frame (a shell after its game), and `mx_loader_launch*`
    claim it back after their wait. No switch pauses the one that loses the front (only the
    home button pauses the game): it goes on beside.
    `mx_proc_spawn_bg` (version 59) starts a program in the background: it runs beside the
    caller from the first line of its main, and the caller stays in front. Since version 67 every
    spawn is started beside, its start-up included (the kernel loads it without the front): the
    caller never leaves the front for it, its interrupt handlers and timers (a beam racing's strips)
    go on, and the start-up of one beside leaves the VIFs to the one in front. Since version 60 one
    process may be the front's manager (`mx_front_manager`, as Linux's logind): it moves the front
    (`mx_front_take`); a program gives it up with `mx_front_release` (to the manager; without
    one the front is free, since version 61) and `mx_front_claim` takes it (the manager, or without one an
    ancestor of the one in front). The one that loses the front goes on beside. A program that waits in the
    background (a service, a shell beside a game) asks only for the hints it uses
    (`mx_proc_event_mask`, version 52), so that nothing else wakes it. While a program is not in front
    (it waits, runs beside, or is paused) its core's fast part is pages the program in front may
    have (version 53): it does its IOP transfers into the interrupt part, pinned memory or VM,
    not into the fast part (`MX_FAST_*`, the core heap). `mx_log_read` (version
    16) reads every process's `mx_printf` output. A system app with an IOP module of its own
    (rule 3 is for games) gets what the module sends with `sceSifSendCmd` as messages:
    `mx_iop_channel` (version 17).
12. **Talking to another program** (kernel version 13): through the kernel, never through
    memory, which is your own (another program's addresses are its own). `<mx/proc.h>` lists
    the processes; `<mx/msg.h>`'s ports: make one by name (`mx_port_create`), receive and
    reply on it in a thread of your own; any process finds it (`mx_port_find`) and sends,
    waiting for the reply. At most `MX_MSG_MAX` (256) bytes each way, copied by the kernel;
    `MX_MSG_SLOTS` (4) messages under way at once, more senders wait. Your ports go with your
    end, and so do requests you did not answer (their senders get -2).
8. **Graphics are yours**: full control of GS, VIF, VU and DMA, but the display registers (PMODE,
   DISPFB, DISPLAY, BGCOLOR) only through maxsdk (`<mx/display.h>`, `mx_gs_*`): under `libmxk` the
   kernel writes them (`kernel.md`). Prefer beam racing for memory
   (`<mx/hires.h>`). The screen is the OS's (kernel version 65): the video mode is the system's
   (`mx_screen_*`), and the kernel writes the timing only when it changes, so a game in the
   shell's mode follows it without the TV syncing again. Nothing is shown before your first
   picture (a flip, or `mx_display_apply_shown` for one buffer). The top 8 pages of GS memory
   (504-511, `MX_VRAM_OS`) and read circuit 1 while the OS's window is on are the OS's: `mx_vram_*` never
   hands those pages out; do not write there with your own addresses.
9. **A pad is all there is.** Every prompt must work without a keyboard: Cross confirms where an
   engine asks for `Y`. Quit must be reachable from the menu.
10. **Saves and configs** go next to the ELF, by relative path, also when the game data is
    elsewhere (`data=`, under Packaging): the data directory is read, never written. Writes are slow (about 750 KB/s
    on USB) and FAT keeps a file's size until it is closed: close files. On a memory card keep
    few files open at a time: the card driver (mxmc) has 16 for both slots, and each running
    program's ELF from a card takes one (the service's and the shell's too); past that -24 (EMFILE).
  Files go through mxio when the card has it (`kernel.md`): nothing changes for a program, but keep
  read buffers 16-byte aligned and sizes whole quadwords: anything else takes a copy on the EE.

Sockets: `<mx/net.h>`, for the LAN. No call waits (`MX_NET_AGAIN`), so a game polls each frame; at most
32 KiB per `mx_net_recv`, 5840 bytes per `mx_net_send` and 4 KiB per datagram call. A call costs the IOP
about the same however much it moves: read a stream in blocks of 16 to 32 KiB. To wait, `mx_net_wait`: the thread sleeps until a socket can go on. A port with BSD
socket code adds `$(MX_NET_CFLAGS)`: `socket`, `select`, `fcntl` and the rest are in libmxc
(`ee/libc/net.c`), blocking unless made non-blocking; a blocking call sleeps, it does not spin. Names: `mx_net_resolve` asks
the DNS without waiting (AGAIN until it has the answer), `gethostbyname` sleeps meanwhile (IPv4 only).
Not there: `MSG_PEEK`, `FIONREAD`, broadcast, and options, which are accepted and ignored.

Waiting: sleep, do not spin. `mx_sleep_us` (`<mx/thread.h>`) lets the other threads run; `mx_delay_us`
keeps the CPU. Timers are a service (`<mx/timer.h>`; under the kernel its, version 19): never
write an EE timer by its number. `mx_timer_add` calls a function once or every period (in core,
from an interrupt); `mx_timer_claim` lends a whole EE timer for a clock of its own (as
`mx_hires` does) and says which, or -1. The profiler is a software timer.

Provided for every program: the home button (`MX_PAD_HOME`: a USB pad's PS button; on a SIO2 pad
Select + Start + L1 + R1 held together, which the program then gets as the home button, not as
those four) brings the shell (or the front's manager) in front for a `libmxk` program on maxsdk's
frame pipeline; for another program, or without a shell, it does nothing (since kernel version 46;
before, it ended the program: a game without a shell to go back to ended at a press; the kernel's
own menu over the program went with version 65). Since kernel version 25, when the
shell started the program (and waits for it or runs beside it, `mx_proc_spawn`), the home button
brings the shell in front instead: the program is paused at its frame boundary and the shell gets
`MX_EVENT_HOME`; it brings the program back with `mx_proc_front` or ends it with `mx_proc_kill`.
With the shell in front the home button is the shell's: it does not end the shell. Each gets its
own video mode back at these switches (since kernel version 39 also a parent when its child
ends); what it drew in GS memory is not kept. So is the sound: at each handover (the home button,
`mx_proc_spawn`, `mx_proc_front`) its voices and stream are silenced (`mx__snd_quiet`); a loop it
wants plays again when it asks (`mx_snd_ch_playing` says 0). Beside another program that has the
sound a program is silent, and takes the sound back by itself once in front (kernel version 48); SPU
RAM is not kept: when another program wrote it the samples are to be loaded again
(`mx_snd_on_lost`, `mx_snd_reload`). MIDI music (`<mx/midi.h>`, played on the IOP) pauses then, and goes on at the
program's first sound call in front: call `mx_snd_commit` once a frame. The drawing hardware is the process in front's
(kernel version 39, `<mx/draw.h>`): only it gets those interrupts, a program's handlers are
for the drawing hardware only, and maxsdk takes the graphics up again when the program is in
front again (beam racing too); `mx_draw_open`'s lost function is for what the program keeps in
GS or VU memory over frames. The shell can
read the paused program's last picture (`mx_home_picture`, `<mx/screen.h>`, kernel version 32:
the frame pipeline reads it back before the switch; none from a program in hires mode). It is the system's: any pad's
home button reaches whichever port a program reads. L3 + R3 toggles libgl's counters, off by
default. Do not bind these.

The pads a program reads (`mx_pad_*`): first the SIO2 pads that are there, in port order, then
the USB pads in the order they came; a pad plugged into a SIO2 port moves the USB pads up a port
(a SIO2 pad holds its port for half a second after it was last seen, so plugging it in or out
moves the others once). A SIO2 pad counts only with the configuration mode (DualShock, DualShock 2):
digital PS1 pads and guns are not read, as a slim PS2's port 0 answers like one with nothing
plugged in (probably its IR receiver) and took port 0 from the USB pads.
A USB or Bluetooth pad's light shows the port it is (DS3 LED, DS4 light bar colour, DualSense
player lights): the kernel tells mxpad.irx (`MXPAD_PLAYERS`) when the order changes.
A USB pad's Share (Create) is Select, Options is Start; its sticks and buttons are the SIO2 pad's
(`<mx/pad.h>`). `mx_pad_rumble` runs a pad's motors (USB, Bluetooth or a SIO2 DualShock, which it puts in
DualShock mode) until the next call; the kernel stops them when the program ends.

## Packaging

```
<device>/PS2MAX/<game>/
  <game>.elf
  game.ini     title=, year=, type=, elf=, args=, data=, versions=, setup=, setup_args=, converted=, description=, cover=
  cover.t8     apps/mxshell/tools/mk-cover.py
  <game data>, or with data= elsewhere: its saves and configs only
<device>/PS2MAX/DATA/<name>/
  game data that games share (data=../DATA/<name>)
<device>/PS2MAX/swap.bin
```

All paths in `game.ini` are relative to its directory; a directory with just `<dir>.elf` is a game
too. `apps/mxshell/package-games.sh` writes this layout.

The game data is the user's, not the program's: an update or a removal of the program (the store,
`apps/mxstore` docs/index-format.md) leaves it alone. A game names where it is with `data=`, in its
own game.ini (the one of its package, e.g. `games/quake1/ps2/game.ini`): a directory below its own,
or `../DATA/<name>` for data that several games may read (Quake: `../DATA/quake`).
`{data}` in `args=` is that path as written (relative: the game runs in its own directory; `.`
without `data=`), so the engine is told with its own option:

```
elf=quake1.elf
data=../DATA/quake
args=-basedir {data}
```

The engine reads its data there and writes next to its ELF (rule 10): Quake and Quake II add
`./id1` (`./baseq2`) after the data's game directory, Quake 3 has it as
`fs_homepath`.

A game whose data must first be made into something the PS2 reads (Quake 3: its textures, sounds
and maps for its own renderer) names a setup program with `setup=` and its arguments with
`setup_args=` (`{data}` as in `args=`). It has no screen of its own and runs in the game's
directory. At Play the shell starts it first with `check` after its arguments, beside the shell: it
only looks whether there is anything to do (a stamp of what it made) and ends at once, 0 when all
is made, 3 when something is to be made. With 0 the game starts; with 3 the shell puts the
converting into its queue (the store's downloader starts it with `bg=<job>` and shows its progress,
MXSHELL's src/dl.h) and the game cannot be played until it is done. The downloader also starts it
after a download. Its exit status there: 0 done, 1 failed, 2 stopped. A game the store does not
know has no queue: the shell starts its setup program in front before it then, and 0 starts the
game, 2 goes back quietly, anything else goes back with the status shown.
What it makes goes next to the game too, never into the data directory, and `converted=` names
it: paths in the game's directory, `,` between them, a first part `*` for each directory there
(without it: `ps2`).
The shell's Options of the game show its size and remove it (Convert in the game's details makes
it again):

```
elf=quake3.elf
data=../DATA/quake3
versions=Full game:baseq3/pak0.pk3:baseq3,Demo:demoq3/pak0.pk3:demoq3
args=+set fs_basepath {data} +set com_basegame {version}
setup=CONVERT.ELF
setup_args={data} {version}
converted=ps2,*/ps2tex.pk3,*/ps2snd.pk3
```

Data that comes in more than one version (Quake 3's full game and its demo) is named with
`versions=`: `<name>:<file>:<word>`, `,` between them; a version is there when its file (relative
to the data directory) is. `{version}` in `args=` and `setup_args=` is the chosen version's word.
The shell starts the one in `<game>/.version` (one line, its word) if it is there; else, when
only one is there, that one; when none is, the first (the game says what is missing). With two
or more there and none chosen, it asks before the game starts and writes `.version`; the game's
page in the shell switches it. The store shows the versions on the game's page, and gets the
ones it has (apps/mxstore `docs/index-format.md`). Games that share a data directory share its
versions.

### mx OS itself on a USB stick (make bundle)

A release of mx OS without a memory card: the kernel, the shell and the store on a stick, all
else from the store. A loader the user has (wLaunchELF, PS2BBL, OPL's apps: legacy standalone
loaders) starts `mass:/PS2MAX/MXOS/MXKERNEL.ELF`. That kernel is `make -C apps/mxos bundle`
(`build/apps/mxos-bundle/MXKERNEL.ELF`): its IOP modules are in its ELF, a segment of their own
at 0x01400000 below the kernel, which the loader loads with it; the kernel loads them at its boot,
once (the VM takes that memory after it). No IOP reset after that: an IOP that would have to be
set up again (a program that loaded modules or reset the IOP, a restart without the IOP) stops
the kernel with a message, and the console is switched off and on. Its directory is its argv[0]'s
(`mass:` is `usb0:` once its own drivers are there), with its settings.

```
usb0:/PS2MAX/MXOS/MXKERNEL.ELF   (the bundle)
usb0:/PS2MAX/MXOS/SETTINGS.DAT   (system.root, shell.path=MXSHELL/MXSHELL.ELF; written by the kernel)
usb0:/PS2MAX/MXSHELL/            MXSHELL.ELF, game.ini (with Files, Media and the store)
```

mx OS's own folders and ELFs are in capitals (the store installs its package `mxshell` there
too); all else as before.

## Testing a port

- Without the PC: start it from the shell. A test with `ps2client` connected can hide `host:` use:
  look for `open name host:` in the run's log, it must be absent.
- A run ends when the program comes back to the kernel, however it ended: the kernel (or the host link's app beside it) prints the end marker
  (`@@PS2TEST_END@@ status=N`) with its exit status. A program that leaves another running (it
  ended beside a child in front) ends the run at that one's end, but with its own status, as a
  shell's `$?` (since 2026-12-01). A game prints no marker of its own: the host
  would go away while the game still ends. `MX_TEST_END` is silent under the kernel. A program the kernel
  refuses (not an MXOS program) ends the run with status 127.
- Quit must return to the shell with status 0. A crash ends with status 255, and the shell
  shows the kernel's report (`kernel.md`, Crashes).
- Run on the real PS2 at 32 MiB (`/ps2-hw-test`). PCSX2 needs `PCSX2_EE=interp` for VM.

- Profiling: the runner's `PERF="e0=6 p0=2000 e1=1 p1=50000"` (kernel version 54,
  `<mx/perf.h>`) samples the program on the EE's performance counters (here instruction cache
  misses and cycles) and writes `<prog>.perf` next to it on the host at its end;
  `libs/maxsdk/tools/mxperf.py report` shows the hot functions and lines, `profgen` makes a
  sample profile for clang's `-fprofile-sample-use`. Link with maxsdk's flags (a build-id is
  in every ELF) and build with `-gline-tables-only -fdebug-info-for-profiling` for lines.
