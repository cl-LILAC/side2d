.PHONY: all build daemon test test-headless install install-service switch-service restart-daemon deploy static update clean help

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
	@./tools/build-static.sh

update:
	@git pull --ff-only
	@$(MAKE) install

clean:
	@rm -rf build build-daemon build-static

help:
	@printf '%s\n' \
	  'SIDE2 build targets:' \
	  '  make / make build      Incremental native build -> dist/side2d (auto-bootstraps .tools/)' \
	  '  make install           Build + install versioned release & ~/.local/bin symlinks' \
	  '  make install-service   Install & enable systemd --user side2d.service (KillMode=process)' \
	  '  make switch-service    Install release, stop any manual daemon, start/restart side2d.service' \
	  '  make restart-daemon    Zero-downtime restart of side2d.service (keeps held terminals alive)' \
	  '  make deploy HOST=...   Digest-verified release deploy + switch-service on HOST' \
	  '  make update            git pull --ff-only && make install' \
	  '  make daemon            Alias for make build (headless daemon/CLI/TUI)' \
	  '  make test              Build + run full headless CTest suite' \
	  '  make test-headless     Alias for make test' \
	  '  make static            Build portable headless mostly-static dist/side2d in Fedora 41 container' \
	  '  make clean             Remove build directories'
