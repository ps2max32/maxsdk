# sio2hub: one owner of the SIO2

`iop/sio/sio2hub` (`sio2hub.irx` 1.3, library `sio2hub` 1.2, `common/include/sio2hub.h`).

## Why

The SIO2 serves the controller ports and the memory card slots. sio2man owns it: the pad,
memory card and multitap drivers (padman, mcman, mtapman) hold it from a
`sio2_*_transfer_init` to their `sio2_transfer_reset`. Other drivers use the same hardware
without being sio2man users:

| Driver | Device | How it uses the SIO2 |
|---|---|---|
| MX4SIO (`mx4sio_bd`) | an SD card adapter in a memory card slot, SPI | drives the SIO2 registers itself; the slot must look empty to mcman |
| MMCE (`mmceman`, `mmcefhi`) | a memory card emulator with an SD card | drives the SIO2 registers itself for its file commands; it is a memory card too |
| memory card emulation (neutrino's `mc_emu`) | a card image on another device | answers sio2man's transfers to a slot in software |
| pad emulation | a pad on another device | the same for a controller port |

Each driver used to put its own hooks on sio2man's exports, each in its own way, and how they
worked together depended on the order they were loaded in. Their locks had no priority
inheritance: a game's pad driver holding the SIO2 could be starved by a game thread, and the
driver waiting for the SIO2 waited forever (neutrino issue 141, Bust A Move with MMCE: a CD read
waited in mmce for padman). The upstream mmceman takes sio2man's own lock through an init
entry instead, but picks entry 50, which in sio2man 1.x (XSIO2MAN) is `sio2_transfer_reset2`,
so it does not lock at all with those.

sio2hub hooks sio2man once and gives the other drivers a small interface.

## What it does

- **Hooks every sio2man**, one of each major version, already loaded or registered later
  (loadcore's `RegisterLibraryEntries`; a refused registration is unhooked again). ps2sdk's
  sio2man registers itself twice (2.x, and 1.x for older modules). The entries (ps2sdk's
  `xsio2man.h`, `rsio2man.h`):
  - both: 23 pad init, 24 mc init, 25 transfer, 26 reset, 46 pad init2, 47 mc init2, 48 mtap init;
  - 1.x: 49 transfer2, 50 reset2;
  - 2.x: 49 rm init, 50 imode init, 51 transfer2, 52 reset2.

  A sio2man without a reset (before 1.2) is not hooked.
- **One lock** (`sio2hub_lock`/`sio2hub_unlock`): every hooked init takes it, every reset gives
  it back, so a sio2man session and a driver's use exclude each other. A reset without an init
  releases nothing. With the lock taken, sio2hub also takes sio2man's own lock (2.x: entry 50,
  the init for no device; 1.x: 24), so sio2man's thread and state stay as they were.
- **Priority inheritance**: a waiter lends its priority to the holder until the holder lets go:
  the thread whose init took the lock, or the thread in `sio2hub_lock`. A semaphore is handed to
  a waiting thread before it runs, so a thread that got the lock but has not run yet is found
  among the waiting inits as the one that no longer waits.
- **The SIO2 interrupt** is sio2hub's while locked: `sio2hub_wait` sleeps until it comes (with a
  timeout by alarm, or none), and acknowledges it. sio2man's handler goes back at the unlock.
  A driver needs no busy wait for the end of a transfer.
- **A sio2man that starts later** (a game loading its own while a driver reads, e.g. Macross
  under neutrino with MMCE): its start resets the SIO2 (`SIO2_CTRL`) right after it registers
  its library, then registers its interrupt. The thread that registers a sio2man therefore takes
  the lock first and keeps it until that sio2man has registered its interrupt (an alarm gives it
  back, at the latest after 100 ms), so no driver's transfer is on the SIO2 during the reset.
  intrman's `RegisterIntrHandler` and `ReleaseIntrHandler` are hooked too: a SIO2 handler
  registered while locked goes into the one the unlock puts back. Before, such a handler was
  refused, the driver's transfer never ended, and the game's first pad transfer held the SIO2
  for ever.
- **Hidden ports** (`sio2hub_claim(port, SIO2HUB_HIDE)`): sio2man's transfers to that port do
  nothing, so mcman sees no card there (MX4SIO). A device that is also a memory card (MMCE)
  claims with flags 0.
- **Emulated ports** (`sio2hub_emulate(port, fn, arg)`): each transfer of sio2man's users to that
  port goes to `fn` first, which answers it (returns 1) or lets the SIO2 do it (0). `fn` runs in
  the caller's thread, inside its session. When `fn` reads its own device on the SIO2
  (`sio2hub_lock`: a card image on MMCE or MX4SIO), sio2hub suspends the caller's session (its
  reset) and resumes it (its init) when `fn` returns. A transfer `fn` passes on, or answers
  without its device, leaves the session alone: a game's mcman (Bust A Move's 1.x) hangs in a
  loop of retries when its session is ended and taken again around every transfer.

## Users

- **neutrino**: `mmceman.irx` (loader) and `mmcefhi.irx` (in game) through a small shim for
  mmceman's `sio2man_hook.h`; `sio2hub.irx` is loaded before them in both environments.
  `mx4sio_bd_mini` claims its port hidden. `mc_emu` emulates the card slots with
  `sio2hub_emulate` (it hooks sio2man only for the MC2 modules, which drive the SIO2's DMA
  themselves).
- **MXOS**: MX4SIO and MMCE beside the memory card in slot 1 (`docs/mxmc-plan.md`, step 3, which
  planned a sio2man replacement, mxsio2, for this lock). sio2hub works on ps2sdk's sio2man as
  the kernel loads it, so no replacement is needed for the lock. Since kernel version 68 the
  kernel loads `sio2hub.irx`, `iop/sio/mx4sio_bd` (its port hidden; with `storage.mx4sio` = `on`)
  and `iop/sio/mmceman` (`mmce0:`, `mmce1:`; unless `storage.mmce` = `off`).

## Next

1. `mx4sio_bd` still polls between its DMA interrupts: wait with `sio2hub_wait` there too.
2. Pad emulation on `sio2hub_emulate`.
3. Tests: a pad, the memory card and MX4SIO or MMCE together, on PCSX2 (it emulates the SIO2 at
   the register level) and on the PS2.
