#!/bin/sh
set -eu

# Steam Tool Manager (stm) installer (unified local monorepo)
# Repository: https://github.com/mall0r/stm

ARCH="$(uname -m)"
case "$ARCH" in
  x86_64|amd64)
    TARGET="stm-linux-amd64"
    ;;
  i386|i686)
    TARGET="stm-linux-i686"
    ;;
  *)
    printf "Error: Unsupported architecture '%s'.\n" "$ARCH" >&2
    printf "Steam, SLSsteam, and CloudRedirect require an x86 or x86_64 Linux environment.\n" >&2
    exit 1
    ;;
esac

BIN_DIR="$HOME/.local/bin"
DEST="$BIN_DIR/stm"
mkdir -p "$BIN_DIR"

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd || true)"

if [ -n "$SCRIPT_DIR" ] && [ -f "$SCRIPT_DIR/Cargo.toml" ] && [ -d "$SCRIPT_DIR/crates/stm" ]; then
  if ! command -v cargo >/dev/null 2>&1; then
    printf "Error: Rust/Cargo toolchain not found. Install 'cargo' to build stm locally from %s.\n" "$SCRIPT_DIR" >&2
    exit 1
  fi
  printf "Building Steam Tool Manager (stm) locally from %s...\n" "$SCRIPT_DIR"
  (
    cd "$SCRIPT_DIR"
    STM_DEFAULT_REPO_DIR="$SCRIPT_DIR" cargo build --release -p stm
    install -m 0755 "$SCRIPT_DIR/target/release/stm" "$DEST"
  )
else
  URL="https://github.com/mall0r/stm/releases/latest/download/$TARGET"
  printf "Downloading Steam Tool Manager (%s)...\n" "$TARGET"
  if command -v curl >/dev/null 2>&1; then
    curl -fsSL "$URL" -o "$DEST"
  elif command -v wget >/dev/null 2>&1; then
    wget -qO "$DEST" "$URL"
  else
    printf "Error: Neither curl nor wget was found. Please install either to proceed.\n" >&2
    exit 1
  fi
fi

chmod +x "$DEST"
printf "Successfully installed stm to %s\n" "$DEST"

# 1. Automatically configure systemd user session & Gamescope environment
ENV_DIR="$HOME/.config/environment.d"
mkdir -p "$ENV_DIR"
cat > "$ENV_DIR/60-stm.conf" << 'EOF2'
# Managed by stm (Steam Tool Manager)
PATH=${HOME}/.local/bin:${PATH}
EOF2
if [ -d /run/systemd/system ] && command -v systemctl >/dev/null 2>&1; then
  systemctl --user import-environment PATH >/dev/null 2>&1 || true
fi

# 2. Automatically ensure ~/.local/bin is in shell startup profiles (~/.bashrc, ~/.profile, ~/.zshrc)
ADD_PATH_LINE='export PATH="$HOME/.local/bin:$PATH"'
for prof in "$HOME/.bashrc" "$HOME/.profile" "$HOME/.zshrc"; do
  if [ -f "$prof" ] || [ "$(basename "$prof")" = ".profile" ] || [ "$(basename "$prof")" = ".bashrc" ]; then
    if ! grep -qs '\.local/bin' "$prof" 2>/dev/null; then
      printf "\n# Added by Steam Tool Manager (stm)\n%s\n" "$ADD_PATH_LINE" >> "$prof"
    fi
  fi
done

# Export for the remainder of this session
export PATH="$BIN_DIR:$PATH"

"$DEST" version
