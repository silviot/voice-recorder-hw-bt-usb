# E2E Test Suite Wrapper for Cassini OpenFW
# All build artifacts go strictly under $(OPENFW_E2E_BUILD)/openfw_e2e_suite/
#
# SPDX-License-Identifier: MIT

E2E_BUILD_BASE := $(or $(OPENFW_E2E_BUILD),/tmp/openfw_e2e_build)
E2E_SUITE_DIR  := $(E2E_BUILD_BASE)/openfw_e2e_suite

.PHONY: test tier1 tier2 tier3 tier4 clean

test:
	python3 run_e2e.py --all

tier1:
	python3 run_e2e.py --tier 1

tier2:
	python3 run_e2e.py --tier 2

tier3:
	python3 run_e2e.py --tier 3

tier4:
	python3 run_e2e.py --tier 4

clean:
	@if [ -f "$(E2E_SUITE_DIR)/.openfw_e2e_owner" ]; then \
		rm -rf "$(E2E_SUITE_DIR)"; \
		rmdir "$(E2E_BUILD_BASE)" 2>/dev/null || true; \
	else \
		echo "e2e clean: refusing to remove '$(E2E_BUILD_BASE)' without suite owner marker '$(E2E_SUITE_DIR)/.openfw_e2e_owner'" >&2; \
	fi
