# SPDX-License-Identifier: GPL-2.0
# Out-of-tree Makefile for tcp_elastic_fec (Linux 4.19 .. 7.0+)

KVER   ?= $(shell uname -r)
KDIR   ?= /lib/modules/$(KVER)/build
PWD    := $(shell pwd)
MOD    := tcp_elastic_fec

# Auto-enable LLVM=1 when the target kernel was compiled with Clang,
# unless the caller explicitly passed LLVM= or CC=.
ifeq ($(origin LLVM), undefined)
ifeq ($(origin CC), default)
ifneq ($(shell grep -q '^CONFIG_CC_IS_CLANG=y' $(KDIR)/.config 2>/dev/null && echo y),)
LLVM := 1
endif
endif
endif

KBUILD_ARGS := -C $(KDIR) M=$(PWD)
ifdef LLVM
KBUILD_ARGS += LLVM=$(LLVM)
endif
ifneq ($(origin CC), default)
KBUILD_ARGS += CC=$(CC)
endif
ifdef ARCH
KBUILD_ARGS += ARCH=$(ARCH)
endif
ifdef CROSS_COMPILE
KBUILD_ARGS += CROSS_COMPILE=$(CROSS_COMPILE)
endif

.PHONY: all modules clean install uninstall load unload reload status help

all: modules

modules:
	$(MAKE) $(KBUILD_ARGS) modules

clean:
	$(MAKE) $(KBUILD_ARGS) clean

install: modules
	$(MAKE) $(KBUILD_ARGS) modules_install
	depmod -a $(KVER)

uninstall:
	rm -f /lib/modules/$(KVER)/extra/$(MOD).ko* /lib/modules/$(KVER)/updates/$(MOD).ko*
	depmod -a $(KVER)

load: modules
	insmod $(PWD)/$(MOD).ko

unload:
	rmmod $(MOD)

reload: unload load

status:
	@lsmod | grep -w $(MOD) || echo "$(MOD) is not loaded"
	@sysctl net.ipv4.tcp_available_congestion_control net.ipv4.tcp_congestion_control 2>/dev/null || true
	@test -r /sys/module/$(MOD)/parameters/stats && cat /sys/module/$(MOD)/parameters/stats || true

help:
	@echo "Targets:"
	@echo "  make [KDIR=/path/to/build] [LLVM=1]   Build $(MOD).ko (auto-detects Clang kernels)"
	@echo "  make clean                            Clean build artifacts"
	@echo "  make install                          Install module into /lib/modules and run depmod"
	@echo "  make uninstall                        Remove installed module and run depmod"
	@echo "  make load / unload / reload           Load/unload local $(MOD).ko"
	@echo "  make status                           Show module status, sysctl, and live counters"
