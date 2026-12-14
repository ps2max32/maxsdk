# mmceman: the MMCE (a memory card emulator with an SD card: SD2PSX, MemCard
# PRO2, ...) file system driver, devices mmce0: (slot 1) and mmce1: (slot 2),
# from ps2-mmce's mmceman (MIT, LICENSE; the sources of ps2max32/mmceman's
# branch fhi as neutrino uses them). The SIO2 lock is sio2hub's
# (src/sio2hub_hook.c): an MMCE is a memory card too, so nothing is hidden.
# Changes: one file operation at a time (src/mmce_fs.c, fs_lock); only the slots
# it can claim from sio2hub (not MX4SIO's, src/mmceman.c).

MODULE = mmceman
# its device through the ROM's ioman, which is an iomanX: AddDrv and DelDrv
# of the library ioman (as ps2sdk's bdmfs_fatfs)
CFLAGS_MODULE = -DSIO2HUB -DIOMANX_OLD_NAME_COMPATIBILITY=1 -DIOMANX_OLD_NAME_ADDDELDRV=1 -Wno-pointer-sign
SRCS   = sio2hub_hook.c mmce_sio2.c mmce_cmds.c mmce_fs.c mmceman.c

include ../../Rules.mk
