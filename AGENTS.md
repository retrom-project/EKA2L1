# EKA2L1 Retrom Fork Guide

This repository is the Retrom WebAssembly fork of `EKA2L1/EKA2L1` (GPL-3.0-or-later) for Symbian S60v3 / S60v5 emulation in the browser.

## Branching & Provenance

- `master` mirrors `https://github.com/EKA2L1/EKA2L1` (do not commit Retrom patches onto `master`).
- `retrom/g847a4d6b309b` is the Retrom maintenance branch for upstream commit `847a4d6b309b1de870aa7f8c48b978791d35e9ec`.
- Release tags follow `retrom-core-g847a4d6b309b-rN` (or `retrom-core-g847a4d6b309b-rN-rc.M` for prereleases), matching `retrom-fork.json`.

## Web Architecture Boundaries

- Emscripten builds target WebAssembly with pthreads, WASM SIMD, WASM exceptions, WASMFS, OffscreenCanvas WebGL2, and AudioWorklet (`src/emu/web/`).
- Guest ARM execution uses the EkaLynx WebAssembly JIT (`src/emu/cpu/src/ekalynx*`) with dynamic WASM module compilation and fallback interpreter support.
- Firmware delivery supports both raw ROM/RPKG and seekable on-demand `EKA2ROM1` ROM + PKZIP ROFS mounts over Retrom's `content-read-v1` bridge (`src/emu/web/content_fs.cpp`, `src/emu/loader/src/rom.cpp`, `src/emu/vfs/src/vfs.cpp`, `scripts/repack_firmware.py`).
- Visual output supports 5 WebGL2 video modes (`original`, `pixel`, `smooth` via `retrom_5xbr_lv2`, `sharp-bilinear`, `adaptive-sharpen`) and high-resolution surface/internal scaling.
- Touch/digitiser HAL (`digitiser_hal`) and `feature_id_pen` are exposed only on genuine touchscreen Symbian platforms (S60v5+, UIQ 2/3, Series 90).

## Build & Release Interfaces

- Candidate build entrypoint: `.github/rpg-runtime/build-candidate.sh <absolute-empty-output-dir>`
- Release build & verifier: `python3 .github/rpg-runtime/release.py <absolute-empty-output-dir> <tag> [--check]`
- Core Web build script: `.github/rpg-runtime/build-web.sh` (pinned to Emscripten SDK 7.0.2).
- Release assets: `LICENSE`, `eka2l1.mjs`, `eka2l1.wasm`, `eka2l1.data`, `rpg-runtime-release.json`.
