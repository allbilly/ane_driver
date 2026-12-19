ifneq ($(KERNELRELEASE),)
ccflags-y += -I$(src)
obj-m := ane.o ane_dt.o
ane-y := ane_drv.o ane_tm.o
$(obj)/ane_dt.o: $(src)/overlay_blob.h
else
KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
DTC ?= dtc
PYTHON ?= python3
MODULE_DIR := /lib/modules/$(KVER)/extra/ane

.PHONY: all check-kernel install uninstall clean
all: check-kernel overlay_blob.h
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

check-kernel:
	@release=$$(cat "$(KDIR)/include/config/kernel.release") || exit 1; \
	if [ "$$release" != "$(KVER)" ]; then \
		echo "Kernel mismatch: requested $(KVER), $(KDIR) provides $$release" >&2; exit 1; \
	fi
	@test -s "$(KDIR)/Module.symvers" || { echo "Missing $(KDIR)/Module.symvers" >&2; exit 1; }

ane.dtbo: ane-overlay.dts Makefile
	$(DTC) -Wno-interrupts_property -Wno-interrupt_provider -Wno-power_domains_property -I dts -O dtb -o $@ $<

overlay_blob.h: ane.dtbo embed-overlay.py
	$(PYTHON) embed-overlay.py $< $@

install: all
	@for module in ane.ko ane_dt.ko; do \
		version=$$(modinfo -F vermagic "./$$module") || exit 1; \
		[ "$${version%% *}" = "$(KVER)" ] || { echo "$$module kernel mismatch" >&2; exit 1; }; \
	done
	install -d $(MODULE_DIR)
	install -m 644 ane.ko ane_dt.ko $(MODULE_DIR)/
	install -D -m 644 99-ane.rules /etc/udev/rules.d/99-ane.rules
	depmod -a $(KVER)
	udevadm control --reload-rules

uninstall:
	modprobe -r -i ane
	rm -f $(MODULE_DIR)/ane.ko $(MODULE_DIR)/ane_dt.ko
	rm -f /etc/udev/rules.d/99-ane.rules
	depmod -a $(KVER)
	udevadm control --reload-rules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f ane.dtbo overlay_blob.h
endif
