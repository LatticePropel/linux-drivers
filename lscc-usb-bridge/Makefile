# SPDX-License-Identifier: GPL-2.0
#
# Build the Lattice USB I/O bridge modules against a kernel build tree.
#
#   make                      build for the running kernel
#   make KDIR=/path/to/linux  build against another kernel tree
#   sudo make install         install into /lib/modules/<kver>/extra + depmod
#   sudo make uninstall       remove the installed modules + depmod
#   make clean
#
# Cross-compiling (example for a 64-bit Raspberry Pi kernel):
#   make KDIR=/path/to/linux ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-

KVER            ?= $(shell uname -r)
KDIR            ?= /lib/modules/$(KVER)/build
INSTALL_MOD_DIR ?= extra
MODULES         := lscc-mfd i2c-lscc gpio-lscc lscc-uart

PWD := $(CURDIR)

.PHONY: all modules clean install uninstall

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

install: modules
	$(MAKE) -C $(KDIR) M=$(PWD) INSTALL_MOD_DIR=$(INSTALL_MOD_DIR) modules_install
	depmod -a $(KVER)

uninstall:
	for m in $(MODULES); do \
		rm -f /lib/modules/$(KVER)/$(INSTALL_MOD_DIR)/$$m.ko*; \
	done
	depmod -a $(KVER)
