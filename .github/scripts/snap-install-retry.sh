#!/usr/bin/env bash
# sudo snap install, with retries: snap-install-retry.sh <snap> [snap install args...]
#
# #865: the hosted runner sometimes cannot reach the Snap Store, and `snap install` fails
# before any of our code runs ("cannot get nonce from store ... request canceled while
# waiting for connection"). A re-run of the job passed each time. So: up to 4 tries,
# waiting 15, 45 and 90 s between them, a ::warning:: for each failure and an ::error::
# at the end. Shaped like install-ndk.sh (#624).
#
# Only for snaps from the store. Never for `snap install --dangerous <our own .snap>`: a
# failure there is ours and real, and must not be retried into a pass.
set -uo pipefail

snap_name=${1:?usage: snap-install-retry.sh <snap> [snap install args...]}
shift
waits=(15 45 90)

if snap list "$snap_name" >/dev/null 2>&1; then
  echo "$snap_name is already installed: $(snap list "$snap_name" | awk 'NR==2 {print $2, "rev", $3}')"
  exit 0
fi

for attempt in 1 2 3 4; do
  if out=$(sudo snap install "$snap_name" "$@" 2>&1); then
    printf '%s\n' "$out"
    exit 0
  fi
  echo "::warning::snap install $snap_name, attempt $attempt/4, failed: $(printf '%s' "$out" | tr '\n' ' ' | cut -c1-400)"
  if [ "$attempt" -lt 4 ]; then
    sleep "${waits[$((attempt - 1))]}"
  fi
done

echo "::error::snap install $snap_name failed 4 times; the ::warning:: lines above have snapd's message for each try"
exit 1
