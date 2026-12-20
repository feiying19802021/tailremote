#!/usr/bin/env bash
# One entry point for building every TailRemote platform surface.
#
#   scripts/build-all.sh [target...] [--debug]
#
# targets:  tailrtc | web | macos | linux | windows | all   (default: all)
#
# Local expectations:
#   tailrtc  cmake (+ mbedtls or openssl)              always local
#   web      node --test + python3 web_smoke           always local
#   macos    macos/build.sh (auto-selects toolchain)   Apple Silicon & Intel
#   linux    build inside Docker (ubuntu:24.04)        host needs Docker only
#   windows  CI workflow dispatch (no local cross-CC)  informational
#
# Cross-building the macOS app (e.g. ARCH=arm64 from an Intel host): export
# ARCH=<cpu> before calling; per-arch minimal mbedtls (.deps/mbedtls-min-<cpu>,
# native objects) is fetched/built automatically and the toolchain probe picks
# a SwiftPM-usable toolchain.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

MODE=release
TARGETS=()
for a in "$@"; do
    case "$a" in
        --debug) MODE=debug ;;
        --help|-h) sed -n '2,12p' "$0"; exit 0 ;;
        tailrtc|web|macos|linux|windows|all) TARGETS+=("$a") ;;
        *) echo "unknown target: $a" >&2; exit 2 ;;
    esac
done
[[ ${#TARGETS[@]} -eq 0 ]] && TARGETS=(all)
[[ " ${TARGETS[*]} " == *" all "* ]] && TARGETS=(tailrtc web macos linux windows)

FAILED=(); PASSED=()
run() { local name="$1"; shift
    echo; echo "== ▶ $name =="
    if "$@"; then PASSED+=("$name"); echo "== ✔ $name =="; else FAILED+=("$name"); echo "== ✘ $name =="; fi
}

# ---- tailrtc (shared C core) -------------------------------------------------
build_tailrtc() {
    cmake -S tailrtc -B build-tailrtc -DTAILRTC_BUILD_TESTS=ON > /dev/null
    cmake --build build-tailrtc --parallel
    ctest --test-dir build-tailrtc --output-on-failure
}

# ---- web assets + JS tests ---------------------------------------------------
build_web() {
    node --test tests/*.test.mjs
    python3 tests/web_smoke.py
}

# ---- macOS app ---------------------------------------------------------------
# Picks the newest usable Swift toolchain: Xcode/xcrun when it works, else a
# locally installed swift.org toolchain with a matching older SDK (Intel Macs
# whose Command Line Tools are broken or newer than the toolchain expects).
build_macos() {
    # Cross-arch: per-arch minimal mbedtls without thin-LTO (older linkers in
    # cross toolchains cannot parse bitcode from newer Apple clang generations).
    local want_arch=${ARCH:-$(uname -m)}
    if [[ "$want_arch" != "$(uname -m)" ]]; then
        local mp="$PWD/tailrtc/.deps/mbedtls-min-$want_arch"
        if [[ ! -f "$mp/lib/libmbedtls.a" ]]; then
            ARCH="$want_arch" TAILRTC_MBEDTLS_NO_LTO=1 TAILRTC_MBEDTLS_PREFIX="$mp" \
                tailrtc/scripts/build_mbedtls_min.sh
        fi
        export TAILRTC_MBEDTLS_PREFIX="$mp"
    fi
    # SwiftPM manifest probe: some Command Line Tools ship a swift that reports
    # a version fine but whose libPackageDescription fails to link (x86_64).
    swift_pm_ok() {
        local d; d=$(mktemp -d)
        printf '// swift-tools-version: 5.10\nimport PackageDescription\nlet package = Package(name: "probe", targets: [])\n' > "$d/Package.swift"
        ( cd "$d" && "$1" package dump-package >/dev/null 2>&1 )
        local rc=$?; rm -rf "$d"; return $rc
    }
    if ! swift_pm_ok "$(command -v swift || echo swift)"; then
        local tc sdk
        tc=$(ls -d "$HOME"/Library/Developer/Toolchains/swift-[0-9]*.xctoolchain 2>/dev/null | sort -V | tail -1 || true)
        sdk=$(ls -d /Library/Developer/CommandLineTools/SDKs/MacOSX1[0-5]*.sdk 2>/dev/null | sort -V | tail -1 || true)
        if [[ -n "$tc" && -n "$sdk" ]] && swift_pm_ok "$tc/usr/bin/swift"; then
            echo "default toolchain SwiftPM is broken; using toolchain=${tc##*/} SDK=${sdk##*/}"
            export PATH="$tc/usr/bin:$PATH"
            export SDKROOT="${TAILREMOTE_SDKROOT:-$sdk}"
        fi
    fi
    if [[ -d macos/.vendor/WebRTC.xcframework ]]; then
        export TAILREMOTE_WEBRTC_LOCAL_PATH="$PWD/macos/.vendor/WebRTC.xcframework"
    fi
    ( cd macos && ./build.sh $([[ "$MODE" == debug ]] && echo --debug || echo --release) )
}

# ---- Linux host (Docker) -----------------------------------------------------
build_linux() {
    if ! docker info >/dev/null 2>&1; then
        echo "SKIP: Docker is not running (start it, or use CI: ubuntu-latest job in release.yml)"
        return 1
    fi
    docker run --rm -v "$PWD":/src -w /src ubuntu:24.04 bash -euo pipefail -c '
        apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -qqy --no-install-recommends \
            ca-certificates cmake ninja-build pkg-config git \
            libssl-dev libwayland-dev wayland-protocols libpipewire-0.3-dev \
            libpulse-dev >/dev/null
        cmake -S linux -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
        cmake --build build-linux --parallel
    '
}

# ---- Windows -----------------------------------------------------------------
build_windows() {
    echo "Windows builds run in CI (windows-latest):"
    echo "  gh workflow run build-windows.yml   (or the release.yml windows job)"
    echo "Local dev: windows/build.ps1 under WSL/MSVC is not supported by this script."
    return 0
}

for t in "${TARGETS[@]}"; do
    case "$t" in
        tailrtc) run tailrtc build_tailrtc ;;
        web)     run web     build_web ;;
        macos)   run macos   build_macos ;;
        linux)   run linux   build_linux ;;
        windows) run windows build_windows ;;
    esac
done

echo; echo "== summary =="
echo "passed: ${PASSED[*]:-none}"
if [[ ${#FAILED[@]} -gt 0 ]]; then echo "failed: ${FAILED[*]}"; exit 1; fi
