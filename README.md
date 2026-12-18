# Steam Tool Manager (`stm`)

<p align="center">
  <img src=".github/logo.png" alt="stm logo" width="280" onerror="this.style.display='none'"/>
</p>

<p align="center">
  <strong>The unified, zero-root Linux orchestrator for SLSsteam, Lumen, LuaTools, and CloudRedirect.</strong>
</p>

<p align="center">
  <a href="https://github.com/mall0r/stm/releases"><img src="https://img.shields.io/github/v/release/mall0r/stm?style=for-the-badge&color=89b4fa&logo=github" alt="Release"/></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-AGPL--3.0-blue?style=for-the-badge&color=cba6f7" alt="License: AGPL-3.0"/></a>
  <a href="https://www.rust-lang.org"><img src="https://img.shields.io/badge/Rust-2021-DEA584?style=for-the-badge&logo=rust" alt="Rust"/></a>
  <a href="https://store.steampowered.com/steamos"><img src="https://img.shields.io/badge/SteamOS%20%7C%20Linux-Verified-a6e3a1?style=for-the-badge&logo=linux" alt="SteamOS Verified"/></a>
  <a href="https://github.com/mall0r/stm/releases"><img src="https://img.shields.io/badge/Arch-x86__64%20%7C%20i686-f38ba8?style=for-the-badge" alt="Architecture"/></a>
</p>

---

## Overview

Managing Steam extensions on Linux (SLSsteam, Lumen, LuaTools, CloudRedirect) has traditionally meant running fragile shell scripts that break after Steam updates, fail on 32-bit / 64-bit runtime changes, crash Cloud Saves, or cause permission issues on immutable distributions like SteamOS and Bazzite.

**stm** replaces messy bash scripts with a single compiled Rust binary that manages the entire lifecycle in user-space (`~/.local`). It handles architecture alignment, remote debugging orchestration, snapshot rollbacks, and self-healing diagnostics.

---

## Key Features

- 🛡️ **Zero Root (`~/.local`)**: Installs and operates strictly within your user directory. Never touches read-only system partitions. 100% safe for **Steam Deck (SteamOS)**, **Bazzite**, and standard desktop Linux distributions.
- ⚙️ **Automatic Architecture Alignment**: Automatically matches 64-bit (`steamrt64`) or 32-bit (`ubuntu12_32`) Steam client runtimes with matching ELF hook binaries (`.steam-enable-steamrt64-client` / `STEAM_FORCE_CLIENT`).
- ☁️ **In-House Patched CloudRedirect**: Bundles embedded 64-bit and 32-bit native fallbacks with in-house patches for container preload preservation and 64-bit achievement/save sync while respecting Steam's per-game Cloud toggle.
- 🎮 **Steam Deck & Gaming Mode Native**:
  - Automatically deploys systemd user overrides (`steam-launcher.service.d/60-stm.conf`) so SteamOS Gaming Mode never bypasses `stm`.
  - Configures `PlayNotOwnedGames` in SLSsteam so the green **Play** button appears instead of Purchase in GamepadUI.
  - Automatically handles **Decky Loader** coexistence (`SLSM_KEEP_CEF_8080=1` & `.decky_present`).
  - Cleans legacy `steam.cfg` update-inhibition directives that trigger SteamOS system updater **Error 40**.
- 📡 **Bleeding-Edge & Stable Channels**: Effortlessly switch between `stable` and `edge` channels (`stm channel edge`) to test cutting-edge upstream releases without editing config files.
- 🩺 **Self-Healing Diagnostics (`stm doctor` & `stm fix`)**:
  - Dynamically discovers active CEF remote debugging endpoints (including ephemeral ports like `60095` or standard `8080`).
  - Verifies hook ELF architectures, path precedence, and runtime permissions.
  - `stm fix` automatically repairs broken permissions, clears safe-mode crash loops, and re-aligns mismatched hooks.
- 📸 **Safety Snapshots & Instant Rollback**: Auto-creates a snapshot before modifying configurations or updating components. Restore anytime with `stm rollback`.
- 🕹️ **Vanilla Mode & Clean Purge**:
  - Run unmodified stock Steam on-demand with `steam --vanilla` or `stm launch --vanilla`.
  - Cleanly remove all hooks, shims, sidecars, and environment drop-ins with `stm purge` (your games and saves remain untouched).

---

## Quick Install & Build

All components (`stm`, `SLSsteam`, `CloudRedirect`, `Lumen`, and `LuaTools`) live and build inside this single repository.

### Build & Deploy Everything Locally (Recommended)

Building from source requires GNU Make, GCC/G++ with C++20 support, CMake 3.20+, a current Rust toolchain (Cargo), `pkg-config`, and the development packages for Lua 5.4, libcurl, and OpenSSL. For example, on Debian/Ubuntu, install the system dependencies with:

```sh
sudo apt install build-essential cmake pkg-config liblua5.4-dev libcurl4-openssl-dev libssl-dev
```

Run the build and installation as your regular user, without `sudo`:

```sh
git clone https://github.com/mall0r/stm.git
cd stm
make install
```

If a native compiler process is killed during the build, try `make install JOBS=2` to reduce the number of parallel C/C++ build jobs.

Common `Makefile` targets:
- `make` — compiles `SLSsteam`, 64-bit `CloudRedirect`, `Lumen`, and `bin/stm`.
- `make install` — builds all components, installs `~/.local/bin/stm`, and runs `stm install`.
- `make install-bin` — builds and installs only the `stm` CLI binary.
- `make test` — runs Rust workspace unit tests (`cargo test --workspace`).
- `make test-lumen` — runs Lumen Lua and JS unit tests.
- `make clean` — cleans build artifacts across all components.

### Standalone Installer Script

You can also install `stm` into `~/.local/bin` and configure `$PATH` via:

```sh
./install.sh
stm install
```

> **Note**: Ensure `~/.local/bin` is in your `$PATH`. `stm` automatically sets up `~/.config/environment.d/60-stm.conf` and profile exports on first run.

---

## Command Reference

| Command | Description |
| :--- | :--- |
| `stm install` | Auto-detect architecture and deploy/update all components (`SLSsteam`, `Lumen`, `LuaTools`, `CloudRedirect`). |
| `stm install --edge` | Install the latest components from the **bleeding-edge** channel. |
| `stm install i686` | Force installation for 32-bit Steam client runtime. |
| `stm update` | Check for and upgrade the `stm` binary. Use `stm install` to deploy components. |
| `stm channel [stable\|edge]` | View or switch active release channel. |
| `stm doctor` | Run full diagnostic suite (inspect CEF debug port, ELF hooks, SteamOS integration). |
| `stm fix` | Auto-repair package locks, permission bugs, update blockers, and hook alignment. |
| `stm launch` | Launch Steam with hooks and sidecars attached. |
| `stm launch --vanilla` | Launch stock Steam with all mods and hooks bypassed. |
| `stm proton scan <appid>` | Scan game for proxy DLLs & UE4/5 binaries requiring overrides. |
| `stm proton fix <appid>` | Auto-apply `WINEDLLOVERRIDES` and UE4/5 shipping redirection for a game. |
| `stm proton fix-all` | Batch scan and auto-configure overrides for all installed games. |
| `stm report` | Generate comprehensive, sanitized troubleshooting bundle (`stm-report.txt`). |
| `stm report --copy` | Generate diagnostic bundle and copy directly to clipboard for GitHub/Discord. |
| `stm logs [lines]` | Print sanitized recent SLSsteam hook logs directly to terminal. |
| `stm completion <shell>` | Generate native completion scripts (`bash`, `zsh`, `fish`). |
| `stm credits` | View upstream authors, research projects, and community testers. |
| `stm status` | Display installed component versions, active architecture, and health status. |
| `stm snapshot` | Create a point-in-time backup snapshot of all configurations and hooks. |
| `stm rollback` | Instantly revert to the previous snapshot. |
| `stm purge` | Remove all shims, sidecars, drop-ins, and hooks, cleanly restoring stock Steam. |
| `stm cheevo` | Auto-generate achievement schemas for all installed games (powered by SLS-AH). |
| `stm cheevo <appid>` | Generate achievement schema and stats tracking for a specific AppID. |
| `stm cheevo set-key <key>` | Save Steam Web API key for achievement schema generation. |
| `stm version` | Print version and active manifest information. |

---

## Release Channels

`stm` supports dual release channels to accommodate both stable users and testers:

- **`stable` (Default)**: Curated, heavily tested component versions pinned for stability and daily reliability.
- **`edge` (Bleeding-Edge)**: Frequently updated with upstream development releases for testers who want new features early.

### Switching Channels

```sh
# Switch to bleeding-edge channel
stm channel edge

# Update components to match the active channel
stm update

# Switch back to stable
stm channel stable
stm update
```

You can also install directly on a specific channel:
```sh
stm install --edge
```

---

## Steam Deck & SteamOS Integration

Steam Deck users frequently face issues when modding Steam due to immutable system updates and Gaming Mode bypasses. `stm` was built with first-class SteamOS support:

1. **Systemd Gaming Mode Drop-in**:
   SteamOS Gaming Mode starts Steam through `/usr/lib/steamos/steam-launcher`. `stm` automatically configures a user-level systemd drop-in (`~/.config/systemd/user/steam-launcher.service.d/60-stm.conf`) overriding `ExecStart` so Gaming Mode respects `~/.local/bin/steam`.
2. **Updater Error 40 Auto-Fix**:
   Legacy setup scripts left `BootStrapperInhibitAll=enable` in `steam.cfg`, which causes SteamOS **Settings -> System -> Check for Updates** to fail with Error 40 (`ERESULT_BLOCKED`). `stm` automatically strips these directives and keeps your client cleanly updatable.
3. **Decky Loader Coexistence**:
   `stm` detects Decky Loader installations (`homebrew/services/PluginLoader` or `~/.local/share/decky-loader`), exports `SLSM_KEEP_CEF_8080=1`, and writes `.decky_present` markers so SLSsteam does not break Decky's CEF debugging port.
4. **GamepadUI Play Button**:
   Ensures `PlayNotOwnedGames: yes` is enforced in `~/.config/SLSsteam/config.yaml`, activating the green **Play** button instead of "Purchase" in GamepadUI.
5. **Steam Launch Notifications & Version Status**:
   Whenever Steam starts (desktop or Gaming Mode), `stm` performs a lightweight version check and alerts you via desktop notification and native GamepadUI toast whether you are on the latest release or an update is available.
6. **Automatic Game Launch Achievement Sync**:
   Every time any game is launched, `stm`'s background watcher monitors Steam launch events and automatically generates missing achievement schemas (`UserGameStatsSchema_<AppID>.bin`) on the fly.

---

## Project Layout & Integrated Components

| Path | Language / Build | Description |
| :--- | :--- | :--- |
| `crates/stm` | Rust (`Cargo.toml`) | Core CLI, installer, launcher, doctor, proton overrides, and achievement generator |
| `components/slsteam-moon` | C++ (`build.mk`) | Native 64-bit Steam client hook, pattern refresher, and local achievement service |
| `components/cloudredirect-moon` | C++ (`CMakeLists.txt`) | 64-bit cloud save & achievement backup interceptor (with embedded 32/64-bit fallbacks in `crates/stm/assets/`) |
| `components/lumen` | Rust + Lua 5.4 + JS | Background CDP runtime daemon, Steam UI overlay, and Game Updates / Cloud Saves manager |
| `components/luatools-moon` | Lua + JS (`plugin/`) | LuaTools Steam store/library plugin assets |

### Integrated 64-bit CloudRedirect Fixes

`components/cloudredirect-moon` includes direct source-level fixes for modern 64-bit Steam (`steamrt64`):
1. **Container Preload Preservation**: Preserves hooks for Steam's pressure-vessel container supervisor.
2. **Per-Game Steam Cloud Toggle Compliance**: Leaves `CUserRemoteStorage::IsCloudEnabledForApp` unhooked so Steam's per-game Cloud toggle (`sharedconfig.vdf`) and SLSsteam's `DisableCloud` setting work natively.
3. **64-bit Achievement Hooks & Cloud Backup**: Intercepts and backs up local achievements alongside cloud saves.

### Per-game CloudRedirect and non-Steam saves

Lumen includes non-Steam shortcuts in Steam's **All Games** and **Installed** library views in Gaming Mode. They keep their original launch settings, artwork, and shortcut properties; the separate **Non-Steam** view is still available.

In **Lumen → Cloud Saves → Your games**, turn **Sync with CloudRedirect** off to bypass CloudRedirect for that game's saves. Steam games keep their previous behavior by default. This switch neither changes Steam's own Cloud setting nor deletes existing backups. Changes don't require a Steam restart; change the switch while the game is closed to avoid interrupting a sync already underway.

**Non-Steam playtime** is included in **Sync achievements and playtime**, even without a save folder. Use the same Steam account, storage provider and shortcut name on both PCs. CloudRedirect uses the same normalized name as portable saves (including a linked cloud name), not the machine-specific shortcut AppID. Give duplicate shortcuts distinct names. The first sync includes each PC's existing local minutes. Lumen shows the combined time on the game page without writing it back to Steam's local counter. The activity setting takes effect after restarting Steam.

**Non-Steam saves are off by default.** With the game closed, select the shortcut for your Steam account, enter the absolute Linux path to its dedicated save folder (inside the prefix for Proton), save the path and turn on **Sync with CloudRedirect**. The rule includes subfolders. Do not select an entire Proton prefix or a folder shared with another game. If you change a folder that Steam has already used, fully exit all Steam clients sharing that HOME before restarting.

On the supported Linux SteamRT64 build (`1794536281`), keep Steam Cloud enabled globally and in the shortcut's **Properties**. Launch through Steam as usual: Steam checks/downloads files before starting the game and uploads changes on exit. Desktop and Big Picture use Steam's own status, progress, retry and local/cloud conflict controls. CloudRedirect keeps the save folder's exact relative paths in `blobs/<relative path>/<sha1>`, alongside the standard `state.cloudredirect`, `cn.cloudredirect`, `root_token.cloudredirect` and `file_tokens.cloudredirect` on **your configured provider**, not Valve storage. It uses native Steam paths when possible; any required local link lives in XDG data, not directly in `$HOME`. There is no separate save launcher, ZIP backup or simulated indicator.

This requires matching SLSsteam, CloudRedirect and Lumen builds and a signed-in client. Unrecognized native builds do not enable shortcut sync. Existing backups are not migrated or deleted; an incompatible old manifest blocks sync rather than being overwritten. See [compatibility and validation](components/cloudredirect-moon/test/native_shortcut_cloud.md).

### Google Drive OAuth for STM releases

`stm install` (including `make install`) fetches the STM project's `gdrive-desktop-oauth.json` asset from the official GitHub release and installs it beside the CloudRedirect binaries. Lumen, the hook and the CLI use the same client. When upgrading a source installation, run `make install` from the updated checkout; `stm update` alone only updates the CLI. End users do not need to create a Google Cloud project or edit `config.json`: each user signs in to their own Google account in Lumen, and their tokens stay on that PC. Existing complete `gdrive_client_id` and `gdrive_client_secret` overrides take priority. If the download fails, STM keeps the last installed profile; without a managed profile or personal override, Google Drive is unavailable rather than falling back to another project's credentials. Other storage providers are unaffected.

Tokens already bound to the selected client continue to work. A token issued to a different client requires sign-in again; `drive.file` can make the old client's backup folders invisible to the new one, even on the same Google account. No OAuth change migrates or deletes old backups. Keep the old folder until you've verified or copied its contents.

**Maintainers:** enable the Google Drive API, configure the consent screen with `drive.file`, and create a Google OAuth client of type **Desktop app**. For a public release, set the external audience to **In production** and complete any Google verification the Console requires. Put the downloaded Desktop export (the `installed` JSON) in the repository's Actions secret `STM_PUBLIC_GDRIVE_DESKTOP_OAUTH_JSON` and publish a version tag. The release workflow extracts only the client ID and the Desktop `client_secret` parameter. **Both are public in the resulting asset**; Google treats Desktop OAuth clients as public and STM uses PKCE. Never supply a Web client secret, service account, API key or personal OAuth tokens. Keep using the same Desktop client across releases to preserve existing grants and folder visibility. The project quota is shared by all installations using that client. Refresh keeps sessions signed in until access is revoked, expires, or Google requires consent again.

---

## Diagnostics (`stm doctor`)

Run `stm doctor` anytime to verify your Steam installation:

```text
 ╭─ System Diagnostics & Health Check ─────────────────────
  ✔  Steam Root Directory: ~/.local/share/Steam
  ✔  Package Directory: Writable (updates permitted)
  ✔  Steam.cfg: Clean (no update inhibitors)
  ✔  CEF Remote Debugging: Marker present (.cef-enable-remote-debugging)
  ✔  CEF Debug Port (60095): OPEN & Responding (CDP Active)
  ✔  SLSsteam Hook: Installed (ELF 64-bit)
  ✔  CloudRedirect Hook: Installed (ELF 64-bit cloud sync)
  ✔  Lumen Runtime: Present & Executable
  ✔  LuaTools Plugin: Present
  ✔  Universal Launcher: Installed at ~/.local/bin/steam
  ✔  PATH Precedence: ~/.local/bin is present in $PATH
  ✔  Gaming Mode (GamepadUI): PlayNotOwnedGames enabled (Play button active)
  ✔  Session Environment: ~/.config/environment.d/60-stm.conf present (Gamescope/systemd support)
  ✔  Architecture Alignment: 64-bit hooks aligned with 64-bit Steam client runtime
 ╰────────────────────────────────────────────────────────╯

 ✔  All diagnostic checks passed! Your Steam installation is healthy.
```

If any diagnostic fails, simply run:
```sh
stm fix
```

---

## Achievement Generation (`stm cheevo`)

Games unlocked via SLSsteam require local achievement schema blueprints to display achievement lists, pop toasts in the Steam overlay, and register progress in the Steam Deck GamepadUI.

`stm` includes native, zero-dependency achievement schema generation based on the research and algorithms pioneered by **[niwia/SLSah](https://github.com/niwia/SLSah)**:

```sh
# 1. Save your free Steam Web API key (one-time setup)
# (Get a free key instantly at https://steamcommunity.com/dev/apikey)
stm cheevo set-key <YOUR_API_KEY>

# 2. Batch-generate schemas for all installed games
stm cheevo

# Or generate schema for a specific AppID (e.g. Portal)
stm cheevo 400
```

### How It Works Under the Hood
1. Queries achievement definitions (names, localized descriptions, icon hashes, hidden flags) via the official Steam Web API.
2. Encodes the definitions directly into Valve Binary VDF (`~/.local/share/Steam/appcache/stats/UserGameStatsSchema_<AppID>.bin`).
3. Creates the initial user stat tracking cache stub (`UserGameStats_<AccountID>_<AppID>.bin`) for all discovered local Steam accounts.
4. **100% Native & Password-Safe**: Implemented directly in Rust. Never prompts for your Steam password, token, or 2FA, and requires zero Python or external virtual environment dependencies.

---

## Proton & Wine Launch Subsystem (`stm proton`)

Windows proxy DLLs (such as `winmm.dll`, `version.dll`, `dxgi.dll`, OnlineFix, or Goldberg hooks) placed next to game executables are ignored by default under Proton/Wine because Wine treats them as internal built-in libraries. Games with proxy hooks will fail to load or connect unless configured with `WINEDLLOVERRIDES="...=n,b" %command%`.

`stm proton` automatically detects and fixes these issues across all installed Steam libraries:

```sh
# Scan a specific game directory for proxy DLLs & UE4/5 shipping binaries
stm proton scan <appid>

# Auto-apply WINEDLLOVERRIDES and UE4/5 redirection to an AppID
stm proton fix <appid>

# Scan and fix ALL installed games across all library folders in one command
stm proton fix-all

# Set or clear custom executable redirection (e.g. for UE4/UE5 games)
stm proton exe <appid> [relative-path-to-exe | --reset]

# Toggle individual DLL overrides
stm proton override <appid> <dll-name> [--enable | --disable]
```

### Unreal Engine 4/5 Shipping Executable Redirection
Games like *Phantom Blade Zero Demo* and other UE4/UE5 titles crash or fail to initialize when launched via the root launcher executable. `stm proton` automatically identifies the true shipping executable (e.g. `Binaries/Win64/*-Shipping.exe`) and writes an inline wrapper script into Steam Launch Options that safely redirects execution while preserving Steam runtime container arguments.

---

## Troubleshooting & Support Bundle (`stm report`)

When seeking help or debugging client issues, generating a sanitized diagnostic report is one command away:

```sh
# Generate diagnostic report and save to stm-report.txt
stm report

# Automatically copy the report to system clipboard (requires wl-clipboard or xclip)
stm report --copy

# View sanitized tail of SLSsteam logs directly in terminal
stm logs 50
```

`stm report` collects distribution details, kernel, CEF remote debugging status, hook ELF architectures and checksums, and the tail of `$XDG_STATE_HOME/SLSsteam/SLSsteam.log` (default `~/.local/state/SLSsteam/SLSsteam.log`) with all sensitive Steam tokens, account IDs, and email addresses automatically redacted.

---

## Shell Autocompletion (`stm completion`)

Generate native completion scripts for your favorite shell:

```sh
# Bash (temporary for current session or save to completions dir)
eval "$(stm completion bash)"
stm completion bash > ~/.local/share/bash-completion/completions/stm

# Zsh
stm completion zsh > ~/.zfunc/_stm

# Fish
stm completion fish > ~/.config/fish/completions/stm.fish
```

---

## Credits & Upstream Authors

Special thanks to the authors, researchers, and community contributors whose work makes this project possible:

### Upstream Creators & Core Engine
- **[Swwapys](https://github.com/swwayps)** – Creator of `slsteam-moon`, `lumen`, `cloudredirect-moon`, and `luatools-moon`.
- **[niwia](https://github.com/niwia)** – Creator of **[SLS-AH (SLSah)](https://github.com/niwia/SLSah)**; pioneered achievement schema extraction algorithms and Binary VDF encoding.
- **[Rafie-kun](https://github.com/Rafie-kun)** – Upstream maintainer and continuous community contributor.

### Research & Linux Gaming Ecosystem
- **[GreenVapor Linux](https://github.com/vaporgreen/greenvapor-linux)** – Pioneered research into Proton proxy DLL overrides (`WINEDLLOVERRIDES`), Unreal Engine 4/5 shipping binary redirection (*Phantom Blade Zero Demo*), and Linux gaming automation tooling.

### Community Testers Roll of Honor
Heartfelt thanks to the dedicated community testers who helped test, verify, and debug `stm` across diverse hardware and distributions:
- **`@orbit`**
- **`@lele`**
- **`@re_no_one`**
- **`@water`**
- **`@nightmare`**

---

## License

Distributed under the GNU Affero General Public License v3.0 ([AGPL-3.0](LICENSE)).
See [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) for third-party component and bundled library licenses.

---

*PS: AI was used to build parts of this tool. Do with that information what you will.*
