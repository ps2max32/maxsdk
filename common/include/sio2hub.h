/* sio2hub: one owner of the SIO2 for all drivers that use it besides sio2man
   (iop/sio/sio2hub, docs/sio2hub.md). IOP only.

   sio2man (any version: the ROM's XSIO2MAN 1.x or SIO2MAN 2.x, a game's,
   ps2sdk's) serves the pads, memory cards and multitap: a driver holds the
   SIO2 from a sio2_*_transfer_init to its sio2_transfer_reset. sio2hub hooks
   those entries of every sio2man once, so the drivers that drive the SIO2
   registers themselves (MX4SIO, MMCE) need no hooks of their own: they take
   the SIO2 with sio2hub_lock, between the sessions of sio2man's users.

   - sio2hub_lock waits for the session that holds the SIO2 to end. The
     thread holding it gets the waiter's priority until its reset, so a game
     thread with a priority between the two cannot starve it (priority
     inheritance).
   - Between sio2hub_lock and sio2hub_unlock the SIO2 interrupt is sio2hub's:
     sio2hub_wait sleeps until it comes. sio2man's handler is put back at the
     unlock.
   - sio2hub_claim(port, SIO2HUB_HIDE) makes the transfers of sio2man's users
     to that port do nothing (they see no device there): for a device that is
     not a memory card or pad, as MX4SIO. A device that is also a memory card
     (MMCE) claims its port with flags 0.
   - sio2hub_emulate(port, fn, arg) puts an emulated device at a port (a
     memory card image, a pad): each transfer of sio2man's users to it goes to
     fn instead of the SIO2. fn runs in the caller's thread, inside its
     session. When fn reads its own device on the SIO2 (MMCE, MX4SIO:
     sio2hub_lock), sio2hub suspends that session meanwhile and resumes it
     when fn returns; a transfer fn passes on, or answers without its device,
     leaves the session as it is (a game's memory card driver may not
     expect its session to end in between).

   Ports are the SIO2's: 0 and 1 the controller ports, 2 and 3 the memory card
   slots. */
#ifndef SIO2HUB_H
#define SIO2HUB_H

#define SIO2HUB_HIDE 1 /* sio2man's users see no device at the port */

/* port 0-3; 0, or -1 for a bad port or a port another driver claimed */
int sio2hub_claim(int port, int flags);
void sio2hub_unclaim(int port);

/* fn(td, arg): td is the transfer, sio2man's sio2_transfer_data_t (sio2man.h):
   fn fills in what the device answers, and the stat words. Returns 1 when it
   answered, 0 to let the SIO2 do the transfer. port 0-3; 0, or -1 for a bad
   or claimed port. sio2hub_unclaim(port) takes the emulator away. */
typedef int sio2hub_emu_fn(void *td, void *arg);
int sio2hub_emulate(int port, sio2hub_emu_fn *fn, void *arg);

/* the SIO2 for the caller alone, until sio2hub_unlock; not nested */
void sio2hub_lock(void);
void sio2hub_unlock(void);

/* while locked: sleep until the SIO2 interrupt (a transfer started with the
   interrupt enabled in SIO2 ctrl has ended); timeout in microseconds, 0 for
   none. 0, or -1 after the timeout. The interrupt is acknowledged (SIO2 stat
   0x3). An interrupt that came before the call counts. */
int sio2hub_wait(unsigned int timeout_us);

#endif
