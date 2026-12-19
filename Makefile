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

.PHONY: all clean
all: $(NAME).zip

.build $(APP):
	mkdir -p $@

.build/libs: Makefile | .build
	set -o pipefail; git -C ../ota-automation archive $(REV) -- usr/lib/{libcrypto.so.1.1,libdisc_hw.so.1,libminizip.so.2.5,libminizip.so.2.9.1,libtinyalsa.so.1,libtinyalsa.so.1.1.1,libssl.so.1.1,libz.so.1,libz.so.1.2.11} | tar xf - -C .build
	touch $@

.build/mz.h: HASH := 38eb5852b507c7b12c2aaba18e9550295d35c04126e06ea945ca5a0234305a80
.build/mz_strm.h: HASH := a71808a5c867ab07972abe44f6b0c9fca775d8adac84bfea6f7c481a398ec0c6
.build/mz_zip.h: HASH := a6cfc97be23da857f362a6915a931ec9206f7fbe4468af5f8d2dd1c84a222acd
.build/mz_zip_rw.h: HASH := 37af4866b87424a4a4f6cb0b140a5205bc561dc1d9de0c4b56e1c6eca6af317d
.build/%.h: | .build
	curl -fsSL https://raw.githubusercontent.com/zlib-ng/minizip-ng/2.9.1/$*.h -o $@
	echo '$(HASH)  $@' | sha256sum -c -

$(APP)/$(NAME): app.c verify.c verify.h session.c session.h squash.c squash.h .build/libs .build/mz.h .build/mz_strm.h .build/mz_zip.h .build/mz_zip_rw.h $(SDK)/display.c $(SDK)/include/display.h $(SDK)/include/disc_hw.h Makefile | $(APP)
	$(CC) $(ABI) -Os -Wall -Wextra -Werror -D_FILE_OFFSET_BITS=64 -DHAVE_STDINT_H -I.build -I$(SDK)/include \
		app.c verify.c session.c squash.c $(SDK)/display.c -Wl,-rpath-link,$(LIB) -L$(LIB) -l:libdisc_hw.so.1 \
		-l:libminizip.so.2.5 -l:libcrypto.so.1.1 -s -o $@

recovery/recovery-ui: recovery/recovery-ui.c $(SDK)/display.c $(SDK)/include/display.h Makefile
	$(CC) $(ABI) -Os -Wall -Wextra -Werror -s -pthread -o $@ recovery/recovery-ui.c $(SDK)/display.c

$(APP)/$(RECOVERY): recovery/recovery-rootfs.squashfs recovery/recovery-ui | $(APP)
	cp recovery/recovery-rootfs.squashfs $@

$(APP)/icon.png: icon.png | $(APP)
	cp icon.png $@

$(NAME).zip: $(APP)/$(NAME) $(APP)/$(RECOVERY) app.json $(APP)/icon.png
	cp app.json $(APP)/
	rm -f $@
	cd card && zip -q ../$@ $(NAME)/{app.json,$(NAME),$(RECOVERY),icon.png}

clean:
	rm -rf .build
	rm -f $(APP)/$(NAME) $(APP)/$(RECOVERY) $(APP)/app.json $(APP)/icon.png $(NAME).zip recovery/recovery-ui
