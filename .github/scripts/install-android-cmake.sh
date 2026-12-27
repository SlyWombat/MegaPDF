#!/usr/bin/env bash
# #865: installs the CMake that android/engine/build.gradle.kts names, before Gradle would
# fetch it itself, with a retry-and-verify loop like install-ndk.sh (#624). A download that
# arrives broken fails here, and is tried again, rather than failing the build or test step
# it would otherwise run inside of.
#
# The version is read from the Gradle file, so the two cannot drift apart.
set -uo pipefail

gradle_file="$GITHUB_WORKSPACE/android/engine/build.gradle.kts"
cmake_version=$(sed -n '/externalNativeBuild/,/^    }/ s/^[[:space:]]*version[[:space:]]*=[[:space:]]*"\([0-9.]*\)".*/\1/p' "$gradle_file" | head -n1)
if [ -z "$cmake_version" ]; then
  echo "::error::could not read the CMake version from $gradle_file (externalNativeBuild { cmake { version = \"...\" } })"
  exit 1
fi
cmake_dir="$ANDROID_HOME/cmake/$cmake_version"
sdkmanager="$ANDROID_HOME/cmdline-tools/latest/bin/sdkmanager"
log_file="$(mktemp)"
trap 'rm -f "$log_file"' EXIT

meaningful_lines() {
  grep -avE '^\[[= ]*\][[:space:]]*[0-9]+%' "$1"
}

for attempt in 1 2 3; do
  echo "::group::Install CMake $cmake_version (attempt $attempt/3)"
  # A preinstalled copy that runs is fine and is kept; only a broken one is deleted.
  if ! "$cmake_dir/bin/cmake" --version >/dev/null 2>&1; then
    rm -rf "$cmake_dir"
    # yes's stderr is dropped and PIPESTATUS read, for the reason install-ndk.sh gives.
    yes 2>/dev/null | "$sdkmanager" --install "cmake;$cmake_version" >"$log_file" 2>&1
    status=${PIPESTATUS[1]}
    if [ "$status" -ne 0 ]; then
      echo "::warning::CMake install attempt $attempt/3: sdkmanager exited $status -- retrying"
      meaningful_lines "$log_file" || true
      echo "::endgroup::"
      sleep 10
      continue
    fi
  fi
  if got=$("$cmake_dir/bin/cmake" --version 2>&1 | head -n1) && [[ "$got" == *"$cmake_version"* ]]; then
    echo "CMake $cmake_version installed and verified: $got"
    echo "::endgroup::"
    exit 0
  fi
  echo "::warning::CMake install attempt $attempt/3: $cmake_dir/bin/cmake --version said '${got:-nothing}' -- treating it as a bad install and retrying"
  rm -rf "$cmake_dir"
  echo "::endgroup::"
  sleep 10
done

echo "::error::CMake $cmake_version failed to install after 3 attempts; see the ::warning:: lines above"
exit 1
