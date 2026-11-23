#!/usr/bin/env bash
# ============================================================================
# slsteam-moon local auto-fix (unified stm repository)
#
# Repairs the local slsteam-moon / CloudRedirect / Lumen / LuaTools stack
# using this unified local repository via `stm install && stm fix`, then
# relaunches Steam via `stm launch`. Never downloads from external upstream
# repositories.
# ============================================================================
set -u

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/../.." && pwd -P)"

if [ -t 1 ] && [ -z "${NO_COLOR:-}" ] && [ "${TERM:-dumb}" != "dumb" ]; then
	BOLD=$'\033[1m'; NC=$'\033[0m'
	BLUE=$'\033[38;5;75m'; GREEN=$'\033[38;5;114m'; RED=$'\033[38;5;203m'; YEL=$'\033[38;5;221m'
else
	BOLD=""; NC=""; BLUE=""; GREEN=""; RED=""; YEL=""
fi
info()  { echo -e "${BLUE}→${NC} $1"; }
ok()    { echo -e "${GREEN}✓${NC} $1"; }
warn()  { echo -e "${YEL}⚠${NC} $1"; }
err()   { echo -e "${RED}✗${NC} $1" >&2; }
pause() { read -rp "Press Enter to close this window… " _ 2>/dev/null || true; }
die()   { err "$1"; pause; exit 1; }

if [ "${AUTOFIX_LIB_ONLY:-0}" = 1 ]; then
	return 0 2>/dev/null || exit 0
fi

echo -e "${BOLD}${BLUE}◯  stm local auto-fix${NC}"
echo

STM_BIN="$(command -v stm 2>/dev/null || true)"
if [ -z "$STM_BIN" ] && [ -x "$HOME/.local/bin/stm" ]; then
	STM_BIN="$HOME/.local/bin/stm"
elif [ -z "$STM_BIN" ] && [ -x "$REPO_ROOT/bin/stm" ]; then
	STM_BIN="$REPO_ROOT/bin/stm"
fi

if pgrep -x steam >/dev/null 2>&1; then
	info "Stopping Steam before repairing local hooks..."
	pkill -x steam 2>/dev/null || true
	for _ in 1 2 3 4 5; do
		pgrep -x steam >/dev/null 2>&1 || break
		sleep 1
	done
fi

if [ -n "$STM_BIN" ]; then
	if [ -d "$REPO_ROOT/components" ]; then
		export STM_REPO_DIR="$REPO_ROOT"
	fi
	info "Running local repair: $STM_BIN install && $STM_BIN fix"
	"$STM_BIN" install && "$STM_BIN" fix || die "stm local auto-fix failed."
elif [ -x "$REPO_ROOT/install.sh" ]; then
	info "stm binary not installed yet; running local $REPO_ROOT/install.sh"
	bash "$REPO_ROOT/install.sh" || die "Local install.sh failed."
	STM_BIN="$HOME/.local/bin/stm"
else
	die "stm binary not found. Build/install from your local stm repository with 'make install'."
fi

echo
ok "Local stack repaired from unified repository."

if [ -z "${DISPLAY:-}" ] && [ -z "${WAYLAND_DISPLAY:-}" ]; then
	warn "No graphical session detected — start Steam yourself with 'stm launch'."
elif [ -n "$STM_BIN" ] && [ -x "$STM_BIN" ]; then
	info "Restarting Steam via stm launch..."
	setsid nohup "$STM_BIN" launch >/dev/null 2>&1 < /dev/null &
	ok "Steam is starting. Give it a moment to load."
else
	warn "Start Steam with 'stm launch' to finish."
fi

echo
pause
