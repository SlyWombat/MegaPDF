#!/bin/bash
# Runs after every job this runner takes, post steps included (ACTIONS_RUNNER_HOOK_JOB_COMPLETED,
# #935). The house rule (house-network-ops#742, 2026-12-28): a job removes its own scratch,
# build output and simulators when it ends, not when the next job starts. ios-ci.yml already
# deletes the two simulators it made; this empties the checkout and RUNNER_TEMP (derived data,
# result bundles) once the post steps (checkout, cache) are done with them, and deletes any
# megapdf-ci-* simulator a cancelled job left.
#
# It never fails the job: every outcome is a log line and exit 0. It only ever empties a
# directory strictly inside the runner's _work folder, resolved through symlinks.
set -u
ROOT="${MEGAPDF_RUNNER_WORK:-$HOME/actions-runner/_work}"
LOG="${MEGAPDF_RUNNER_LOG_DIR:-$HOME/Library/Logs/megapdf-runner}/job-completed.log"
mkdir -p "$(dirname "$LOG")" 2>/dev/null
say() { printf '%s run=%s %s\n' "$(date -u +%FT%TZ)" "${GITHUB_RUN_ID:-?}" "$1" >> "$LOG" 2>/dev/null; }

# The test sets this to a path that isn't there, so a test run on the Mac never touches the
# simulators of a job in flight.
XCRUN="${MEGAPDF_RUNNER_XCRUN:-/usr/bin/xcrun}"

root=$(cd "$ROOT" 2>/dev/null && pwd -P) || { say "skipped: no work folder $ROOT"; exit 0; }

empty() {  # $1 = label, $2 = directory
  local d="${2:-}" real kb
  [ -n "$d" ] || { say "$1: not set"; return; }
  real=$(cd "$d" 2>/dev/null && pwd -P) || { say "$1: not there"; return; }
  case "$real/" in
    "$root/"?*/) ;;
    *) say "$1: refused, $real is not inside $root"; return ;;
  esac
  kb=$(du -sk "$real" 2>/dev/null | cut -f1)
  find "$real" -mindepth 1 -maxdepth 1 -exec rm -rf {} + 2>/dev/null
  say "$1: emptied ${kb:-?} KB"
}

empty workspace "${GITHUB_WORKSPACE:-}"
empty temp "${RUNNER_TEMP:-}"

if [ -x "$XCRUN" ]; then
  n=0
  for u in $("$XCRUN" simctl list devices -j 2>/dev/null | /usr/bin/python3 -I -c '
import json, sys
for ds in json.load(sys.stdin).get("devices", {}).values():
    for d in ds:
        if d.get("name", "").startswith("megapdf-ci-"):
            print(d["udid"])' 2>/dev/null); do
    "$XCRUN" simctl shutdown "$u" >/dev/null 2>&1
    "$XCRUN" simctl delete "$u" >/dev/null 2>&1 && n=$((n + 1))
  done
  say "simulators: deleted $n left over"
else
  say "simulators: no $XCRUN"
fi
exit 0
