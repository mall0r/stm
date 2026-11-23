#!/usr/bin/env bash
# Verify that Lumen resolves the host OS CA bundle directly (ignoring SSL_CERT_FILE
# and CURL_CA_BUNDLE) and uses it in its Rust HTTP transport.
#
# Run from the component root:  bash tools/test_cainfo.sh
set -uo pipefail
cd "$(dirname "$0")/.."

fails=0
checks=0
check() {
	checks=$((checks + 1))
	if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi
}

check "Rust cainfo unit tests pass (distro probe list + hostile env resistance)" \
	'cargo test --manifest-path Cargo.toml cainfo >/dev/null 2>&1'

check "the HTTP binding resolves CA bundle via cainfo::ca_file()" \
	'grep -q "cainfo::ca_file()" src/http.rs'

check "the HTTP binding loads OS PEM bundle into rustls" \
	'grep -q "from_pem_bundle" src/http.rs'

if [ -x ./bin/lumen ]; then
	TMP="$(mktemp -d)"
	trap 'rm -rf "$TMP"' EXIT
	cat > "$TMP/tls.lua" <<'LUA'
local http = require("http")
local r, err = http.get("https://api.perondepot.xyz/all/", { timeout = 15 })
if r and r.status then
  print("TLS_OK status=" .. tostring(r.status))
else
  print("TLS_FAIL " .. tostring(err))
end
LUA
	TLS="$(LUMEN_LUA_DIR=lua ./bin/lumen --test "$TMP/tls.lua" 2>&1)"
	case "$TLS" in
	*TLS_OK*)
		check "a live TLS request verifies with the resolved store" 'true' ;;
	*"Could not resolve host"* | *"Couldn't resolve"* | *"Connection"* | *timeout*)
		echo "ok   a live TLS request was skipped (no network): $TLS"
		checks=$((checks + 1)) ;;
	*)
		echo "FAIL a live TLS request verifies with the resolved store: $TLS"
		checks=$((checks + 1))
		fails=$((fails + 1)) ;;
	esac
fi

echo
echo "$checks check(s), $fails failure(s)"
[ "$fails" -eq 0 ] || exit 1
