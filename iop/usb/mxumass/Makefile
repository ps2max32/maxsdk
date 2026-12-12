# mxumass: USB mass storage for bdm, from ps2sdk's usbmass_bd: a whole command
# goes to the USB driver at once, see src/usb_mass.c.
#
# Builds mxumass.irx and mxumass_mini.irx, the same without its messages (as
# ps2sdk's usbmass_bd_mini, for usbd_mini: neutrino).
#
# EXTRA_CFLAGS=-DUSB_MASS_FAULT=<1|2> OUT=<dir>: makes reads fail, to test the
# recovery (bad CBW, sector past the end); with -DUSB_MASS_FAULT_CMD=0x2a
# writes instead. Never for use.

ifndef MINI
MODULE = mxumass
CFLAGS_MODULE = -Isrc/include
else
MODULE = mxumass_mini
CFLAGS_MODULE = -Isrc/include -DMINI_DRIVER
endif
SRCS   = main.c usb_mass.c scsi.c

include ../../Rules.mk

ifndef MINI
all: mini
mini:
	$(MAKE) MINI=1
.PHONY: mini
endif
