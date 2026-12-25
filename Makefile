obj-m := legion-wmi-power.o

KVER := $(shell uname -r)
KDIR := /lib/modules/$(KVER)/build
PWD := $(shell pwd)
INSTALL	:= install

SYMBOL_FILE := Module.symvers

EXTRA_CFLAGS += -O2

ccflags-y += -D__CHECK_ENDIAN__

# Derive the module version from the Debian release metadata.
# Direct builds read debian/changelog; packaged DKMS sources only ship
# dkms.conf with PACKAGE_VERSION substituted by dh_dkms.
PKG_VERSION_CHANGELOG := $(shell sed -n '1s/^[^(]*(\([^)]*\)).*/\1/p' debian/changelog 2>/dev/null)
PKG_VERSION_DKMS := $(shell sed -n 's/^PACKAGE_VERSION="\([^#][^"]*\)"$$/\1/p' dkms.conf 2>/dev/null)
PKG_VERSION := $(strip $(if $(PKG_VERSION_CHANGELOG),$(PKG_VERSION_CHANGELOG),$(PKG_VERSION_DKMS)))

ifeq ($(PKG_VERSION),)
$(error Cannot determine module version from debian/changelog or dkms.conf)
endif

ccflags-y += -DLEGION_WMI_POWER_VERSION=\"$(PKG_VERSION)\"

# 

.PHONY: default
default:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

.PHONY: clean
clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

# 

.PHONY: modules_install
modules_install:
	$(INSTALL) -d /lib/modules/$(KVER)/drivers/platform/x86/
	$(INSTALL) -m 644 legion-wmi-power.ko /lib/modules/$(KVER)/drivers/platform/x86/

.PHONY: install
install: modules_install
	depmod -A
	modprobe legion-wmi-power

# 

.PHONY: modules_uninstall
modules_uninstall:
	rm -f /lib/modules/$(KVER)/drivers/platform/x86/legion-wmi-power.ko

.PHONY: uninstall
uninstall: modules_uninstall
	modprobe -r legion-wmi-power
	depmod -A

# 

.PHONY: purge
purge: uninstall clean
