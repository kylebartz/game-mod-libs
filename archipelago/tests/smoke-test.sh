#!/usr/bin/env bash
# End-to-end test against a real Archipelago server on localhost: generates a one-player APQuest
# seed, serves it, and runs gml-archipelago-smoke (a stand-in for a game) through: a new save that binds when
# connected, a held item retried next session, a declined bind, a new save played offline and
# bound later, offline checks with own-world grants at pickup, a server restart, an older save,
# a save from another seed, and a server restored from an older backup: detected, cleared by
# restoring the newer backup, and re-synced. Then a two-player seed: hints for the other
# player's items at our locations, names that arrive late, a check confirmed once, and an
# own-world item the game gave itself.
#
#   smoke-test.sh [path to gml-archipelago-smoke]
#
# Needs Archipelago on PATH: either its ArchipelagoGenerate and ArchipelagoServer programs, or
# the `archipelago` launcher from nixpkgs (the Nix dev shell has it). Everything Archipelago
# writes goes to a temporary directory.
#
# SMOKE_RUNNER runs the client somewhere else (another machine, an emulator): when set, the client
# is started as `$SMOKE_RUNNER <client arguments>` instead of the path above. The arguments name
# local paths (--dir <check log folder>, --save <save file>) and a server on this machine
# (--server ws://127.0.0.1:<port>). The runner must give the client those files and that server,
# and bring the files back (changed, added or removed) before it exits; the client's output goes
# to the runner's stdout. The server is stopped and started while a run goes on.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
if [[ -n ${SMOKE_RUNNER:-} ]]; then
  read -r -a smoke <<<"$SMOKE_RUNNER"
else
  smoke=("${1:-$here/gml-archipelago-smoke}")
  [[ -x ${smoke[0]} ]] || smoke=("$here/../../build/native/stage/bin/gml-archipelago-smoke")
  [[ -x ${smoke[0]} ]] || {
    echo "gml-archipelago-smoke not found; build the native preset first" >&2
    exit 2
  }
fi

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

work=$(mktemp -d "${TMPDIR:-/tmp}/gml-archipelago-smoke.XXXXXX")
export HOME=$work/home XDG_DATA_HOME=$work/home/.local/share XDG_CACHE_HOME=$work/home/.cache \
  XDG_CONFIG_HOME=$work/home/.config
mkdir -p "$HOME" "$work/players" "$work/saves/archipelago"
port=$((40000 + RANDOM % 20000))
server_pid=
cleanup() {
  local rc=$?
  if [[ -n $server_pid ]]; then
    pkill -P "$server_pid" 2>/dev/null || true  # the launcher is a wrapper: end the server too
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
expect_not() {  # expect_not <log> <grep -E pattern> <what>
  if grep -Eq -- "$2" "$1"; then
    echo "  FAILED: $3 (a line matches '$2')"
    failures=$((failures + 1))
  else
    echo "  ok: $3"
  fi
}
exists() {  # exists <glob>
  local f
  for f in $1; do [[ -e $f ]] && return 0; done
  return 1
}
expect_file() {  # expect_file <glob> <what>
  if exists "$1"; then
    echo "  ok: $2"
  else
    echo "  FAILED: $2 (no file $1)"
    failures=$((failures + 1))
  fi
}
expect_no_file() {  # expect_no_file <glob> <what>
  if exists "$1"; then
    echo "  FAILED: $2 (found $1)"
    failures=$((failures + 1))
  else
    echo "  ok: $2"
  fi
}

# Two copies of one item in the starting inventory: identical entries, never deduplicated.
cat >"$work/players/player.yaml" <<'YAML'
name: Player
game: APQuest
APQuest:
  start_inventory:
    Health Upgrade: 2
YAML
echo "== generating"
(cd "$work" && ap Generate --player_files_path players --outputpath out --seed 1 </dev/null \
  >generate.log 2>&1) || { cat "$work/generate.log"; exit 1; }
multidata=$(ls "$work"/out/AP_*.zip)

start_server() {  # start_server <name> <multidata>; the server keeps its .apsave beside it
  mkfifo "$work/stdin.$1"
  ap Server "$2" --host 127.0.0.1 --port "$port" <"$work/stdin.$1" >"$work/server.$1.log" 2>&1 &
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
  "${smoke[@]}" --server "ws://127.0.0.1:$port" --game APQuest --slot Player \
    --dir "$work/saves/archipelago" "$@" >"$work/$name.log" 2>&1 || true
  sed 's/^/  | /' "$work/$name.log"
}
wait_for() {  # wait_for <file> <grep -E pattern> <seconds>
  local i
  for ((i = 0; i < $3 * 5; i++)); do
    grep -Eq -- "$2" "$1" 2>/dev/null && return 0
    sleep 0.2
  done
  return 1
}
save_id() { sed -nE 's/^archipelago-save 1 id ([0-9a-f]+) .*/\1/p' "$1"; }

logs=$work/saves/archipelago
start_server 1 "$multidata"
save=$work/saves/save1.txt

run "new save" --save "$save" --apply all --hold 1 --check first-missing --lookup --wait 4
log=$work/"new save".log
expect "$log" "extensions: permessage-deflate" "permessage-deflate negotiated"
expect "$log" "event: bind proposed slot 1 \(Player\), 0 checks" "binding was proposed"
expect "$log" "event: save bound, 0 checks merged: archipelago-save 1 id [0-9a-f]+ applied 0 " \
  "the new save was bound once confirmed"
expect "$log" "apply catch-up: 2 items from entry 0: 2x" "the two identical start items came"
expect "$log" "^held entry 0$" "the first was held"
expect "$log" "check [0-9]+: sending" "the check was sent"
expect "$log" "apply found: 1 items from entry -1" "its own-world item was granted at pickup"
expect "$log" "event: pickup confirmed: entry 2 " "the server's entry for it was absorbed"
expect_not "$log" "apply (live|catch-up): 1 items from entry 2" "and not granted again"
expect "$log" "event: check confirmed [0-9]+: item [0-9]+ \".+\" for Player \(APQuest\)" \
  "the server confirmed the check, with what was there"
expect "$log" "^applied_count: 3$" "applied_count is 3"
expect "$log" "^pickups: 0$" "no pickup waits for the server"
expect "$log" "^held item: entry 0 item [0-9]+: smoke: inventory full$" "the held item is listed"
expect "$log" "^pending items: 0$" "the held item isn't offered again this session"
expect "$log" "^lookup [0-9]+: .+ for Player \(APQuest, own world\)" "lookup names what a location holds"
expect_file "$logs/slot-*-1.checks" "the slot's check log exists"
expect_file "$logs/locations-*-1.txt" "the scout was cached"
expect_file "$logs/items-*-1.txt" "the item list was cached"
first_check=$(sed -nE 's/^check ([0-9]+): .*/\1/p' "$log")
cp "$save" "$work/saves/older.txt"

run "reconnect" --save "$save" --apply all --wait 3
log=$work/reconnect.log
expect "$log" "apply retry: 1 items from entry 0" "the held item was retried next session"
expect "$log" "logged check $first_check: confirmed" "the logged check is confirmed"
expect_not "$log" "^held item:" "nothing is held"
expect "$log" "^applied_count: 3$" "applied_count is 3"
read -r offline_check unbound_check declined_check _ < <(sed -nE 's/^missing: //p' "$log")

save2=$work/saves/save2.txt
run "declined" --save "$save2" --bind decline --check "$declined_check" --apply all --wait 3
log=$work/declined.log
expect "$log" "event: bind proposed" "binding was proposed"
expect "$log" "check $declined_check: saved unbound" "the check went to the save's own log"
expect "$log" "^bound: no$" "declined: the save stays unbound"
expect "$log" "^applied_count: 0$" "and gets no items"
expect "$log" "^pending items: 0$" "none pending"
expect_file "$logs/unbound-$(save_id "$save2").checks" "its own log exists"

stop_server
save3=$work/saves/save3.txt
run "new game offline" --save "$save3" --check "$unbound_check" --apply all --wait 2
log=$work/"new game offline".log
expect "$log" "check $unbound_check: saved unbound" "an offline new game keeps its checks"
expect "$log" "^applied_count: 0$" "no items before it is bound"
expect_file "$logs/unbound-$(save_id "$save3").checks" "in its own log"

run "offline" --save "$save" --check "$offline_check" --apply all --lookup --wait 2
log=$work/offline.log
expect "$log" "check $offline_check: saved offline, sends on reconnect" "an offline check is saved"
expect "$log" "apply found: 1 items from entry -1" "its own-world item is granted offline"
expect "$log" "^pickups: 1$" "the grant is recorded in the save"
expect "$log" "^applied_count: 3$" "the server's list hasn't moved"
expect "$log" "logged check $offline_check: pending" "the check is pending"
expect "$log" "^lookup [0-9]+: .+ own world\)" "lookup works offline"
echo "  check log:"
sed 's/^/  > /' "$logs"/slot-*.checks

start_server 2 "$multidata"  # from its .apsave
run "after restart" --save "$save" --apply all --wait 4
log=$work/"after restart".log
expect "$log" "event: check confirmed $offline_check: " "the offline check was sent on connect"
expect "$log" "event: pickup confirmed: entry 3 item [0-9]+ location $offline_check" \
  "the server's entry matched the pickup grant"
expect_not "$log" "apply (live|catch-up)" "nothing was granted twice"
expect "$log" "^pickups: 0$" "the pickup record is cleared"
expect "$log" "^pending checks: 0$" "nothing pending"
expect "$log" "^applied_count: 4$" "applied_count is 4"

run "bound later" --save "$save3" --apply all --wait 4
log=$work/"bound later".log
expect "$log" "event: bind proposed slot 1 \(Player\), 1 checks" "the offline save was proposed"
expect "$log" "event: save bound, 1 checks merged" "and bound, its check merged"
expect "$log" "logged check $unbound_check: confirmed" "its check was sent and confirmed"
expect "$log" "^applied_count: 5$" "it got every item, including its check's"
expect_file "$logs/merged-$(save_id "$save3")-into-*-1.checks" "the merged log was kept, renamed"
expect_no_file "$logs/unbound-$(save_id "$save3").checks" "no unbound log remains for it"
expect_file "$logs/unbound-$(save_id "$save2").checks" "the declined save's log is untouched"

run "older save" --save "$work/saves/older.txt" --apply all --wait 3
log=$work/"older save".log
expect "$log" "apply found: 2 items" "own-world items of logged checks are granted at load"
expect "$log" "apply retry: 1 items from entry 0" "its held item is retried"
expect "$log" "event: pickup confirmed: entry 3 " "the server's entries match the grants"
expect "$log" "event: pickup confirmed: entry 4 " "both of them"
expect "$log" "^applied_count: 5$" "it ends where the slot is"
expect "$log" "logged check $offline_check: confirmed" "checks are the slot's, not the save's"

sed -E 's/ seed [^ ]+ / seed 999999 /' "$save" >"$work/saves/other.txt"
run "other seed" --save "$work/saves/other.txt" --apply all --wait 2
log=$work/"other seed".log
expect "$log" "event: binding problem 0" "a save from another seed is refused"
expect "$log" "^applied_count: 4$" "and gets nothing"
expect "$log" "^pending items: 0$" "nothing pending for it"
read -r check_a check_b _ < <(sed -nE 's/^missing: //p' "$work/older save.log")
stop_server

# Server rollback: back up the server's save, make more checks, then restore the backup.
apsave=${multidata%.zip}.apsave
cp "$apsave" "$work/early.apsave"
start_server 3 "$multidata"
run "more checks" --save "$save" --check "$check_a" --apply all --wait 3
log=$work/"more checks".log
expect "$log" "^applied_count: 6$" "applied_count is 6"
run "unapplied check" --save "$save" --check "$check_b" --apply 0 --wait 3
log=$work/"unapplied check".log
expect "$log" "^pending items: 1$" "its item waits"
stop_server
cp "$apsave" "$work/newer.apsave"

restore() {  # restore <server name> <backup>: the server comes back from a backup, and the host
  cp "$2" "$apsave"  # gives the player an item by hand, so the lists differ for good
  start_server "$1" "$multidata"
  echo "/send Player Health Upgrade" >&3
  sleep 1
}
restore 4 "$work/early.apsave"
echo "== rollback, then the newer backup restored"
"${smoke[@]}" --server "ws://127.0.0.1:$port" --game APQuest --slot Player --dir "$logs" \
  --save "$save" --apply 0 --wait 60 --until-resolved \
  >"$work/rollback.log" 2>&1 &
smoke_pid=$!
# once the client has seen the rollback and the probe's reply, the newer backup comes back
wait_for "$work/rollback.log" "^event: resync ready" 60 || echo "  (the client never got ready)"
stop_server
cp "$work/newer.apsave" "$apsave"
start_server 5 "$multidata"
wait "$smoke_pid" || true
sed 's/^/  | /' "$work/rollback.log"
log=$work/rollback.log
expect "$log" "event: server rollback: save 6 items, server 6, re-sync available, pending items 0" \
  "the rollback is detected and stops items"
expect "$log" "event: server rollback resolved \(the server matches again\)" \
  "restoring the newer backup clears it without a re-sync"
expect "$log" "^applied_count: 6$" "the save is unchanged"
expect "$log" "^pending items: 1$" "and its waiting item is offered again"
expect_file "$logs/items-*-1.old-1.txt" "the old item list was kept"
stop_server

restore 6 "$work/early.apsave"
# (items only once connected: offline, the item the save never applied would be granted at
# load from its logged check, and then matched as a pickup by the re-sync)
run "resync" --save "$save" --resync --apply all --apply-online --wait 8
log=$work/resync.log
expect "$log" "event: server rollback: save 6 items" "the rollback is detected again"
expect "$log" "^event: resync ready \(available\)$" "the library says when it is ready"
expect "$log" "^resync preview: available, matched 4, to grant 1, kept 0, unmatched 1$" \
  "the preview matches the save's items by identity"
expect "$log" "^  to grant: entry [0-9]+ item [0-9]+ location $check_b " \
  "the item the save never applied is to be granted"
expect "$log" "^  unmatched: item [0-9]+, save 2, server 3$" \
  "the hand-given item is reported, not granted"
expect "$log" "^resync: available, matched 4, to grant 1" "the re-sync was done"
expect "$log" "event: server rollback resolved \(re-synced\)" "and cleared the rollback"
expect "$log" "apply retry: 1 items from entry" "the one item was given"
expect "$log" "^applied_count: 8$" "the save matches the server's list"
expect "$log" "^pending items: 0$" "nothing else is pending"

read -r retry_check _ < <(sed -nE 's/^missing: //p' "$log")
echo "== native report deadline"
cp -r "$logs" "$work/report-deadline-logs"
sed 's/ held 0 / held 1 0:t:smoke-retry /' "$save" >"$work/before-report-deadline.txt"
cp "$work/before-report-deadline.txt" "$work/report-deadline-save.txt"
log=$work/report-deadline.log
status=0
"${smoke[@]}" --server "ws://127.0.0.1:$port" --game APQuest --slot Player \
  --dir "$work/report-deadline-logs" --save "$work/report-deadline-save.txt" \
  --check first-missing --game-gave --fail-grant-reports 1000 \
  --goal --apply all --apply-online --wait 1 >"$log" 2>&1 || status=$?
sed 's/^/  | /' "$log"
expect "$log" "^check $retry_check: native grant report unresolved at deadline$" \
  "a persistent failure was reported"
expect_not "$log" "^apply " "item pulls stayed paused"
if grep -q '^goal ' "$work/report-deadline-logs"/slot-*.checks; then
  echo "  FAILED: announced the goal before reporting the grant"
  failures=$((failures + 1))
else
  echo "  ok: the goal stayed paused"
fi
if [[ $status == 1 ]] && cmp -s "$work/before-report-deadline.txt" "$work/report-deadline-save.txt"; then
  echo "  ok: deadline failed without writing the save"
else
  echo "  FAILED: deadline status $status or changed save"
  failures=$((failures + 1))
fi

echo "== retry native report"
log=$work/"retry native report".log
if "${smoke[@]}" --server "ws://127.0.0.1:$port" --game APQuest --slot Player \
  --dir "$logs" --save "$save" --check first-missing --game-gave \
  --fail-grant-reports 1 --apply all --wait 3 >"$log" 2>&1; then
  echo "  ok: the retry run succeeded"
else
  echo "  FAILED: the retry run exited with status $?"
  failures=$((failures + 1))
fi
sed 's/^/  | /' "$log"
expect "$log" "^check $retry_check: retrying native grant report$" "the first report failed"
expect "$log" "^check $retry_check: sending$" "the same resolved location was reported again"
expect "$log" "^event: pickup confirmed: entry 8 item [0-9]+ location $retry_check$" \
  "the receipt confirmed the native grant"
expect_not "$log" "^apply " "the native grant was not given again"
expect "$save" "^archipelago-save [12] id [^ ]+ applied 9 " "the confirmed receipt was saved"
stop_server

# Two players: hints for another player's items at our locations (as a shop would), names that
# arrive late, a confirmation raised once, and an own-world item the game gave itself.
echo "== generating two players"
mkdir -p "$work/players2" "$work/saves2/archipelago"
printf 'name: Player\ngame: APQuest\nAPQuest: {}\n' >"$work/players2/player.yaml"
printf 'name: Other\ngame: APQuest\nAPQuest: {}\n' >"$work/players2/other.yaml"
(cd "$work" && ap Generate --player_files_path players2 --outputpath out2 --seed 2 </dev/null \
  >generate2.log 2>&1) || { cat "$work/generate2.log"; exit 1; }
multidata2=$(ls "$work"/out2/AP_*.zip)
logs2=$work/saves2/archipelago
run2() {  # run2 <name> args...: like run, for the two-player seed
  local name=$1
  shift
  echo "== $name"
  "${smoke[@]}" --server "ws://127.0.0.1:$port" --game APQuest --slot Player --dir "$logs2" \
    --bind auto "$@" >"$work/$name.log" 2>&1 || true
  sed 's/^/  | /' "$work/$name.log"
}
start_server 7 "$multidata2"
save4=$work/saves2/save.txt
run2 "2p hints" --save "$save4" --hint others --lookup --apply all --wait 4
log=$work/"2p hints".log
expect "$log" "^lookup [0-9]+: .+ for Other \(APQuest, another world\)" \
  "some of our locations hold the other player's items, named"
expect "$log" "^hint: [0-9]" "hints were asked for them"
expect "$log" "^log: asking the server to hint [0-9]+ locations$" "in one request"
if [[ $(grep -c "asking the server to hint" "$log") == 1 ]]; then
  echo "  ok: asked once though asked twice"
else
  echo "  FAILED: asked once though asked twice"
  failures=$((failures + 1))
fi
expect "$log" "^print \[Hint\]: .*Other's .+ is at .+ in Player's World" "the server announced the hints"
expect_file "$logs2/datapackage-APQuest.json" "the data package is cached"
other_check=$(sed -nE 's/^lookup ([0-9]+): .+ for Other .*/\1/p' "$log" | head -1)
own_check=$(sed -nE 's/^lookup ([0-9]+): .+ for Player .*/\1/p' "$log" | head -1)

run2 "2p hints again" --save "$save4" --hint others --apply all --wait 3
log=$work/"2p hints again".log
expect "$log" "^hint: [0-9]" "hints were asked for again"
expect_not "$log" "asking the server to hint" "but none is sent: the server has them"
stop_server

run2 "2p offline check" --save "$save4" --check "$other_check" --apply all --wait 2
log=$work/"2p offline check".log
expect "$log" "check $other_check: saved offline" "a check of the other player's item, offline"
# names arrive late: no data package and no location cache when the confirmation comes
rm -f "$logs2"/datapackage-*.json "$logs2"/locations-*.txt
start_server 8 "$multidata2"
run2 "2p late names" --save "$save4" --apply all --wait 8 --until-confirmed --check "$other_check"
log=$work/"2p late names".log
expect "$log" "^event: check confirmed $other_check: item [0-9]+ \".+\" for Other \(APQuest\)$" \
  "its confirmation carries what was there, named, though the names came late"
if [[ $(grep -c "^event: check confirmed $other_check:" "$log") == 1 ]]; then
  echo "  ok: raised once"
else
  echo "  FAILED: raised once"
  failures=$((failures + 1))
fi

run2 "2p again" --save "$save4" --check "$other_check" --apply all --wait 3
log=$work/"2p again".log
expect_not "$log" "^event: check confirmed" "not raised again: resent, reconnected, new session"

run2 "2p game gave" --save "$save4" --check "$own_check" --game-gave --apply all --wait 3
log=$work/"2p game gave".log
expect "$log" "check $own_check: sending" "an own-world check whose item the game gave"
expect_not "$log" "apply found" "is not granted by the library"
expect "$log" "event: pickup confirmed: entry [0-9]+ item [0-9]+ location $own_check" \
  "the server's entry is applied silently"
expect "$log" "^pickups: 0$" "and the record is cleared"
stop_server

if ((failures)); then
  echo "FAILED: $failures expectation(s)"
  exit 1
fi
echo "all expectations met"
