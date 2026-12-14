# mx4sio_bd: the MX4SIO (an SD card adapter in memory card slot 2, SPI over the
# SIO2) block device driver for bdm, from ps2sdk's iop/sio/mx4sio_bd (as in
# neutrino's iop/mx4sio). The SIO2 lock is sio2hub's (src/sio2man_hook.c): it
# hides slot 2 from sio2man's users, so mcman sees no card there.

MODULE = mx4sio_bd
SRCS   = spi_sdcard_crc7.c spi_sdcard_driver.c crc16.c sio2man_hook.c mx4sio.c

include ../../Rules.mk
