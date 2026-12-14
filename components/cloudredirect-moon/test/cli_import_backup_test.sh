#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cli="${1:-$root/cloud_redirect_cli}"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

home="$work/home"
sync_dir="$work/sync-folder"
mkdir -p "$home/.config/CloudRedirect" "$sync_dir"
printf '{"provider":"folder","sync_folder_path":"%s"}\n' "$sync_dir" \
  > "$home/.config/CloudRedirect/config.json"

python3 - "$work" <<'PY'
import hashlib, json, os, sys, zipfile

work = sys.argv[1]

def sha1(data: bytes) -> str:
    return hashlib.sha1(data).hexdigest()

# 1) CloudRedirect/<SteamID>/<AppID>/ backup
save_a = b"save-a-v1"
sha_a = sha1(save_a)
state_1 = {
    "v": 2,
    "cn": 2,
    "files": {
        "slot1.sav": {"sha": sha_a, "ts": 1700000100, "size": len(save_a)},
    },
}
with zipfile.ZipFile(os.path.join(work, "backup_prefixed.zip"), "w") as zf:
    zf.writestr("CloudRedirect/77/42/state.cloudredirect", json.dumps(state_1))
    zf.writestr(f"CloudRedirect/77/42/blobs/slot1.sav/{sha_a}", save_a)

# 2) Direct <SteamID>/<AppID>/ backup with newer save, older save, and equal-ts conflict
save_a_newer = b"save-a-v2-newer"
sha_a_newer = sha1(save_a_newer)
save_b = b"save-b-initial"
sha_b = sha1(save_b)
state_2 = {
    "v": 2,
    "cn": 10,
    "files": {
        "slot1.sav": {"sha": sha_a_newer, "ts": 1700000500, "size": len(save_a_newer)},
        "slot2.sav": {"sha": sha_b, "ts": 1700000200, "size": len(save_b)},
    },
}
with zipfile.ZipFile(os.path.join(work, "backup_direct.zip"), "w") as zf:
    zf.writestr("77/42/state.cloudredirect", json.dumps(state_2))
    zf.writestr(f"77/42/blobs/slot1.sav/{sha_a_newer}", save_a_newer)
    zf.writestr(f"77/42/blobs/slot2.sav/{sha_b}", save_b)

# 3) Equal-timestamp conflict + older save backup
save_a_old = b"save-a-ancient"
sha_a_old = sha1(save_a_old)
save_b_conflict = b"save-b-different-same-ts"
sha_b_conflict = sha1(save_b_conflict)
state_3 = {
    "v": 2,
    "cn": 1,
    "files": {
        "slot1.sav": {"sha": sha_a_old, "ts": 1700000050, "size": len(save_a_old)},
        "slot2.sav": {"sha": sha_b_conflict, "ts": 1700000200, "size": len(save_b_conflict)},
    },
}
with zipfile.ZipFile(os.path.join(work, "backup_conflict.zip"), "w") as zf:
    zf.writestr("CloudRedirect/77/42/state.cloudredirect", json.dumps(state_3))
    zf.writestr(f"CloudRedirect/77/42/blobs/slot1.sav/{sha_a_old}", save_a_old)
    zf.writestr(f"CloudRedirect/77/42/blobs/slot2.sav/{sha_b_conflict}", save_b_conflict)

# 4) Tampered SHA-1 backup
tampered = b"BAD-BYTES" # same length as save_a (9 bytes), wrong SHA-1
with zipfile.ZipFile(os.path.join(work, "backup_corrupt.zip"), "w") as zf:
    zf.writestr("77/99/state.cloudredirect", json.dumps(state_1))
    zf.writestr(f"77/99/blobs/slot1.sav/{sha_a}", tampered)
PY

run_import() {
  local zip="$1"
  HOME="$home" "$cli" import-backup folder "$zip" "$home/.config/CloudRedirect"
}

out1="$(run_import "$work/backup_prefixed.zip")"
complete1="$(printf '%s\n' "$out1" | tail -n 1)"
printf '%s' "$complete1" | grep -q '"type":"complete"'
printf '%s' "$complete1" | grep -q '"success":true'
printf '%s' "$complete1" | grep -q '"files_imported":1'
test -f "$sync_dir/77/42/state.cloudredirect"

# Re-import identical -> skipped
out1_dup="$(run_import "$work/backup_prefixed.zip")"
complete1_dup="$(printf '%s\n' "$out1_dup" | tail -n 1)"
printf '%s' "$complete1_dup" | grep -q '"files_imported":0'
printf '%s' "$complete1_dup" | grep -q '"files_skipped_identical":1'

# Import direct layout -> updates slot1.sav (newer) + adds slot2.sav
out2="$(run_import "$work/backup_direct.zip")"
complete2="$(printf '%s\n' "$out2" | tail -n 1)"
printf '%s' "$complete2" | grep -q '"layout":"direct_root"'
printf '%s' "$complete2" | grep -q '"files_imported":2'

# Import older + equal-ts conflict -> preserves slot1.sav (newer), flags conflict on slot2.sav
out3="$(run_import "$work/backup_conflict.zip")"
complete3="$(printf '%s\n' "$out3" | tail -n 1)"
printf '%s' "$complete3" | grep -q '"success":true'
printf '%s' "$complete3" | grep -q '"files_preserved_newer":1'
printf '%s' "$complete3" | grep -q '"files_conflict":1'
printf '%s' "$complete3" | grep -q '"reason":"equal_timestamp"'

# Import corrupt SHA-1 -> fails with exit 1 and sha1_mismatch, leaves app 99 absent
set +e
out4="$(run_import "$work/backup_corrupt.zip")"
rc4=$?
set -e
test "$rc4" -ne 0
complete4="$(printf '%s\n' "$out4" | tail -n 1)"
printf '%s' "$complete4" | grep -q '"success":false'
printf '%s' "$complete4" | grep -q '"files_invalid":1'
printf '%s' "$complete4" | grep -q '"code":"sha1_mismatch"'
test ! -e "$sync_dir/77/99/state.cloudredirect"

echo "CLI import backup test passed"
