#!/usr/bin/env bash
set -euo pipefail

cli="${1:?path to cloud_redirect_cli}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
export HOME="$tmp/home"
export XDG_CONFIG_HOME="$tmp/config"
mkdir -p "$HOME"

expect_status() {
  local expected=$1 status=0
  shift
  "$@" || status=$?
  if [[ "$status" != "$expected" ]]; then
    printf 'Expected exit %s, got %s: %s\n' "$expected" "$status" "$*" >&2
    return 1
  fi
}

account=77
app=4026531841

# Old launch options use a failed readiness check to run the original command.
expect_status 1 "$cli" shortcut-ready

# Direct calls to the old wrapper still pass through arguments and exit status.
expect_status 24 "$cli" shortcut-run "$account" "$app" -- sh -c '
  test "$#" -eq 3 && test "$1" = "with space" && test -z "$2" && test "$3" = "--" || exit 99
  exit 24
' sh 'with space' '' --
expect_status 2 "$cli" shortcut-run "$account" "$app" --
expect_status 2 "$cli" shortcut-run "$account" "$app" sh -c 'exit 99'
expect_status 127 "$cli" shortcut-run "$account" "$app" -- "$tmp/no-such-command"
printf 'not executable\n' > "$tmp/not-executable"
expect_status 126 "$cli" shortcut-run "$account" "$app" -- "$tmp/not-executable"

test ! -e "$XDG_CONFIG_HOME/CloudRedirect"
echo "CLI legacy shortcut launch test passed"
