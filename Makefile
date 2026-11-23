REPO_DIR := $(CURDIR)
BIN_DIR := $(HOME)/.local/bin
STM_BIN := $(REPO_DIR)/bin/stm
JOBS := $(shell nproc 2>/dev/null || echo 4)
GO_LDFLAGS := -s -w -X stm/internal/config.DefaultRepoDir=$(REPO_DIR)

# ── Lumen C/Lua runtime build settings ────────────────────────────────────
CC ?= cc
LUMEN_DIR := components/lumen
LUMEN_BIN := $(LUMEN_DIR)/bin/lumen
LUA_CFLAGS := $(shell pkg-config --cflags lua5.4 2>/dev/null || echo -I/usr/include/lua5.4)
LUA_LIBDIR := $(shell pkg-config --variable=libdir lua5.4 2>/dev/null)
LUA_A := $(firstword $(wildcard $(LUA_LIBDIR)/liblua5.4.a) \
                     $(wildcard /usr/lib/x86_64-linux-gnu/liblua5.4.a) \
                     $(wildcard /usr/lib/liblua5.4.a))
ifeq ($(LUA_A),)
LUA_LIBS := $(shell pkg-config --libs lua5.4 2>/dev/null || echo -llua5.4) -ldl
else
LUA_LIBS := $(LUA_A) -ldl
endif

STATIC_PREFIX ?= /opt/static
CURL_A := $(firstword $(wildcard $(STATIC_PREFIX)/lib/libcurl.a))
ifeq ($(CURL_A),)
CURL_CFLAGS := $(shell pkg-config --cflags libcurl 2>/dev/null)
CURL_LIBS := $(shell pkg-config --libs libcurl 2>/dev/null || echo -lcurl)
else
SSL_LIBDIR := $(firstword $(wildcard $(STATIC_PREFIX)/lib64) $(STATIC_PREFIX)/lib)
CURL_CFLAGS := -I$(STATIC_PREFIX)/include
CURL_LIBS := $(STATIC_PREFIX)/lib/libcurl.a $(SSL_LIBDIR)/libssl.a \
             $(SSL_LIBDIR)/libcrypto.a -lpthread
endif

LUMEN_SOCKET_SRC := $(addprefix $(LUMEN_DIR)/vendor/luasocket/, \
	luasocket.c timeout.c buffer.c io.c auxiliar.c compat.c \
	options.c inet.c usocket.c except.c select.c tcp.c udp.c)
LUMEN_CJSON_SRC := $(addprefix $(LUMEN_DIR)/vendor/lua-cjson/, \
	lua_cjson.c strbuf.c fpconv.c)
LUMEN_LFS_SRC := $(LUMEN_DIR)/vendor/luafilesystem/lfs.c
LUMEN_SRC := $(addprefix $(LUMEN_DIR)/src/, \
	main.c http_binding.c private_fs.c cainfo.c) \
	$(LUMEN_SOCKET_SRC) $(LUMEN_CJSON_SRC) $(LUMEN_LFS_SRC)
LUMEN_CFLAGS := -O2 -DLUASOCKET_DEBUG -DNDEBUG \
	-I$(LUMEN_DIR)/vendor/luasocket \
	-I$(LUMEN_DIR)/vendor/lua-cjson \
	-I$(LUMEN_DIR)/vendor/luafilesystem \
	$(CURL_CFLAGS) $(LUA_CFLAGS)

.PHONY: all build-stm build-slsteam build-cloudredirect build-lumen \
        install-bin install test test-lumen clean

all: build-slsteam build-cloudredirect build-lumen build-stm

build-stm:
	@mkdir -p $(REPO_DIR)/bin
	go build -ldflags "$(GO_LDFLAGS)" -o $(STM_BIN) ./cmd/stm

build-slsteam:
	$(MAKE) -C components/slsteam-moon -f build.mk -j$(JOBS)

build-cloudredirect:
	cmake -S components/cloudredirect-moon -B components/cloudredirect-moon/build-64 -DCMAKE_BUILD_TYPE=Release
	cmake --build components/cloudredirect-moon/build-64 --target cloud_redirect cloud_redirect_cli -j$(JOBS)

$(LUMEN_BIN): $(LUMEN_SRC)
	@mkdir -p $(LUMEN_DIR)/bin
	$(CC) $(LUMEN_CFLAGS) $(LUMEN_SRC) -o $(LUMEN_BIN) $(LUA_LIBS) $(CURL_LIBS) -lm
	@echo "built $(LUMEN_BIN)"

build-lumen: $(LUMEN_BIN)

install-bin: build-stm
	@mkdir -p $(BIN_DIR)
	install -m 0755 $(STM_BIN) $(BIN_DIR)/stm

install: all install-bin
	STM_REPO_DIR=$(REPO_DIR) $(BIN_DIR)/stm install

test:
	go vet ./cmd/... ./internal/...
	go test -count=1 ./cmd/... ./internal/...

test-lumen: build-lumen
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_about.lua
	@cd $(LUMEN_DIR) && LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_slscheck.lua
	@if command -v node >/dev/null 2>&1; then \
		node $(LUMEN_DIR)/tools/test_manifest_pin_ui.js && \
		node $(LUMEN_DIR)/tools/test_updates_cache.js; \
	fi

clean:
	rm -rf $(REPO_DIR)/bin
	$(MAKE) -C components/slsteam-moon -f build.mk clean || true
	rm -rf components/cloudredirect-moon/build-64
	rm -rf $(LUMEN_DIR)/bin $(LUMEN_DIR)/*.o
