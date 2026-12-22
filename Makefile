SHELL := /bin/bash
.DELETE_ON_ERROR:
SDK := ../snowsky-disc-sdk
# Use the local toolchain when present; otherwise fall back to a mips-linux-gnu-
# on PATH (how CI installs it via the k1-discovery tarball).
LOCAL_TC := ../snowsky_dump/tools/toolchain/mips-gcc720-glibc229/bin/mips-linux-gnu-
ifneq ($(wildcard $(LOCAL_TC)gcc),)
CROSS ?= $(LOCAL_TC)
else
CROSS ?= mips-linux-gnu-
endif
CC := $(CROSS)gcc
ABI := -EL -march=mips32r2 -mabi=32 -mhard-float -mfp64 -mnan=2008
REV := 1eda2e180b2697ed3a9184ac67c79c9ded631c1f
LIB := .build/usr/lib
NAME := disc-custom-firmware-installer
RECOVERY := recovery-rootfs.squashfs
APP := card/$(NAME)

ENGINE := src/session.c src/device.c src/gpio.c src/nand.c src/squash.c
ENGINE_HEADERS := src/session.h src/device.h src/gpio.h src/nand.h src/image.h
# The host tests and standalone SDK targets use the same SD card writer as SDCR.
BACKUP_DIR ?= ../snowsky-disc-custom-recovery/recovery
BACKUP_INPUTS := $(addprefix $(BACKUP_DIR)/,backup.c backup.h card.h)
SHARED := $(ENGINE) $(BACKUP_DIR)/backup.c src/ui.c $(SDK)/display.c
HEADERS := $(ENGINE_HEADERS) $(filter %.h,$(BACKUP_INPUTS)) src/ui.h $(SDK)/include/display.h
CFLAGS := $(ABI) -Os -Wall -Wextra -Werror -D_FILE_OFFSET_BITS=64 -ffunction-sections -fdata-sections -Isrc -I.build -I$(SDK)/include -I$(BACKUP_DIR)
LDLIBS := -Wl,--gc-sections,-rpath-link,$(LIB) -L$(LIB) -l:libcrypto.so.1.1
HOSTCC ?= cc
HOSTFLAGS := -std=gnu11 -D_FILE_OFFSET_BITS=64 -Os -Wall -Wextra -Werror

.PHONY: all clean test
all: .build/$(NAME).zip

.build $(APP):
	mkdir -p $@

.build/libs: Makefile scripts/archive.sh | .build
	bash scripts/archive.sh $(REV) usr/lib/{libcrypto.so.1.1,libdisc_hw.so.1,libminizip.so.2.5,libminizip.so.2.9.1,libtinyalsa.so.1,libtinyalsa.so.1.1.1,libssl.so.1.1,libz.so.1,libz.so.1.2.11}
	touch $@

.build/mz.h: HASH := 38eb5852b507c7b12c2aaba18e9550295d35c04126e06ea945ca5a0234305a80
.build/mz_strm.h: HASH := a71808a5c867ab07972abe44f6b0c9fca775d8adac84bfea6f7c481a398ec0c6
.build/mz_zip.h: HASH := a6cfc97be23da857f362a6915a931ec9206f7fbe4468af5f8d2dd1c84a222acd
.build/mz_zip_rw.h: HASH := 37af4866b87424a4a4f6cb0b140a5205bc561dc1d9de0c4b56e1c6eca6af317d
.build/%.h: | .build
	curl -fsSL https://raw.githubusercontent.com/zlib-ng/minizip-ng/2.9.1/$*.h -o $@
	echo '$(HASH)  $@' | sha256sum -c -

INSTALLER := src/installer.c src/verify.c $(ENGINE)
INSTALLER_INPUTS := $(INSTALLER) src/installer.h src/verify.h $(ENGINE_HEADERS) \
                    .build/libs .build/mz.h .build/mz_strm.h .build/mz_zip.h .build/mz_zip_rw.h

$(APP)/$(NAME): src/app.c $(INSTALLER_INPUTS) $(SHARED) $(HEADERS) .build/recovery-id.h $(SDK)/include/disc_hw.h Makefile | $(APP)
	$(CC) $(CFLAGS) -DHAVE_STDINT_H $(filter %.c,$^) $(LDLIBS) \
		-l:libdisc_hw.so.1 -l:libminizip.so.2.5 -s -o $@

recovery/recovery-ui: recovery/recovery-ui.c $(SHARED) $(HEADERS) .build/libs Makefile
	$(CC) $(CFLAGS) -s -o $@ recovery/recovery-ui.c $(SHARED) $(LDLIBS)

.build/stock-recovery.squashfs .build/build-info.txt &: scripts/stock_recovery.py scripts/archive.sh src/session.h | .build
	python3 scripts/stock_recovery.py

recovery/$(RECOVERY): .build/stock-recovery.squashfs recovery/recovery-ui recovery/S98FIIO_recovery scripts/build-recovery.sh src/session.h
	bash scripts/build-recovery.sh $< $@

$(APP)/$(RECOVERY): recovery/$(RECOVERY) | $(APP)
	cp $< $@

.build/recovery-id.h: $(APP)/$(RECOVERY) | .build
	digest=$$(sha256sum $<) && printf '#define PACKAGED_RECOVERY_SHA "%s"\n' "$${digest%% *}" > $@

.build/test_image: tests/test_image.c src/squash.c src/image.h Makefile | .build
	$(HOSTCC) $(HOSTFLAGS) $< -lcrypto -o $@

.build/test_nand: tests/test_nand.c $(ENGINE) $(ENGINE_HEADERS) $(BACKUP_INPUTS) Makefile | .build
	$(HOSTCC) $(HOSTFLAGS) -Isrc -I$(BACKUP_DIR) -DCARD='"card"' $< $(BACKUP_DIR)/backup.c src/gpio.c src/squash.c -lcrypto -o $@

.build/test_power: tests/test_power.c tests/power_lines.h src/device.c src/gpio.c src/device.h src/gpio.h src/session.h Makefile | .build
	$(HOSTCC) $(HOSTFLAGS) $< -o $@

ifeq ($(wildcard $(BACKUP_DIR)/backup.c)$(filter command%,$(origin BACKUP_DIR)),)
test:
	+$(MAKE) _sdcr-host-test SDCR_REV=$$(python3 -c 'from scripts.release_sdcr_installer import resolve_source; print(resolve_source()[1])')
else
test: .build/test_image .build/test_nand .build/test_power
	.build/test_image
	.build/test_nand
	.build/test_power
endif

.build/$(NAME).zip: sdcr
include scripts/sdcr.mk

clean:
	rm -rf .build
	rm -f $(APP)/$(NAME) $(APP)/$(RECOVERY) $(APP)/app.json $(APP)/icon.png recovery/recovery-ui
