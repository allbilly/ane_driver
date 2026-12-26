ifneq ($(KERNELRELEASE),)
ccflags-y += -I$(src)
obj-m := ane.o ane_dt.o
ane-y := ane_drv.o ane_dart.o ane_tm.o ane_guard.o ane_private.o ane_perf.o ane_boost.o
$(obj)/ane_dt.o: $(src)/overlay_blob.h
else
KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
DTC ?= dtc
PYTHON ?= python3
MODULE_DIR := /lib/modules/$(KVER)/extra/ane
DKMS_VERSION := $(shell sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' dkms.conf)
DKMS_SRC := $(DESTDIR)/usr/src/ane-$(DKMS_VERSION)
DKMS_FILES := Makefile dkms.conf ane.h ane_boost.c ane_dart.h ane_dart.c ane_tm.h ane_submit.h ane_drv.c ane_tm.c ane_guard.h ane_guard.c \
              ane_private.h ane_private.c ane_perf.h ane_perf.c ane_dt.c ane-overlay.dts embed-overlay.py 99-ane.rules

.PHONY: all check-kernel install uninstall clean
all: check-kernel overlay_blob.h
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

.PHONY: test dkms-source dkms-install dkms-remove
test:
	$(PYTHON) tests/timeline.py
	$(PYTHON) tests/matrix_confine.py
	@set -eu; tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	$(CC) -std=c11 -Wall -Wextra -Werror tests/submit.c -o "$$tmp/submit"; \
	"$$tmp/submit"; \
	$(CC) -std=c11 -Wall -Wextra -Werror tests/guard.c -lcrypto -o "$$tmp/guard"; \
	"$$tmp/guard"; \
	$(CC) -std=c11 -Wall -Wextra -Werror tests/private.c -lcrypto -o "$$tmp/private"; \
	"$$tmp/private"; \
	$(CC) -std=c11 -Wall -Wextra -Werror tests/confine.c -o "$$tmp/confine"; \
	"$$tmp/confine"; \
	$(CC) -std=c11 -Wall -Wextra -Werror tests/perf.c -o "$$tmp/perf"; \
	"$$tmp/perf"

# Never copy local binaries, previous kernel builds, Git metadata or logs.
dkms-source:
	test -n "$(DKMS_VERSION)"
	install -d "$(DESTDIR)/usr/src"
	mkdir -m 755 "$(DKMS_SRC)"
	install -m 644 $(DKMS_FILES) "$(DKMS_SRC)/"
	install -Dm 644 uapi/drm/ane_accel.h "$(DKMS_SRC)/uapi/drm/ane_accel.h"

dkms-install: check-kernel
	@test -z "$(DESTDIR)" && command -v dkms >/dev/null
	@if ls "$(MODULE_DIR)"/ane*.ko* >/dev/null 2>&1; then \
		echo "Manual ANE modules exist for $(KVER); do not mix installation methods." >&2; exit 1; fi
	$(MAKE) dkms-source
	dkms add -m ane -v $(DKMS_VERSION)
	dkms build -m ane -v $(DKMS_VERSION) -k "$(KVER)" --kernelsourcedir "$(KDIR)"
	dkms install -m ane -v $(DKMS_VERSION) -k "$(KVER)" --kernelsourcedir "$(KDIR)"
	install -Dm 644 99-ane.rules /etc/udev/rules.d/99-ane.rules
	udevadm control --reload-rules

dkms-remove:
	@test -z "$(DESTDIR)" && test -n "$(DKMS_VERSION)"
	dkms remove -m ane -v $(DKMS_VERSION) --all
	rm -f $(addprefix $(DKMS_SRC)/,$(DKMS_FILES)) "$(DKMS_SRC)/uapi/drm/ane_accel.h"
	rmdir "$(DKMS_SRC)/uapi/drm" "$(DKMS_SRC)/uapi" "$(DKMS_SRC)"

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
