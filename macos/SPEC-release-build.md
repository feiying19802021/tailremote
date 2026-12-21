---
id: macos-release-build
type: architecture-design
status: draft
title: Per-architecture macOS release builds (arm64 & x86_64)
tags: [macos, release, ci]
---

## Drivers
- Intel Macs (macOS 13+) must be able to install and auto-update TailRemote, not just Apple Silicon.
- The ~0.5 MB installer size ceiling is a core product promise.
- GitHub-hosted Intel macOS runners are being retired; builds must not depend on Intel hardware.

## Decisions
- One artifact per CPU architecture (`TailRemote-<version>-<arch>.{dmg,zip,tar.xz}`, `arch ∈ {arm64, x86_64}`) instead of a universal binary: a fat binary roughly doubles size and breaks the size ceiling. The updater protocol already keys platforms as `macos-<arch>` (`UpdaterTypes.swift`, `scripts/generate-latest-json.mjs`), so per-architecture artifacts need no client change.
- x86_64 is cross-compiled on Apple Silicon runners via SwiftPM (`swift build --arch`); no Intel CI hardware. Rosetta runs the x86_64 smoke tests on the arm64 runner (unconfirmed: assumed available on GitHub macOS arm64 runners — it is preinstalled).
- `ARCH` is the single source of truth, exported by `macos/build.sh` / `macos/release.sh` (default `uname -m`) and consumed by SwiftPM, `tailrtc/scripts/build_mbedtls_min.sh` (`CMAKE_OSX_ARCHITECTURES`), and `macos/Package.swift` (else host `uname -m`).
- On Darwin the minimal Mbed TLS install prefix is per-architecture (`tailrtc/.deps/mbedtls-min-<arch>`) so switching target architectures does not rebuild/overwrite the other slice's libraries; Linux/Windows keep the single `mbedtls-min` prefix.

## Invariants
- Release CI builds the arch matrix `[arm64, x86_64]` with the same signing/notarization gates for every arch; artifacts upload as `macos-<arch>`, publish downloads `macos-*` and maintains `latest-aliases/TailRemote-<arch>.*` for both.
- Any new architecture must come with: an `ARCH`-driven mbedtls prefix, a `macos-<arch>` artifact name, and a `macos-<arch>` slot in the updater manifest.

## Out of scope
- Universal (arm64+x86_64) binaries; 32-bit or macOS <13 Intel support.
