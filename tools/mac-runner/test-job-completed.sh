#!/bin/bash
# The Mac runner's job-completed hook (#935): it empties the job's checkout and RUNNER_TEMP,
# never anything outside the runner's _work folder, and never fails the job.
#   bash tools/mac-runner/test-job-completed.sh                                    # in-tree hook
#   bash ~/Projects/MegaPDF/tools/mac-runner/test-job-completed.sh ~/actions-runner/megapdf/job-completed.sh
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
HOOK=${1:-$HERE/job-completed.sh}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fails=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fails=$((fails + 1)); fi; }

setup() {
  rm -rf "$T/work" "$T/outside" "$T/logs"
  mkdir -p "$T/work/MegaPDF/MegaPDF/ios/Vendor" "$T/work/_temp/dd" "$T/outside/keep"
  echo x > "$T/work/MegaPDF/MegaPDF/README.md"; echo x > "$T/work/MegaPDF/MegaPDF/.hidden"
  echo x > "$T/work/_temp/dd/a.o"; echo x > "$T/work/_temp/ui.xcresult"
  echo x > "$T/outside/keep/file"
  ln -s "$T/outside" "$T/work/escape"
}
run() {  # env assignments..., then the hook
  env -i HOME="$T" PATH=/usr/bin:/bin MEGAPDF_RUNNER_WORK="$T/work" MEGAPDF_RUNNER_LOG_DIR="$T/logs" MEGAPDF_RUNNER_XCRUN="$T/no-xcrun" \
    GITHUB_RUN_ID=1 "$@" /bin/bash "$HOOK"
}

setup
run GITHUB_WORKSPACE="$T/work/MegaPDF/MegaPDF" RUNNER_TEMP="$T/work/_temp"; rc=$?
check "exits 0" '[ $rc -eq 0 ]'
check "checkout emptied, folder kept" '[ -d "$T/work/MegaPDF/MegaPDF" ] && [ -z "$(ls -A "$T/work/MegaPDF/MegaPDF")" ]'
check "temp emptied, folder kept" '[ -d "$T/work/_temp" ] && [ -z "$(ls -A "$T/work/_temp")" ]'
check "outside untouched" '[ -f "$T/outside/keep/file" ]'
check "logged" 'grep -q "workspace: emptied" "$T/logs/job-completed.log" && grep -q "temp: emptied" "$T/logs/job-completed.log"'

setup
run GITHUB_WORKSPACE="$T/work" RUNNER_TEMP="$T/outside"; rc=$?
check "the work folder itself is refused" '[ -f "$T/work/_temp/dd/a.o" ] && [ -f "$T/work/MegaPDF/MegaPDF/README.md" ]'
check "a folder outside is refused" '[ -f "$T/outside/keep/file" ]'
check "refusals exit 0" '[ $rc -eq 0 ] && [ "$(grep -c refused "$T/logs/job-completed.log")" -eq 2 ]'

setup
run GITHUB_WORKSPACE="$T/work/escape/keep"; rc=$?
check "a symlink out of the work folder is refused" '[ -f "$T/outside/keep/file" ] && [ $rc -eq 0 ]'

setup
run; rc=$?
check "nothing set: nothing removed, exit 0" '[ $rc -eq 0 ] && [ -f "$T/work/_temp/dd/a.o" ] && [ -f "$T/work/MegaPDF/MegaPDF/README.md" ]'

setup
run MEGAPDF_RUNNER_WORK="$T/missing" GITHUB_WORKSPACE="$T/work/MegaPDF/MegaPDF"; rc=$?
check "no work folder: nothing removed, exit 0" '[ $rc -eq 0 ] && [ -f "$T/work/MegaPDF/MegaPDF/README.md" ]'

[ $fails -eq 0 ] && echo "all passed" || { echo "$fails failed"; exit 1; }
