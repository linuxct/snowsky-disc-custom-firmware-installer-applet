# Resolve SDCR once per invocation. Only the inner make receives the revision.
.PHONY: sdcr sdcr-test
sdcr sdcr-test &:
	python3 scripts/release_sdcr_installer.py --local $(if $(filter sdcr-test,$(MAKECMDGOALS)),sdcr-test,sdcr)

ifneq ($(filter _sdcr-package _sdcr-check _sdcr-host-test,$(MAKECMDGOALS)),)
ifeq ($(SDCR_REV),)
$(error Missing SDCR source revision)
endif
SDCR := .build/sdcr-$(SDCR_REV)

$(SDCR)/.source: | .build
	set -eo pipefail; mkdir -p $(@D); repo=../snowsky-disc-custom-recovery; \
	if ! git -C "$$repo" cat-file -e '$(SDCR_REV)^{commit}' 2>/dev/null; then \
		repo=.build/sdcr-source; git init -q --bare "$$repo"; \
		git -C "$$repo" fetch -q --depth=1 https://github.com/linuxct/snowsky-disc-custom-recovery.git $(SDCR_REV); \
	fi; \
	git -C "$$repo" archive $(SDCR_REV) | tar xf - -C $(@D); \
	git -C "$$repo" show -s --format=%ct $(SDCR_REV) > $@

.PHONY: _sdcr-package _sdcr-check _sdcr-host-test
_sdcr-host-test: $(SDCR)/.source
	+$(MAKE) test BACKUP_DIR=$(SDCR)/recovery

_sdcr-package _sdcr-check: $(SDCR)/.source $(INSTALLER_INPUTS)
	+SOURCE_DATE_EPOCH=$$(< $<) $(MAKE) -C $(SDCR) -f Makefile -f $(abspath scripts/package-applet.mk) \
		CROSS=$(patsubst %gcc,%,$(abspath $(shell command -v $(CC)))) HOSTCC=$(HOSTCC) \
		APPLET=$(CURDIR) OUT=$(abspath $(OUT)) NAME=$(NAME) APP_SOURCES='$(INSTALLER)' \
		$(if $(filter _sdcr-check,$@),check-applet,package-applet)
_sdcr-check: _sdcr-host-test
endif
