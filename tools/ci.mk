# ---------------------------------------------------------------------------
# Automated test pipeline (included from the top-level Makefile)
# ---------------------------------------------------------------------------
#   make check-host       host C and Python regressions; no QEMU
#   make check-drivers    driver separation contract (tests/unit/driver-layout.sh)
#   make check-reference  host unit tests of drivers/reference/ (not in the image)
#   make check            fast hard gate: syntax, generated drift, hygiene,
#                         cargo check for both freestanding Rust crates
#   make check-lint       clippy/rustfmt baseline gate (fails on new issues)
#   make check-lint-update
#                         deliberately refresh tools/ci/lint-baseline.json
#   make check-format     clang-format baseline gate (fails on new issues)
#   make check-format-update
#                         refresh tools/ci/clang-format-baseline.json
#   make check-artifacts  artifact integrity and image content hygiene
#   make check-repro      two clean builds must hash identically
#   make smoke            build the live ISO, then a 300 s bounded QEMU boot
#   make pipeline / ci    run all stages in order and write out/ci/report.txt
#   make release-candidate   package HEAD locally (requires qemu-img)
#   make acceptance-report   summarize checklist evidence and blockers
#   make acceptance-gate     fail if checklist items remain unresolved
#
# The QEMU smoke test stops as soon as the desktop is up, but never runs for
# more than SMOKE_TIMEOUT seconds (hard-capped at 300 in ci_smoke.py).
#
# Precheck (scripts/precheck.py, also run by .github/workflows/precheck.yml):
#   make precheck         five stages over the changed files
#   make precheck-all     the same five stages over the whole tracked tree
#   make precheck-env / precheck-changes / precheck-static /
#        precheck-files / precheck-summary
#                         one stage each, in CI order; results accumulate in
#                         out/ci/precheck/ and the summary aggregates them
#
# Stage order: environment -> changes -> static-analysis -> file-integrity ->
# summary. Scope defaults to the changed files; set PRECHECK_SCOPE=all for the
# whole tree and PRECHECK_BASE=<rev> to reproduce a CI run exactly. Exit codes:
# 0 = all stages passed, 1 = a stage failed (blocked stages count as failed),
# 2 = usage/internal error.

PYTHON ?= python3
CI_DIR := out/ci
SMOKE_TIMEOUT ?= 300
SMOKE_SETTLE ?= 15
SMOKE_IMAGE ?= out/novus-live.iso

.PHONY: release-candidate acceptance-report acceptance-gate
release-candidate:
	$(PYTHON) scripts/release_candidate.py

acceptance-report acceptance-gate:
	$(PYTHON) scripts/release_acceptance.py $(if $(filter acceptance-gate,$@),--gate)

# Precheck scope and diff base. Both are read from the environment when set,
# so `PRECHECK_BASE=<sha> make precheck` reproduces the CI comparison.
PRECHECK_SCOPE ?= changed
PRECHECK_BASE ?=
PRECHECK_ARGS := --scope $(PRECHECK_SCOPE) \
                 $(if $(strip $(PRECHECK_BASE)),--base $(strip $(PRECHECK_BASE)),)

.PHONY: check-drivers check-reference check-host check check-version check-components check-svc check-mem check-memcalls check-proc check-proccalls check-time check-timecalls check-fs check-klog check-hw check-fileio check-update check-lint check-lint-update check-format \
        check-format-update check-artifacts check-repro smoke pipeline ci \
        precheck precheck-all precheck-env precheck-changes precheck-static \
        precheck-files precheck-summary

$(CI_DIR):
	mkdir -p $@

# Driver separation contract: directory skeleton, public headers, build wiring.
check-drivers: | $(CI_DIR)
	bash tests/unit/driver-layout.sh

check-host: check-drivers | $(CI_DIR)
	HOSTCC="$(HOSTCC)" $(PYTHON) scripts/ci_host.py

# Standalone reference drivers (drivers/reference/): not linked into the image,
# gated by their own host unit tests.
check-reference: | $(CI_DIR)
	bash drivers/reference/tests/run-all.sh

check: | $(CI_DIR)
	$(PYTHON) scripts/ci_check.py

check-version: | $(CI_DIR)
	$(PYTHON) scripts/check_version_consistency.py

# Component version manifest and bilingual Terms of Use wiring.
check-components: | $(CI_DIR)
	$(PYTHON) scripts/check_components.py

# Section 2.1: registry/transport parity, errno parity and validator gates,
# plus the host stress/fuzz selftest that produces out/ci evidence.
check-svc: | $(CI_DIR)
	$(PYTHON) scripts/check_svc_abi.py
	bash scripts/svc-abi-selftest.sh

# Section 2.2: mapping/heap/static gates plus the host soak and injection
# regression that writes out/ci/memory-selftest.log.
check-mem: | $(CI_DIR)
	$(PYTHON) scripts/check_mem.py
	bash scripts/memory-selftest.sh

# Section 2.7.3: memory-call ABI - eager anon mmap, contained user faults,
# full-copy fork isolation, graceful ENOMEM and zero-byte allocation. The
# many unimplemented POSIX memory calls are not asserted.
check-memcalls: | $(CI_DIR)
	$(PYTHON) scripts/check_memcalls.py
	bash scripts/memory-selftest.sh

# Section 2.3: process lifecycle, signals, waitpid, thread limits and the
# kernel work queue. The static gate checks the source wiring; the host
# self-test drives the signal and work-queue state machines.
check-proc: | $(CI_DIR)
	$(PYTHON) scripts/check_proc.py
	bash scripts/proc-selftest.sh

# Section 2.7.2: process/thread call ABI - fork/exec/wait/clone semantics,
# signal call registration and the shared error codes. Runtime signal
# delivery is covered by check-proc's host self-test.
check-proccalls: | $(CI_DIR)
	$(PYTHON) scripts/check_proccalls.py

# Section 2.4: exercise actual dispatch, scheduler, IRQ context and SNTP.
check-time: | $(CI_DIR)
	$(PYTHON) scripts/check_time.py

# Section 2.7.4: time-call ABI - clock_gettime/gettimeofday registration and
# semantics, monotonic immunity to wall-clock changes, the 2038 boundary, and
# the absence of the POSIX timer calls Novus does not implement.
check-timecalls: | $(CI_DIR)
	$(PYTHON) scripts/check_timecalls.py
	bash scripts/time-selftest.sh

# Section 2.5: mount safety, paths and names, allocation and crash recovery.
check-fs: | $(CI_DIR)
	@mkdir -p $(CI_DIR)/fs
	@set -e; for test in mountcfg-cycle vfs-mount-rename vfs-readonly vfs-trunc \
	    vfs-longpath sched ntfs-append ext4-blockmap ext4-inode-csum \
	    novusfs-bigwrite novusfs-fullvol novusfs-rename novusfs-dupname \
	    novusfs-wal-recovery novusfs-redo-retry novusfs-commit-fail novusfs-crash; do \
	  log=$(CI_DIR)/fs/$$test.log; \
	  if bash scripts/$$test-selftest.sh >"$$log" 2>&1; then \
	    printf "[PASS] %s: " "$$test"; tail -n 1 "$$log"; \
	  else cat "$$log"; exit 1; fi; \
	done

check-hw: | $(CI_DIR)
	@mkdir -p build/tests
	$(PYTHON) scripts/check_hw_matrix.py
	$(HOSTCC) -DNOVUS_HOSTED_BUILD=1 -Iarch/x86_64/include -Ikernel -Wall -Wextra -Werror \
	    scripts/hwcap-selftest.c -o build/tests/hwcap-selftest
	build/tests/hwcap-selftest

check-klog: | $(CI_DIR)
	@mkdir -p build/tests
	@set -e; for debug in 0 1; do \
	  $(HOSTCC) -DNOVUS_HOSTED_BUILD=1 -DCONFIG_NOVUS_LOG_DEBUG=$$debug \
	    -Iarch/x86_64/include -Ikernel -Wall -Wextra -Werror \
	    scripts/klog-selftest.c -o build/tests/klog-selftest-$$debug; \
	  build/tests/klog-selftest-$$debug; \
	done
	HOSTCC="$(HOSTCC)" bash scripts/klog-store-selftest.sh

# Builds an opt-in Live ISO; use plain `make iso` to restore release output.
check-fileio: check-svc check-hw | $(CI_DIR)
	$(MAKE) iso CONFIG_NOVUS_FILEIO_SELFTEST=y
	$(PYTHON) scripts/ci_smoke.py --require-marker "[iotest] PASS" --require-marker "[hwcap] PASS" --output $(CI_DIR)/fileio/guest --timeout $(SMOKE_TIMEOUT) --settle $(SMOKE_SETTLE)

check-update: | $(CI_DIR)
	bash scripts/novu-remote-selftest.sh

check-lint: | $(CI_DIR)
	$(PYTHON) scripts/ci_lint.py

check-lint-update: | $(CI_DIR)
	$(PYTHON) scripts/ci_lint.py --update-baseline

check-format: | $(CI_DIR)
	$(PYTHON) scripts/ci_format.py

check-format-update: | $(CI_DIR)
	$(PYTHON) scripts/ci_format.py --update-baseline

# Artifact checks need the images, so they run after the build stage.
check-artifacts: out/novus-live.iso | $(CI_DIR)
	$(PYTHON) scripts/artifact_check.py
	$(PYTHON) scripts/image_content_check.py

# Two clean builds must produce byte-identical artifacts. Slow (it builds
# twice), so it is a separate target rather than part of the pipeline.
check-repro:
	$(PYTHON) scripts/repro_check.py

smoke: $(SMOKE_IMAGE) | $(CI_DIR)
	$(PYTHON) scripts/ci_smoke.py --image $(SMOKE_IMAGE) --timeout $(SMOKE_TIMEOUT) --settle $(SMOKE_SETTLE) --output $(CI_DIR)/smoke

pipeline ci:
	$(PYTHON) scripts/ci_pipeline.py

# ---------------------------------------------------------------------------
# Precheck: the developer-facing gate, identical to the GitHub Actions run
# ---------------------------------------------------------------------------
precheck:
	$(PYTHON) scripts/precheck.py $(PRECHECK_ARGS)

precheck-all:
	$(PYTHON) scripts/precheck.py --scope all

precheck-env:
	$(PYTHON) scripts/precheck.py --stage environment

precheck-changes:
	$(PYTHON) scripts/precheck.py --stage changes $(PRECHECK_ARGS)

precheck-static:
	$(PYTHON) scripts/precheck.py --stage static-analysis $(PRECHECK_ARGS)

precheck-files:
	$(PYTHON) scripts/precheck.py --stage file-integrity $(PRECHECK_ARGS)

# Always runnable: it aggregates whatever stage JSON exists and fails when any
# stage failed or never ran, which is what makes the workflow job fail.
precheck-summary:
	$(PYTHON) scripts/precheck.py --stage summary
