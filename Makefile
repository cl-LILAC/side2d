.PHONY: all build daemon test test-headless install install-service switch-service restart-daemon deploy static update clean help

PREFIX_BIN ?= $(HOME)/.local/bin
JOBS ?= 4

all: build

build:
	@SIDE2_RUN_TESTS=0 SIDE2_JOBS=$(JOBS) ./tools/build.sh

daemon:
	@SIDE2_RUN_TESTS=0 SIDE2_BUILD_CLIENT=OFF SIDE2_BUILD_DIR=build-daemon SIDE2_JOBS=$(JOBS) ./tools/build.sh

test:
	@SIDE2_RUN_TESTS=1 SIDE2_JOBS=$(JOBS) ./tools/build.sh

test-headless:
	@SIDE2_RUN_TESTS=1 SIDE2_JOBS=$(JOBS) \
	  SIDE2_CTEST_ARGS='-E ^(fuzzy_picker|inline_diff|lsp_ui|mcp_ui|multi_window|pane_modules|shader_effects|terminal_overlays|modal_editor|syntax_render|multi_view|dogfood_shell|multi_host|vim_grammar|pane_navigation|active_tab_resume|editor_playtest|theme_playtest|folding_playtest|pane_windows|pane_actions|hints_and_views|harness_view)$$' \
	  ./tools/build.sh

install: build
	@mkdir -p "$(PREFIX_BIN)"
	@ln -sf "$(CURDIR)/dist/side2d" "$(PREFIX_BIN)/side2d"
	@ln -sf "$(CURDIR)/dist/side2d" "$(PREFIX_BIN)/side2ctl"
	@ln -sf "$(CURDIR)/dist/side2d" "$(PREFIX_BIN)/side2"
	@echo "Installed symlinks in $(PREFIX_BIN) -> $(CURDIR)/dist/side2d"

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
	  '  make install           Build + symlink side2d/side2ctl/side2 into ~/.local/bin' \
	  '  make install-service   Install & enable systemd --user side2d.service (KillMode=process)' \
	  '  make switch-service    Install unit, stop any manual daemon, start/restart side2d.service' \
	  '  make restart-daemon    Zero-downtime restart of side2d.service (keeps held terminals alive)' \
	  '  make deploy HOST=...   Atomically rsync dist/side2d + git pull + switch-service on HOST' \
	  '  make update            git pull --ff-only && make install' \
	  '  make daemon            Headless daemon-only native build (no SDL3/Vulkan needed)' \
	  '  make test              Build + run full CTest suite' \
	  '  make test-headless     Build + run headless CTest suite' \
	  '  make static            Build portable mostly-static dist/side2d in Fedora 41 container' \
	  '  make clean             Remove build directories'
