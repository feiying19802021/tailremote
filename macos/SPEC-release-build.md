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
- The overlay transport is now the bundled EasyTier node (`easytier-core` / `easytier-cli`) instead of an
  externally installed VPN client, so the shipped binaries are part of the release contract.

## Decisions
- Bundled EasyTier binaries: `scripts/easytier/fetch.sh` stages the pinned assets from
  `shared/easytier/version.json` (version + per-target sha256) into `TailRemote.app/Contents/Resources/EasyTier/`,
  `macos/build.sh` re-signs each binary with our identity before signing the bundle, and `macos/release.sh`
  fails the release when either tool or the shipped `version.json` is missing. The bundle copy is only a
  staging source: `easytier-core` runs as root, so `macos/install.sh` installs a root:wheel 0755 copy at
  `/usr/local/libexec/tailremote/{easytier-core,easytier-cli}` and the LaunchDaemon execs **only** that path.
  The daemon re-applies the copy whenever the installed hash differs from the bundle's, which is how an
  auto-updated app refreshes the privileged binaries without re-running the installer.
- One artifact per CPU architecture (`TailRemote-<version>-<arch>.{dmg,zip,tar.xz}`, `arch ∈ {arm64, x86_64}`) instead of a universal binary: a fat binary roughly doubles size and breaks the size ceiling. The updater protocol already keys platforms as `macos-<arch>` (`UpdaterTypes.swift`, `scripts/generate-latest-json.mjs`), so per-architecture artifacts need no client change.
- x86_64 is cross-compiled on Apple Silicon runners via SwiftPM (`swift build --arch`); no Intel CI hardware. Rosetta runs the x86_64 smoke tests on the arm64 runner (confirmed on GitHub macOS runners: build/link/L1 GUI smoke all pass).
- GUI smoke & fuzzer wall-clock budget: Rosetta-translated runs inflate GUI startup several-fold (L1 measured 1.7s native vs 13.2s translated), so `tests/macos/ui_smoke_fuzz.py` detects a translated binary (binary slices vs host arch) and scales the default 15s budget ×4. The seed/steps determinism contract is never relaxed to make cross-arch CI green.
- Release CI runs the L2 deterministic fuzzer only on the leg whose binary runs natively (`uname -m == ARCH`); translated legs run L1 GUI smoke plus Mach-O, ObjC-metadata, and headless gates. Rationale: the fuzzer's UI state logic is arch-neutral (fully covered on the native leg), while the translated process is not the shipping environment (Intel users run natively) and showed ~1/12 invariant flakes under Rosetta (fixed step-level stress loops then passed 10/10 both legs).
- `ARCH` is the single source of truth, exported by `macos/build.sh` / `macos/release.sh` (default `uname -m`) and consumed by SwiftPM, `tailrtc/scripts/build_mbedtls_min.sh` (`CMAKE_OSX_ARCHITECTURES`), and `macos/Package.swift` (else host `uname -m`).
- On Darwin the minimal Mbed TLS install prefix is per-architecture (`tailrtc/.deps/mbedtls-min-<arch>`) so switching target architectures does not rebuild/overwrite the other slice's libraries; Linux/Windows keep the single `mbedtls-min` prefix.

## Invariants
- Release CI builds the arch matrix `[arm64, x86_64]` with the same signing/notarization gates for every arch; artifacts upload as `macos-<arch>`, publish downloads `macos-*` and maintains `latest-aliases/TailRemote-<arch>.*` for both.
- Any new architecture must come with: an `ARCH`-driven mbedtls prefix, a `macos-<arch>` artifact name, and a `macos-<arch>` slot in the updater manifest.
- Any new architecture must also carry a `shared/easytier/version.json` target entry; `build.sh` rejects a staged EasyTier binary without a matching `ARCH` slice, and every nested EasyTier binary is signed with the same identity and hardened-runtime flags as the bundle.

## Out of scope
- Universal (arm64+x86_64) binaries; 32-bit or macOS <13 Intel support.
