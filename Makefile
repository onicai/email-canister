# Builds and tests. The toolchain is icpp-pro (see requirements.txt); its
# commands appear only here and in the build files.
#
# First time:     make build-all build-managers build-managers-test build-webmail build-relay-stub
# Day to day:     make build build-test build-managers build-managers-test build-webmail
# After changing vendor/, shims/ or src/store/sqlite_vfs.c: make build-all

SHELL := /bin/bash
TEST_IDENTITY ?= email-canister-test
LIBRARIES := sqlite3 libetpan charsets

.PHONY: build-all build-test-all build build-test build-manager build-manager-test build-creator build-creator-test build-managers build-managers-test build-webmail build-relay-stub library-stamps \
	test test-python test-native test-domain test-canister test-e2e test-bridge check-neutral webmail

# The libraries are built again only when the toolchain or their inputs
# changed: a stamp in the library folder holds a hash of both. A stamp, not
# file times, because a checkout or a restored cache resets those.
#   $(call with_libraries,<library folder>,<inputs>,<icpp build command>[,<more versions>])
inputs_hash = { icpp --version; $(2) find $(1) -type f ! -name '._*' -print0 | LC_ALL=C sort -z | xargs -0 shasum -a 256; } | shasum -a 256 | cut -c1-64
with_libraries = hash="$$($(call inputs_hash,$(2),$(4)))"; \
	if [ "$$(cat $(1)/built 2>/dev/null)" = "$$hash" ]; then to=mine-no-lib; else to=all; rm -f $(1)/built; fi; \
	$(3) --to-compile $$to && echo "$$hash" > $(1)/built

# The test build, with the libraries and the toolchain's own when they
# changed. icpp.toml and icpp-test.toml share the libraries.
LIBRARY_INPUTS := icpp.toml icpp-test.toml vendor shims src/store/sqlite_vfs.c
build-test-all:
	$(call with_libraries,build-library,$(LIBRARY_INPUTS),icpp build-wasm --config icpp-test.toml)

# Everything. The test build first: a build of everything empties build/.
build-all: build-test-all
	icpp build-wasm --to-compile mine-no-lib

# Our own code only; links the libraries built above
build:
	icpp build-wasm --to-compile mine-no-lib

# Another canister beside the backend, by its config. A build links every
# object file in build/, so the backend's go first, and this canister's after,
# also when its build failed or was interrupted.
build_beside = rm -f build/*.o; trap 'rm -f build/*.o' EXIT INT TERM; \
	icpp build-wasm --to-compile mine-no-lib --config $(1)

# The manager (manager/), with the libraries built above
build-manager:
	$(call build_beside,icpp-manager.toml --generate-bindings no)

# Adds the hook that makes a step fail; never deploy it
build-manager-test:
	$(call build_beside,icpp-manager-test.toml --generate-bindings no)

# The creator (creator/), which makes the canisters of new deployments, and its
# test build
build-creator:
	$(call build_beside,icpp-creator.toml --generate-bindings no)

build-creator-test:
	$(call build_beside,icpp-creator-test.toml --generate-bindings no)

# One after the other, also with make -j: they share build/
build-managers:
	$(MAKE) build-manager
	$(MAKE) build-creator

build-managers-test:
	$(MAKE) build-manager-test
	$(MAKE) build-creator-test

# The webmail as one wasm (webmail-canister/), with the normal webmail build
# inside, or the one in WEBMAIL_DIST. It needs npm ci in webmail/ first. Not
# from webmail/dist, which can hold the browser tests' build with its known keys.
build-webmail:
	mkdir -p build
ifndef WEBMAIL_DIST
	cd webmail && node node_modules/vite/bin/vite.js build --outDir ../build/webmail-dist --emptyOutDir
endif
	python vendor/certified-assets/tools/embed_assets.py $(or $(WEBMAIL_DIST),build/webmail-dist) build/webmail_files.cpp \
	  --name webmail_files --exclude .ic-assets.json5
	$(call build_beside,icpp-webmail.toml --generate-bindings no)

# The test build adds hooks that inject failures; never deploy it
build-test:
	icpp build-wasm --to-compile mine-no-lib --config icpp-test.toml

RELAY_STUB_LIBRARY_INPUTS := icpp.toml
build-relay-stub:
	cd test/relay_stub || exit 1; $(call with_libraries,build-library,$(RELAY_STUB_LIBRARY_INPUTS),icpp build-wasm)

# The stamps the library folders should hold, which CI keys its cache on
library-stamps:
	@$(call inputs_hash,$(LIBRARY_INPUTS)); \
	  $(call inputs_hash,$(NATIVE_LIBRARY_INPUTS),$(NATIVE_COMPILER)); \
	  cd test/relay_stub || exit 1; $(call inputs_hash,$(RELAY_STUB_LIBRARY_INPUTS))

# The generic build, configured into build/webmail, which icp.yaml deploys:
#   make webmail BACKEND=<backend id> [NETWORK=local|ic] [ORIGIN=https://…] [BRAND=<folder>]
NETWORK ?= local
webmail:
	@test -n "$(BACKEND)" || { echo "Usage: make webmail BACKEND=<backend id> [NETWORK=local|ic] [ORIGIN=https://…] [BRAND=<folder>]"; exit 1; }
	cd webmail && npm ci && npm run build
	node webmail/brand/brand.mjs --dist webmail/dist --out build/webmail --backend $(BACKEND) --network $(NETWORK) \
	  $(if $(ORIGIN),--origin $(ORIGIN)) $(if $(BRAND),--brand $(BRAND))

test: test-python test-native test-wasm-exports test-domain test-canister test-e2e

# Needs no replica
test-python:
	pytest test/test_announce_release.py test/test_build_config.py test/test_webmail_canister.py test/test_charsets.py test/test_check_method_lists.py test/test_check_neutral.py test/test_passed_tree.py test/test_pr_changes.py test/test_pre_push.py test/test_itip_fixtures.py test/test_itip_live.py

# Needs no replica: the test build on icpp's Mock IC, as a native executable
# (native/), in seconds. The libraries are built natively once, and again
# when the toolchain, the host's clang that builds them, or their inputs
# change, as for build-all.
NATIVE_LIBRARY_INPUTS := icpp-test.toml vendor shims src/store/sqlite_vfs.c
NATIVE_COMPILER := clang --version;
test-native:
	$(call with_libraries,build-library-native,$(NATIVE_LIBRARY_INPUTS),icpp build-native --config icpp-test.toml,$(NATIVE_COMPILER))
	./build-native/mockic.exe

# Needs no replica, only the builds: make build-all build-managers build-webmail build-relay-stub
test-wasm-exports:
	pytest test/test_wasm_exports.py

# Needs no replica: domain/domain.mjs, with Node's own test runner
test-domain:
	node --test test/domain/*.test.mjs

# Needs a local replica: icp network start -d
#   make test-canister [CANISTER_TESTS="<pytest paths and options>"]
CANISTER_TESTS ?= test/canister
test-canister:
	pytest --network=local --identity=$(TEST_IDENTITY) --durations=20 $(CANISTER_TESTS)

# E2E_ARGS passes options to Playwright, such as --shard=1/3
E2E_ARGS ?=
test-e2e:
	TEST_IDENTITY=$(TEST_IDENTITY) bash webmail/e2e/setup.sh
	cd webmail && npm run e2e -- $(E2E_ARGS)

# The relay bridge (bridge/) in a Caffeine-style app on PocketIC. Needs only
# Docker: it runs in a pinned container
test-bridge:
	test/bridge/run.sh

check-neutral:
	scripts/check-neutral.sh

# ---------------------------------------------------------------------------
# Static checks: formatters, linters and type checkers.
#   make all-static     formats in place, then lints: before a commit
#   make check-static   changes nothing and fails on any finding, as CI does
# clang-format comes with the toolchain's wasi-sdk. libetpan's code in shims/
# and the generated charset tables keep their own layout.
ifndef CLANG_FORMAT
CLANG_FORMAT := $(shell python -c "from icpp import config_default as c; print(c.WASI_SDK_COMPILER_ROOT / 'bin/clang-format')")
endif
CPP_FILES := $(filter-out shims/charset_tables.% shims/mailmime_helpers.c, \
	$(wildcard src/*/*.cpp src/*/*.h src/*/*.c native/*.cpp native/*.h manager/*.cpp manager/*.h creator/*.cpp creator/*.h webmail-canister/*.cpp webmail-canister/*.h \
	  test/relay_stub/*.cpp shims/*.c shims/*.h))
PYTHON_DIRS := test tools
# test/ is not a package, so pylint gets its files
PYLINT_PATHS := $(wildcard test/*.py) test/canister tools

.PHONY: all-static check-static cpp-format cpp-format-check python-format python-format-check \
	python-lint python-type webmail-format webmail-format-check webmail-lint webmail-type \
	clang-format-found

all-static: cpp-format python-format webmail-format python-lint python-type webmail-lint webmail-type

check-static: cpp-format-check python-format-check webmail-format-check \
	python-lint python-type webmail-lint webmail-type

cpp-format: clang-format-found
	$(CLANG_FORMAT) --style=file -i $(CPP_FILES)

cpp-format-check: clang-format-found
	$(CLANG_FORMAT) --style=file --dry-run --Werror $(CPP_FILES)

clang-format-found:
	@command -v "$(CLANG_FORMAT)" >/dev/null || { echo "no clang-format at '$(CLANG_FORMAT)': activate the Python env with the toolchain, then run: icpp install-wasi-sdk"; exit 1; }

python-format:
	python -m black $(PYTHON_DIRS)

python-format-check:
	python -m black --check $(PYTHON_DIRS)

python-lint:
	python -m pylint --jobs=0 --rcfile=.pylintrc $(PYLINT_PATHS)

python-type:
	python -m mypy --config-file .mypy.ini --strict $(PYTHON_DIRS)

webmail-format:
	cd webmail && npm run format

webmail-format-check:
	cd webmail && npm run format:check

webmail-lint:
	cd webmail && npm run lint

# The app, and the e2e tests with the build configs
webmail-type:
	cd webmail && npm run typecheck

# A variable's value, for .githooks/pre-push: make -s print-CPP_FILES
print-%:
	@echo '$($*)'

# ---------------------------------------------------------------------------
# Reproducible builds, as a release makes them. Results go to out/.
#   make docker-build-base      once: the pinned toolchain image (slow)
#   make docker-build           the wasms and the webmail, with their hashes
#   make release-zip            out/email-canister_v<version>.zip
COMPOSE := docker compose -f docker/docker-compose.yml
# Recorded in the provenance; -dirty when tracked files differ from the commit
export SOURCE_COMMIT := $(shell git rev-parse HEAD)$(shell git diff --quiet HEAD -- || echo -dirty)
# The canister docker-verify-wasm compares against
VERIFY_CANISTER ?=
VERIFY_NETWORK ?= ic

.PHONY: docker-build-base docker-build docker-build-wasm docker-build-webmail docker-verify-wasm docker-shell release-zip

docker-build-base:
	$(COMPOSE) build base

# The webmail's wasm last, in the image of the first one: it takes in the webmail
docker-build: docker-build-wasm docker-build-webmail
	$(COMPOSE) run --rm wasm bash scripts/build_webmail_wasm_docker.sh

docker-build-wasm:
	@# Docker's bind mount tags out/ with an extended attribute; on a drive
	@# without native attributes (exFAT) the next build cannot send the context
	@if [ "$$(uname)" = Darwin ] && test -d out; then xattr -c out; rm -f ._out; fi
	@# Created here, or Docker creates it owned by root on Linux
	mkdir -p out
	$(COMPOSE) build --no-cache wasm && $(COMPOSE) run --rm wasm

docker-build-webmail:
	mkdir -p out
	$(COMPOSE) run --rm webmail

# Rebuilds the wasm and compares it with what a canister runs
docker-verify-wasm: docker-build-wasm
	@test -n "$(VERIFY_CANISTER)" || { echo "Usage: make docker-verify-wasm VERIFY_CANISTER=<canister id>"; exit 1; }
	@deployed=$$(icp canister status $(VERIFY_CANISTER) --network $(VERIFY_NETWORK) --public 2>/dev/null | sed -n 's/.*[Mm]odule hash: *\(0x\)\{0,1\}\([0-9a-f]\{64\}\).*/\2/p'); \
	built=$$(cat out/email-canister.wasm.sha256); \
	echo "built:    $$built"; echo "deployed: $$deployed"; \
	test "$$built" = "$$deployed" && echo "match" || { echo "MISMATCH"; exit 1; }

docker-shell:
	$(COMPOSE) run --rm --entrypoint /bin/bash wasm

release-zip:
	scripts/make-release-zip.sh
