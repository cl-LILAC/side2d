.PHONY: all build daemon test test-headless test-integration lint install install-service switch-service restart-daemon deploy static static-all update clean help

PREFIX_BIN ?= $(HOME)/.local/bin
JOBS ?= 4

all: build

build:
	@SIDE2_RUN_TESTS=0 SIDE2_JOBS=$(JOBS) ./tools/build.sh

daemon:
	@SIDE2_RUN_TESTS=0 SIDE2_JOBS=$(JOBS) ./tools/build.sh

test:
	@SIDE2_RUN_TESTS=1 SIDE2_JOBS=$(JOBS) ./tools/build.sh

test-headless: test

lint:
	@SIDE2_JOBS=$(JOBS) ./tools/lint.sh

test-integration:
	@test -x build/side2d || $(MAKE) build
	@./tools/run-integration.sh build/side2d $(SUITES)

install: build
	@PREFIX_BIN="$(PREFIX_BIN)" ./tools/install-service.sh --no-systemd

install-service:
	@./tools/install-service.sh

switch-service:
	@./tools/install-service.sh --switch

restart-daemon:
	@systemctl --user restart side2d.service
	@$(PREFIX_BIN)/side2ctl status

deploy:
	@test -n "$(HOST)" || { echo "Usage: make deploy HOST=user@host"; exit 2; }
	@./tools/deploy-host.sh "$(HOST)"

static:
	@SIDE2_JOBS=$(JOBS) ./tools/build-rust-static.sh x86_64

static-all:
	@SIDE2_JOBS=$(JOBS) ./tools/build-rust-static.sh all

update:
	@git pull --ff-only
	@$(MAKE) install

clean:
	@rm -rf build build-daemon build-static rust/target

help:
	@printf '%s\n' \
	  'SIDE2 (Rust static musl) build targets:' \
	  '  make / make build      Build static musl dist/side2d (+ build/side2d alias)' \
	  '  make daemon            Alias for make build (headless daemon/CLI/updater/TUI)' \
	  '  make test              Build + run Cargo workspace test suite' \
	  '  make lint              Run clippy (compiler warnings and correctness lints are errors)' \
	  '  make test-integration  Run every tests/ integration suite against build/side2d (SUITES="a b" to pick)' \
	  '  make static            Build 100% static x86_64 musl dist/side2d' \
	  '  make static-all        Build 100% static x86_64 (dist/side2d) + aarch64 (dist/side2d-arm64)' \
	  '  make install           Build + install versioned release & ~/.local/bin symlinks' \
	  '  make install-service   Install & enable systemd --user side2d.service (KillMode=process)' \
	  '  make switch-service    Install release, stop any manual daemon, start/restart side2d.service' \
	  '  make restart-daemon    Zero-downtime restart of side2d.service (keeps held terminals alive)' \
	  '  make deploy HOST=...   Digest-verified release deploy + switch-service on HOST' \
	  '  make update            git pull --ff-only && make install' \
	  '  make clean             Remove build directories'
