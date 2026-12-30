# Runs inside the SDCR checkout. APPLET points back to the MainOS installer;
# recovery/ and the SDK inputs below belong to the selected SDCR revision.
APP_UI := $(APPLET)/src/installer-ui
APP_RULES := $(lastword $(MAKEFILE_LIST))
# Both paths package the same checked release set. Only the fallback
# builds the two uImages, filesystem and metadata from the selected OTA.
APP_ASSETS := $(or $(SDCR_RELEASE),.build/dist)
APP_IMAGES := recovery-rootfs.squashfs recovery-kernel.bin
APP_RELEASE_FILES := $(addprefix $(APP_ASSETS)/,$(APP_IMAGES) stock-recovery-kernel.bin build-info.txt custom-spl-patch.bin SHA256SUMS)
CARD_APP := $(OUT)/card/$(NAME)
CARD_IMAGES := $(addprefix $(CARD_APP)/,$(APP_IMAGES))
ZIP := $(OUT)/$(NAME).zip
LIB := $(APPLET)/.build/usr/lib
TESTS := $(APPLET)/tests
APP_CFLAGS := $(ABI) -DSDCR_BUILD -DHAVE_STDINT_H -I$(OUT) -I$(APPLET)/src -I$(APPLET)/.build \
              -Ispl $(RFLAGS) $(UIFLAGS) $(LZOFLAGS)
APP_LINK := $(R)/evdev.o $(RLIBS) -pthread -Wl,--gc-sections,-rpath-link,$(LIB) \
            -L$(LIB) -l:libminizip.so.2.5 -l:libcrypto.so.1.1 -lm -ldl
APP_INPUTS := $(addprefix $(APPLET)/,$(APP_SOURCES)) $(APP_UI)/main.c $(APP_UI)/panel.c \
              $(APP_UI)/fonts.S recovery/platform.c recovery/backup.c $(INSPECT)
APP_DEPS := $(APP_INPUTS) $(wildcard $(APPLET)/src/*.h) $(APP_UI)/panel.h $(APP_RULES) \
            $(APPLET)/scripts/sdcr.mk $(APPLET)/Makefile $(OUT)/recovery-id.h $(R)/evdev.o $(RLIBS) \
            $(wildcard recovery/*.h) recovery/recovery.mk recovery/view.c

$(OUT) $(CARD_APP):
	mkdir -p $@

ifeq ($(SDCR_RELEASE),)
$(APP_RELEASE_FILES) &: $(RECOVERY) $(RECOVERY_KERNEL) $(STOCK_KERNEL) $(OTA_INFO) release.py
	$(OTA_PYTHON) release.py "$(STOCK)"
endif

$(CARD_IMAGES): $(CARD_APP)/%: $(APP_ASSETS)/% | $(CARD_APP)
	cp $< $@

$(OUT)/recovery-id.h: $(APP_RELEASE_FILES) spl/nand_profiles.h $(APPLET)/scripts/release_sdcr_installer.py | $(OUT)
	python3 $(APPLET)/scripts/release_sdcr_installer.py --header $(APP_ASSETS) $(SDCR_REV) > $@

$(CARD_APP)/$(NAME): $(APP_DEPS)
	$(CC) $(APP_CFLAGS) -s $(APP_INPUTS) $(APP_LINK) -o $@

$(ZIP): $(CARD_APP)/$(NAME) $(CARD_IMAGES) $(APPLET)/assets/app.json $(APPLET)/assets/icon.png
	cp $(APPLET)/assets/{app.json,icon.png} $(CARD_APP)/
	mkdir -p $(CARD_APP)/licenses
	cp $(R)/nunito/OFL.txt $(SDK)/freetype/FTL.TXT $(APPLET)/LICENSE $(LZO)/COPYING $(CARD_APP)/licenses/
	cp $(SDK)/lvgl/LICENSE $(CARD_APP)/licenses/LVGL.txt
	cp $(DRIVERS)/LICENSE $(CARD_APP)/licenses/lv_drivers.txt
	rm -f $@
	cd $(OUT)/card && zip -q $@ $(addprefix $(NAME)/,$(APP_IMAGES)) \
		$(NAME)/{app.json,icon.png,$(NAME),licenses/{LICENSE,FTL.TXT,OFL.txt,COPYING,LVGL.txt,lv_drivers.txt}}

.PHONY: package-applet check-applet
package-applet: $(ZIP)
	unzip -tq $(ZIP)
	set -eo pipefail; for image in $(APP_IMAGES); do \
		unzip -p $(ZIP) $(NAME)/$$image | cmp - $(APP_ASSETS)/$$image; \
	done
	readelf -h $(CARD_APP)/$(NAME) | grep -F 'little endian'
	readelf -h $(CARD_APP)/$(NAME) | grep -F 'nan2008, o32, mips32r2'
	readelf -l $(CARD_APP)/$(NAME) | grep -F '/lib/ld-linux-mipsn8.so.1'
	cd $(OUT) && sha256sum $(NAME).zip | tee $(NAME).zip.sha256

NAND_DEPS := $(TESTS)/test_nand.c $(addprefix $(APPLET)/src/,session.c nand.c device.c gpio.c squash.c) \
             $(wildcard $(APPLET)/src/*.h) recovery/boot-flag.h recovery/backup.h recovery/backup.c $(OUT)/recovery-id.h
$(OUT)/test_nand $(OUT)/test_handoff_writer: $(OUT)/%: $(TESTS)/%.c $(NAND_DEPS) $(APP_RULES) | $(OUT)
	$(HOSTCC) -I$(APPLET)/src -I$(OUT) -Ispl $(RFLAGS) -DSDCR_BUILD -DCARD='"card"' $< recovery/backup.c \
		$(APPLET)/src/gpio.c $(APPLET)/src/squash.c $(HOSTLINK) -o $@

$(OUT)/test_handoff_reader: $(TESTS)/test_handoff_reader.c tests/test_actions.c recovery/actions.c recovery/backup.c recovery/backup.h $(R)/inputs $(INSPECT) $(APP_RULES) | $(OUT)
	$(HOSTCC) -I. $(RFLAGS) $(LZOFLAGS) -DCARD='"card"' $< recovery/backup.c $(INSPECT) $(ENG)/squash.c $(HOSTLINK) -o $@

$(OUT)/test_applet: $(TESTS)/test_applet.c $(APP_DEPS)
	$(CC) $(APP_CFLAGS) -s $< $(filter-out $(APP_UI)/main.c,$(APP_INPUTS)) \
		-Wl,--wrap=platform_poll,--wrap=image_check_boot,--wrap=check_sdcr,--wrap=boot_sdcr \
		-Wl,--wrap=prepare_install,--wrap=reinstall_recovery,--wrap=restore_recovery,--wrap=export_spl,--wrap=reboot \
		$(APP_LINK) -o $@

# Smoke-test Recovery only when we built it ourselves. SDCR's standalone
# release, SPL, USB and hardware-model suites belong to the upstream CI.
ifeq ($(SDCR_RELEASE),)
check-applet: recovery-ui-test
ifeq ($(BUILD_RESCUE),1)
check-applet: rescue-kit
endif
endif
check-applet: package-applet $(OUT)/test_nand $(OUT)/test_handoff_writer $(OUT)/test_handoff_reader \
              $(R)/sample.squashfs $(R)/sample-recovery.squashfs $(OUT)/test_applet $(R)/test_fb.so
	cd $(APPLET) && python3 -m unittest discover -s tests -p test_sdcr_source.py
	$(OUT)/test_nand
	bash $(TESTS)/test_handoff.sh $(OUT)/test_handoff_writer $(OUT)/test_handoff_reader $(R)
	bash $(TESTS)/test_applet.sh $(ZIP) $(R) $(LIB) $(NAME) $(APP_ASSETS)/stock-recovery-kernel.bin \
		$(if $(SDCR_RELEASE),$(SDCR_RELEASE)/sdcr-rescue.zip,$(STOCK))
