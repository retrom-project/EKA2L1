#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$root"

if ! command -v emcmake >/dev/null 2>&1; then
  if [[ -n "${EMSDK:-}" && -f "${EMSDK}/emsdk_env.sh" ]]; then
    # shellcheck disable=SC1091
    source "${EMSDK}/emsdk_env.sh" >/dev/null 2>&1
  else
    dir="$root"
    for _ in 1 2 3 4 5 6; do
      dir=$(dirname "$dir")
      if [[ -f "$dir/tools/emsdk-7.0.2-linux-x64/emsdk_env.sh" ]]; then
        # shellcheck disable=SC1091
        source "$dir/tools/emsdk-7.0.2-linux-x64/emsdk_env.sh" >/dev/null 2>&1
        break
      fi
    done
  fi
fi

dir="$root"
for _ in 1 2 3 4 5 6; do
  dir=$(dirname "$dir")
  if [[ -x "$dir/tools/cmake-3.31.6-linux-x64/bin/cmake" ]]; then
    export PATH="$dir/tools/cmake-3.31.6-linux-x64/bin:$PATH"
    break
  fi
done

command -v emcmake >/dev/null 2>&1 || { echo "emcmake not found; activate emsdk first" >&2; exit 1; }

build_dir="${EKA2L1_WEB_BUILD_DIR:-$root/.cache/build-web}"
if [[ ! -f "$build_dir/build.ninja" ]]; then
  emcmake cmake -S "$root" -B "$build_dir" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DEKA2L1_BUILD_TOOLS=OFF \
    -DEKA2L1_BUILD_TESTS=OFF \
    -DEKA2L1_ENABLE_SCRIPTING_ABILITY=OFF \
    -DEKA2L1_ENABLE_UNEXPECTED_EXCEPTION_HANDLER=OFF
fi

cmake --build "$build_dir" --target eka2l1-web -j"$(nproc)"
