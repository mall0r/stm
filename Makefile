REPO_DIR := $(CURDIR)
BIN_DIR := $(HOME)/.local/bin
STM_BIN := $(REPO_DIR)/bin/stm
JOBS := $(shell nproc 2>/dev/null || echo 4)

CARGO ?= cargo
LUMEN_DIR := components/lumen
LUMEN_BIN := $(LUMEN_DIR)/bin/lumen

.PHONY: all build-stm build-slsteam build-cloudredirect build-lumen \
        install-bin install test test-lumen clean

all: build-slsteam build-cloudredirect build-lumen build-stm

build-stm:
	@mkdir -p $(REPO_DIR)/bin
	STM_DEFAULT_REPO_DIR=$(REPO_DIR) $(CARGO) build --release -p stm
	install -m 0755 $(REPO_DIR)/target/release/stm $(STM_BIN)

build-slsteam:
	$(MAKE) -C components/slsteam-moon -f build.mk -j$(JOBS)

build-cloudredirect:
	cmake -S components/cloudredirect-moon -B components/cloudredirect-moon/build-64 -DCMAKE_BUILD_TYPE=Release -DSTM_TEST_ISOLATED_CLOUD=OFF
	cmake --build components/cloudredirect-moon/build-64 --target cloud_redirect cloud_redirect_cli -j$(JOBS)

build-lumen:
	@mkdir -p $(LUMEN_DIR)/bin
	$(CARGO) build --release -p lumen
	install -m 0755 $(REPO_DIR)/target/release/lumen $(LUMEN_BIN)
	@echo "built $(LUMEN_BIN)"

install-bin: build-stm
	@mkdir -p $(BIN_DIR)
	install -m 0755 $(STM_BIN) $(BIN_DIR)/stm

install: all install-bin
	STM_REPO_DIR=$(REPO_DIR) $(BIN_DIR)/stm install

test:
	$(CARGO) test --workspace

test-lumen: build-lumen
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_about.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_slscheck.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_sandbox.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_peerauth.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_privatefs.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_cloudgames.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_cloudsettings.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_cloudbackup.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_token_store.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_cloudremote.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_inject.lua
	@if command -v node >/dev/null 2>&1; then \
		node $(LUMEN_DIR)/tools/test_cloud_remote_ui.js && \
		node $(LUMEN_DIR)/tools/test_cloud_backup_import_ui.js && \
		node $(LUMEN_DIR)/tools/test_library_shortcuts.js && \
		(cd $(LUMEN_DIR) && node tools/test_gamepad_toasts.js) && \
		node $(LUMEN_DIR)/tools/test_shortcut_cloud_status.js && \
		node --experimental-vm-modules $(LUMEN_DIR)/tools/test_shortcut_cloud_status_esm.js && \
		node $(LUMEN_DIR)/tools/test_manifest_pin_ui.js && \
		node $(LUMEN_DIR)/tools/test_updates_cache.js; \
	fi

clean:
	rm -rf $(REPO_DIR)/bin $(REPO_DIR)/target
	$(MAKE) -C components/slsteam-moon -f build.mk clean || true
	rm -rf components/cloudredirect-moon/build-64
	rm -rf $(LUMEN_DIR)/bin $(LUMEN_DIR)/*.o
