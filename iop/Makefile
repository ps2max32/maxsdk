# maxsdk's IOP modules, laid out as ps2sdk's iop/: <group>/<module>/{src,include}.
# What the EE and the IOP share is in ../common/include.
#
#   make [OUT=<dir>]    <dir>/*.irx

SUBDIRS = dev9/mxdev9 dev9/mxeth dev9/mxata tcpip/mxnet tcpip/mxfast tcpip/mxsock fs/mxio sio/mxmc sio/sio2hub sio/mx4sio_bd sio/mmceman usb/mxumass usb/mxpad sound/mxsnd vm/mxswap

all: $(SUBDIRS)
$(SUBDIRS):
	$(MAKE) -C $@

.PHONY: all $(SUBDIRS)
