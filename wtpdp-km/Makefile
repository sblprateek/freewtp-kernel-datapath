# SPDX-License-Identifier: GPL-2.0
#
# Kbuild for wtpdp_km - in-kernel CAPWAP Local-MAC WTP data plane.
#
# Out-of-tree build (host kernel):
#   make
# Cross build against the QSDK kernel (from the OpenWrt build tree):
#   make KDIR=<linux build dir> ARCH=arm CROSS_COMPILE=arm-openwrt-linux-
# For QSDK packaging, wrap this in an OpenWrt kmod recipe (see ../openwrt/).

obj-m += wtpdp_km.o
wtpdp_km-objs := main.o genl.o tunnel.o capwap.o frag.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all clean
