# Local builds use the reviewed UI. Release builds select one immutable
# revision for the renderer, the handoff tests and Recovery itself.
SDCR_REV := ea1c3538646e5e569eb824ec239805c805fd9549
SDCR := .build/sdcr-$(SDCR_REV)
OUT := .build/sdcr

$(SDCR)/.source: | .build
	set -eo pipefail; mkdir -p $(@D); repo=../snowsky-disc-custom-recovery; \
	if ! git -C "$$repo" cat-file -e '$(SDCR_REV)^{commit}' 2>/dev/null; then \
		repo=.build/sdcr-source; git init -q --bare "$$repo"; \
		git -C "$$repo" fetch -q --depth=1 https://github.com/linuxct/snowsky-disc-custom-recovery.git $(SDCR_REV); \
	fi; \
	git -C "$$repo" archive $(SDCR_REV) | tar xf - -C $(@D); \
	git -C "$$repo" show -s --format=%ct $(SDCR_REV) > $@

# A published image is an input, never a Make target to regenerate.
# Both the package comparison and upstream QEMU tests use these exact bytes.
ifneq ($(SDCR_IMAGE),)
SDCR_ARGS := RECOVERY=$(SDCR_IMAGE) --old-file=$(SDCR_IMAGE)
else ifeq ($(SDCR_RELEASE),1)
SDCR_ARGS := release
endif

.PHONY: sdcr sdcr-test
sdcr sdcr-test: $(SDCR)/.source $(INSTALLER_INPUTS)
	+SOURCE_DATE_EPOCH=$$(< $<) $(MAKE) -C $(SDCR) -f Makefile -f $(abspath scripts/package-applet.mk) \
		CROSS=$(patsubst %gcc,%,$(abspath $(shell command -v $(CC)))) HOSTCC=$(HOSTCC) \
		APPLET=$(CURDIR) OUT=$(abspath $(OUT)) NAME=$(NAME) APP_SOURCES='$(INSTALLER)' \
		$(SDCR_ARGS) $(if $(filter sdcr-test,$@),check-applet,package-applet)
