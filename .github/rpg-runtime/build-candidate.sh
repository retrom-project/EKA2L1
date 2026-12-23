#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
output=${1:?absolute empty output directory required}
python3 "$root/.github/rpg-runtime/candidate_descriptor.py" prepare "$output"
bash "$root/.github/rpg-runtime/build-web.sh"
build_dir="${EKA2L1_WEB_BUILD_DIR:-$root/.cache/build-web}"
cp "$root/LICENSE" \
  "$build_dir/src/emu/web/eka2l1.mjs" \
  "$build_dir/src/emu/web/eka2l1.wasm" \
  "$build_dir/src/emu/web/eka2l1.data" \
  "$output/"
python3 "$root/.github/rpg-runtime/candidate_descriptor.py" finalize "$output" --core-id eka2l1
