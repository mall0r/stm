REPO_DIR := $(CURDIR)
BIN_DIR := $(HOME)/.local/bin
STM_BIN := $(REPO_DIR)/bin/stm
JOBS := $(shell nproc 2>/dev/null || echo 4)
GO_LDFLAGS := -s -w -X stm/internal/config.DefaultRepoDir=$(REPO_DIR)

.PHONY: all build-stm build-slsteam build-cloudredirect build-lumen install-bin install test clean

all: build-slsteam build-cloudredirect build-lumen build-stm

build-stm:
	@mkdir -p $(REPO_DIR)/bin
	go build -ldflags "$(GO_LDFLAGS)" -o $(STM_BIN) ./cmd/stm

build-slsteam:
	$(MAKE) -C components/slsteam-moon -j$(JOBS)

build-cloudredirect:
	cmake -S components/cloudredirect-moon -B components/cloudredirect-moon/build-64 -DCMAKE_BUILD_TYPE=Release
	cmake --build components/cloudredirect-moon/build-64 --target cloud_redirect cloud_redirect_cli -j$(JOBS)

build-lumen:
	$(MAKE) -C components/lumen

install-bin: build-stm
	@mkdir -p $(BIN_DIR)
	install -m 0755 $(STM_BIN) $(BIN_DIR)/stm

install: all install-bin
	STM_REPO_DIR=$(REPO_DIR) $(BIN_DIR)/stm install

test:
	go vet ./cmd/... ./internal/...
	go test -count=1 ./cmd/... ./internal/...

clean:
	rm -rf $(REPO_DIR)/bin
	$(MAKE) -C components/slsteam-moon clean || true
	rm -rf components/cloudredirect-moon/build-64
	$(MAKE) -C components/lumen clean || true
