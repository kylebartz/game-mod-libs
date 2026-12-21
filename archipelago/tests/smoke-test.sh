#!/usr/bin/env bash
# End-to-end test against a real Archipelago server on localhost: generates a one-player APQuest
# seed, serves it, and runs apc-smoke (a stand-in for a game) through a new save, a reconnect,
# an offline check, a server restart, an older save and a save from another seed.
#
#   smoke-test.sh [path to apc-smoke]
#
# Needs Archipelago on PATH: either its ArchipelagoGenerate and ArchipelagoServer programs, or
# the `archipelago` launcher from nixpkgs (the Nix dev shell has it). Everything Archipelago
# writes goes to a temporary directory.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
smoke=${1:-$here/apc-smoke}
[[ -x $smoke ]] || smoke=$here/../../build/native/stage/bin/apc-smoke
[[ -x $smoke ]] || { echo "apc-smoke not found; build the native preset first" >&2; exit 2; }

ap() {  # ap Generate|Server args...
  if command -v "Archipelago$1" >/dev/null; then
    "Archipelago$1" "${@:2}"
  elif command -v archipelago >/dev/null; then
    archipelago --executable="Archipelago$1" "${@:2}"
  else
    echo "Archipelago not found on PATH" >&2
    exit 2
  fi
}

work=$(mktemp -d "${TMPDIR:-/tmp}/apc-smoke.XXXXXX")
export HOME=$work/home XDG_DATA_HOME=$work/home/.local/share XDG_CACHE_HOME=$work/home/.cache \
  XDG_CONFIG_HOME=$work/home/.config
mkdir -p "$HOME" "$work/players" "$work/saves/archipelago"
port=$((40000 + RANDOM % 20000))
server_pid=
cleanup() {
  local rc=$?
  if [[ -n $server_pid ]]; then
    kill "$server_pid" 2>/dev/null || true
    wait "$server_pid" 2>/dev/null || true
  fi
  if [[ -n ${KEEP:-} ]]; then
    echo "kept $work"
  else
    chmod -R u+w "$work"  # Archipelago copies read-only files out of its install
    rm -rf "$work"
  fi
  exit "$rc"
}
trap cleanup EXIT

failures=0
expect() {  # expect <log> <grep -E pattern> <what>
  if grep -Eq -- "$2" "$1"; then
    echo "  ok: $3"
  else
    echo "  FAILED: $3 (no line matching '$2')"
    failures=$((failures + 1))
  fi
}

# Two copies of one item in the starting inventory: identical entries, never deduplicated.
cat >"$work/players/player.yaml" <<'EOF'
name: Player
game: APQuest
APQuest:
  start_inventory:
    Health Upgrade: 2
EOF
echo "== generating"
(cd "$work" && ap Generate --player_files_path players --outputpath out --seed 1 </dev/null \
  >generate.log 2>&1) || { cat "$work/generate.log"; exit 1; }
multidata=$(ls "$work"/out/AP_*.zip)

start_server() {
  mkfifo "$work/stdin.$1"
  ap Server "$multidata" --host 127.0.0.1 --port "$port" <"$work/stdin.$1" >"$work/server.$1.log" 2>&1 &
  server_pid=$!
  exec 3>"$work/stdin.$1"  # keep its stdin open
  for _ in $(seq 100); do
    grep -q "Hosting game" "$work/server.$1.log" 2>/dev/null && return
    sleep 0.2
  done
  cat "$work/server.$1.log"
  echo "server didn't start" >&2
  exit 1
}
stop_server() {
  echo "/exit" >&3 || true
  wait "$server_pid" 2>/dev/null || true
  exec 3>&-
  server_pid=
}

run() {  # run <name> args...
  local name=$1
  shift
  echo "== $name"
  "$smoke" --server "ws://127.0.0.1:$port" --game APQuest --slot Player \
    --dir "$work/saves/archipelago" "$@" >"$work/$name.log" 2>&1 || true
  sed 's/^/  | /' "$work/$name.log"
}

start_server 1
save=$work/saves/save1.txt

run "new save" --save "$save" --apply 1 --check first-missing --wait 4
log=$work/"new save".log
expect "$log" "extensions: permessage-deflate" "permessage-deflate negotiated"
expect "$log" "event: save bound: apc-binding 1 applied 0 slot 1" "the new save was bound"
expect "$log" "apply catch-up: 1 items from entry 0" "applied one catch-up item"
expect "$log" "check [0-9]+: sending" "the check was sent"
expect "$log" "event: checks confirmed" "the server confirmed it"
expect "$log" "^applied_count: 1$" "applied_count is 1"
expect "$log" "^pending items: 2$" "the second start item and the check's item wait"
first_check=$(sed -nE 's/^check ([0-9]+): .*/\1/p' "$log")
cp "$save" "$work/saves/older.txt"

run "reconnect" --save "$save" --apply all --wait 3
log=$work/reconnect.log
expect "$log" "apply catch-up: 2 items from entry 1" "replayed from applied_count, not from 0"
expect "$log" "logged check $first_check: confirmed" "the logged check was resent and is confirmed"
expect "$log" "^applied_count: 3$" "applied_count is 3"
offline_check=$(sed -nE 's/^missing: ([0-9]+).*/\1/p' "$log")

stop_server
run "offline" --save "$save" --check "$offline_check" --wait 2
log=$work/offline.log
expect "$log" "check $offline_check: saved offline, sends on reconnect" "an offline check is saved"
expect "$log" "logged check $offline_check: pending" "it is pending"
expect "$log" "^applied_count: 3$" "no offline item grants"
echo "  check log:"
sed 's/^/  > /' "$work"/saves/archipelago/checks-*.txt

start_server 2  # from its .apsave
run "after restart" --save "$save" --apply all --wait 4
log=$work/"after restart".log
expect "$log" "event: checks confirmed .*$offline_check" "the offline check was sent on connect"
expect "$log" "apply live: 1 items from entry 3" "its item arrived live"
expect "$log" "^pending checks: 0$" "nothing pending"
expect "$log" "^applied_count: 4$" "applied_count is 4"

run "older save" --save "$work/saves/older.txt" --apply all --wait 3
log=$work/"older save".log
expect "$log" "apply catch-up: 3 items from entry 1" "an older save gets the later items again"
expect "$log" "^applied_count: 4$" "and ends where the newer one did"
expect "$log" "logged check $offline_check: confirmed" "checks are the slot's, not the save's"

echo "apc-binding 1 applied 0 slot 1 seed 999999 name Player" >"$work/saves/other.txt"
run "other seed" --save "$work/saves/other.txt" --apply all --wait 2
log=$work/"other seed".log
expect "$log" "event: binding problem 0" "a save from another seed is refused"
expect "$log" "^applied_count: 0$" "and gets nothing"
expect "$log" "^pending items: 0$" "nothing pending for it"

stop_server
if ((failures)); then
  echo "FAILED: $failures expectation(s)"
  exit 1
fi
echo "all expectations met"
