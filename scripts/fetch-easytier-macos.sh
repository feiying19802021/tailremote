#!/usr/bin/env bash
# Fetch official EasyTier macOS binaries into macos/Packaging/easytier/<arch>/
# so macos/build.sh can bundle them into TailRemote.app/Contents/Helpers/.
# Pinned version + checksums; override proxy with HTTPS_PROXY as usual.
set -eu
VERSION="2.6.4"
SHA_X86_64="89fc28a6e6995259d76ce3f11775220e8a21c760e94df91a6a9db30a69b6982e"
SHA_AARCH64="4be1882d1aa36d31c1d6ba0596f2cf8a097e371f8da124212324b2e0f8df7e4b"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEST_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)/macos/Packaging/easytier"

fetch() {
    local arch="$1" expected_sha="$2"
    local zip="easytier-macos-${arch}-v${VERSION}.zip"
    local url="https://github.com/EasyTier/EasyTier/releases/download/v${VERSION}/${zip}"
    local out="$DEST_ROOT/$arch"
    mkdir -p "$out"
    if [[ -f "$out/.stamp-$VERSION" ]]; then
        echo "easytier $VERSION ($arch) already present"
        return
    fi
    echo "Downloading $zip ..."
    curl -fsSL --retry 3 -o "/tmp/$zip" "$url"
    local actual
    actual="$(shasum -a 256 "/tmp/$zip" | awk '{print $1}')"
    if [[ -n "$expected_sha" && "$actual" != "$expected_sha" ]]; then
        echo "Error: sha256 mismatch for $zip (got $actual)" >&2
        rm -f "/tmp/$zip"
        exit 1
    fi
    echo "sha256($zip) = $actual"
    local tmp="/tmp/easytier-unzip-$arch"
    rm -rf "$tmp"; mkdir -p "$tmp"
    ditto -x -k "/tmp/$zip" "$tmp"
    rm -f "/tmp/$zip"
    # zips contain a top-level folder; flatten it
    if [[ -d "$tmp/easytier-macos-$arch" ]]; then
        mv "$tmp"/easytier-macos-$arch/* "$out"/
    else
        mv "$tmp"/* "$out"/
    fi
    rm -rf "$tmp"
    # keep only the two binaries actually bundled
    find "$out" -maxdepth 1 -type f ! -name "easytier-core" ! -name "easytier-cli" -delete
    [ -x "$out/easytier-core" ] && [ -x "$out/easytier-cli" ] || { echo "Error: easytier-core/cli missing after unzip" >&2; exit 1; }
    chmod +x "$out/easytier-core" "$out/easytier-cli"
    echo "$VERSION" > "$out/.stamp-$VERSION"
    echo "easytier $VERSION ($arch) ready at $out"
}

fetch x86_64  "$SHA_X86_64"
fetch aarch64 "$SHA_AARCH64"
