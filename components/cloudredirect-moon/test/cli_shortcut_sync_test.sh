#!/usr/bin/env bash
set -euo pipefail

cli="${1:?path to cloud_redirect_cli}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
export HOME="$tmp/home"
export XDG_CONFIG_HOME="$tmp/config"
export XDG_DATA_HOME="$tmp/data" XDG_STATE_HOME="$tmp/state" XDG_CACHE_HOME="$tmp/cache"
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

python3 - "$cli" "$tmp" "$account" "$app" <<'PY'
import hashlib
import json
from pathlib import Path
import subprocess
import sys

cli, tmp, account, app = sys.argv[1:]
tmp = Path(tmp)
provider = tmp / 'provider'
remote = provider / account / app
alias = f'.stm-shortcut-cloud/{account}/{app}'
config = tmp / 'config/CloudRedirect/config.json'
config.parent.mkdir(parents=True)
config.write_text(json.dumps({'provider': 'folder', 'sync_folder_path': str(provider)}))


def blob(name, data):
    sha = hashlib.sha1(data).hexdigest()
    path = remote / 'blobs' / name / sha
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return {'sha': sha, 'size': len(data), 'ts': 1700000000}


def state(cn, files):
    (remote / 'state.cloudredirect').write_text(json.dumps({
        'v': 2, 'cn': cn, 'shortcut_alias': alias, 'shortcut_relative_paths': True, 'files': files,
    }))


def contents(root):
    return {str(p.relative_to(root)): p.read_bytes() for p in root.rglob('*') if p.is_file()}


def sync(cache, sweep=False):
    before = contents(remote)
    args = ['sync-all-remote-apps', 'folder', account] if sweep else ['sync-remote-app', 'folder', account, app]
    subprocess.run([cli, *args, tmp / cache], check=True)
    assert contents(remote) == before, 'restore modified the provider'
    return tmp / cache / 'storage' / account / app


old = blob('old/save.dat', b'save')
deleted = blob('deleted/slot', b'deleted')
modified = blob('edited/slot', b'original')
state(1, {'old/save.dat': old, 'deleted/slot': deleted, 'edited/slot': modified})
cache = sync('warm')
assert (cache / alias / 'old/save.dat').read_bytes() == b'save'
(cache / alias / 'edited/slot').write_bytes(b'local edit')
(cache / alias / 'untracked').write_bytes(b'local only')

# No CAS objects are deleted. The same SHA at the old path must not satisfy a rename.
blob('new/save.dat', b'historical version')
(remote / 'cn.cloudredirect').write_text('99')  # stale compatibility mirror
state(2, {'new/save.dat': old, 'deleted/slot': dict(deleted, ps=2), 'forgotten': dict(modified, ps=1)})
before = contents(cache)
sync('warm')
assert contents(cache) == before, 'missing exact blob must not advance CN or prune'
exact = remote / 'blobs/new/save.dat' / old['sha']
exact.write_bytes(b'bad!')
sync('warm')
assert contents(cache) == before, 'corrupt blob must not advance CN or prune'
exact.write_bytes(b'save')
sync('warm', sweep=True)
assert not (cache / alias / 'old').exists() and not (cache / alias / 'deleted').exists()
assert (cache / alias / 'new/save.dat').read_bytes() == b'save'
assert (cache / alias / 'edited/slot').read_bytes() == b'local edit'
assert (cache / alias / 'untracked').read_bytes() == b'local only'
assert (cache / 'cn.cloudredirect').read_text() == '2'
assert set(json.loads((cache / 'manifest.cloudredirect').read_text())) == {f'{alias}/new/save.dat'}

for name, sweep in [('cold', False), ('bulk', True)]:
    fresh = sync(name, sweep)
    saves = {k: v for k, v in contents(fresh).items() if not k.endswith('.cloudredirect')}
    assert saves == {f'{alias}/new/save.dat': b'save'}, saves

# Refuse an overwrite of a dirty tracked file, even with a newer remote CN.
(cache / alias / 'new/save.dat').write_bytes(b'unsynced')
state(3, {'new/save.dat': blob('new/save.dat', b'updated')})
before = contents(cache)
sync('warm')
assert contents(cache) == before
cold = sync('cold')
assert (cold / alias / 'new/save.dat').read_bytes() == b'updated'

state(4, {})
pending = cold / 'pending_ops.cloudredirect'
pending.write_text(json.dumps({'pending_remote_operations': [{'operation': 3}]}))
before = contents(cold)
sync('cold', sweep=True)
assert contents(cold) == before, 'pending upload must prevent pruning'
pending.unlink()
sync('cold', sweep=True)
assert not (cold / alias / 'new').exists()
assert json.loads((cold / 'manifest.cloudredirect').read_text()) == {}
assert (cold / 'cn.cloudredirect').read_text() == '4'
empty = sync('empty')
assert not any(not k.endswith('.cloudredirect') for k in contents(empty))
before = contents(remote)
result = subprocess.run([cli, 'publish-full-manifest', 'folder', account, app, tmp / 'empty'])
assert result.returncode == 1 and contents(remote) == before

# Missing or incompatible state is not a request for legacy listing recovery.
for invalid in (None, '{"v":2,"cn":5,"files":{}}'):
    path = remote / 'state.cloudredirect'
    if invalid is None:
        path.unlink()
    else:
        path.write_text(invalid)
    assert not contents(sync('invalid'))
PY
echo "CLI shortcut state-only restore test passed"
