#!/usr/bin/env bash
set -euo pipefail

cli="${1:?path to cloud_redirect_cli}"
library="${2:?path to cloud_redirect.so}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

# STM installs the CLI and its matching native library side by side. Run the
# moved pair from elsewhere without build-tree library search paths or user
# config; this catches missing exports and mixed ELF classes as well as layout.
mkdir -p "$work/installed pair" "$work/cwd" "$work/config/CloudRedirect" "$work/home" "$work/provider/77/42"
cp -p -- "$cli" "$work/installed pair/cloud_redirect_cli"
cp -p -- "$library" "$work/installed pair/cloud_redirect.so"
printf x > "$work/provider/77/42/test.sav"
printf '{"provider":"folder","sync_folder_path":"%s"}\n' "$work/provider" \
  > "$work/config/CloudRedirect/config.json"

cd "$work/cwd"
run_cli() {
    env -i PATH=/usr/bin:/bin HOME="$work/home" XDG_CONFIG_HOME="$work/config" \
        XDG_DATA_HOME="$work/data" XDG_STATE_HOME="$work/state" XDG_CACHE_HOME="$work/cache" \
        "$work/installed pair/cloud_redirect_cli" "$@"
}
json="$(run_cli list-remote-app-ids folder 77 | awk '/^\{.*\}$/ { value=$0 } END { print value }')"
printf '%s\n' "$json" | grep -q '"success":true'
printf '%s\n' "$json" | grep -q '"42"'

# A custom-token file may be nested below the config directory. Resolve both
# the credential file and OAuth client from the same config, without any API IO.
mkdir "$work/config/CloudRedirect/oauth"
printf '%s\n' '{"provider":"gdrive","token_paths":{"gdrive":"oauth/test.json"},"gdrive_client_id":"test-client","gdrive_client_secret":"test-secret"}' \
    > "$work/config/CloudRedirect/config.json"
printf '%s\n' '{"refresh_token":"synthetic","oauth_client_id":"test-client"}' \
    > "$work/config/CloudRedirect/oauth/test.json"
json="$(run_cli auth-status gdrive | awk '/^\{.*\}$/ { value=$0 } END { print value }')"
printf '%s\n' "$json" | grep -q '"authenticated":true'
printf '%s\n' '{"refresh_token":"synthetic","oauth_client_id":"previous-client"}' \
    > "$work/config/CloudRedirect/oauth/test.json"
status=0
json="$(run_cli auth-status gdrive | awk '/^\{.*\}$/ { value=$0 } END { print value }')" || status=$?
test "$status" -eq 1
printf '%s\n' "$json" | grep -q '"authenticated":false'

# Fresh installations use the exact same managed client without a local override.
mkdir -p "$work/home/.local/share/CloudRedirect"
printf '%s\n' '{"client_id":"stm-fixture.apps.googleusercontent.com","client_secret":"desktop-fixture"}' \
    > "$work/home/.local/share/CloudRedirect/gdrive-desktop-oauth.json"
printf '%s\n' '{"provider":"gdrive","token_paths":{"gdrive":"oauth/test.json"}}' \
    > "$work/config/CloudRedirect/config.json"
printf '%s\n' '{"refresh_token":"synthetic","oauth_client_id":"stm-fixture.apps.googleusercontent.com"}' \
    > "$work/config/CloudRedirect/oauth/test.json"
json="$(run_cli auth-status gdrive | awk '/^\{.*\}$/ { value=$0 } END { print value }')"
printf '%s\n' "$json" | grep -q '"authenticated":true'

rm "$work/home/.local/share/CloudRedirect/gdrive-desktop-oauth.json"
status=0
json="$(run_cli auth-status gdrive | awk '/^\{.*\}$/ { value=$0 } END { print value }')" || status=$?
test "$status" -eq 1
printf '%s\n' "$json" | grep -q '"authenticated":false'
printf '%s\n' '{"refresh_token":"synthetic","oauth_client_id":"stm-fixture.apps.googleusercontent.com"}' \
    | cmp - "$work/config/CloudRedirect/oauth/test.json"

# Default tokens_gdrive.json must always come from the configured file path on disk
# (never shadowed by a host Secret Service entry and respecting sign-out removal).
printf '%s\n' '{"provider":"gdrive","gdrive_client_id":"disk-client","gdrive_client_secret":"disk-secret"}' \
    > "$work/config/CloudRedirect/config.json"
printf '%s\n' '{"refresh_token":"fresh-disk-token","oauth_client_id":"disk-client"}' \
    > "$work/config/CloudRedirect/tokens_gdrive.json"
json="$(run_cli auth-status gdrive | awk '/^\{.*\}$/ { value=$0 } END { print value }')"
printf '%s\n' "$json" | grep -q '"authenticated":true'
rm "$work/config/CloudRedirect/tokens_gdrive.json"
status=0
json="$(run_cli auth-status gdrive | awk '/^\{.*\}$/ { value=$0 } END { print value }')" || status=$?
test "$status" -eq 1
printf '%s\n' "$json" | grep -q '"authenticated":false'

echo "cli packaging test passed"
