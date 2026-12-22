#!/bin/bash
#
# Stage the pinned EasyTier binaries (easytier-core / easytier-cli) for one
# build target. The pin of record is shared/easytier/version.json: it carries the
# release version, the asset URL, the asset sha256, and exactly which archive
# members ship inside TailRemote. Downloads are cached so repeat builds stay
# offline, and a cache whose hash no longer matches the pin is re-downloaded.
#
# Usage: scripts/easytier/fetch.sh --target macos-aarch64 --dest <dir> [--cache <dir>]
set -eu

repo=$(cd "$(dirname "$0")/../.." && pwd)
pin_file="$repo/shared/easytier/version.json"
target=""
dest=""
cache="${TAILREMOTE_DEPS:-$repo/.deps}/easytier"

usage() {
    cat >&2 <<'EOF'
Usage: scripts/easytier/fetch.sh --target <macos-aarch64|macos-x86_64|windows-x86_64> --dest <dir> [--cache <dir>]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --target) target=${2:-}; shift 2 ;;
        --dest) dest=${2:-}; shift 2 ;;
        --cache) cache=${2:-}; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown argument: $1" >&2; usage; exit 2 ;;
    esac
done

if [[ -z "$target" || -z "$dest" ]]; then
    usage
    exit 2
fi
[[ -f "$pin_file" ]] || { echo "Missing EasyTier pin: $pin_file" >&2; exit 1; }

pin_sh=$(python3 - "$pin_file" "$target" <<'PY' || { echo "Unusable EasyTier pin for target: $target" >&2; exit 1; }
import json, shlex, sys

pin_path, target = sys.argv[1], sys.argv[2]
with open(pin_path, encoding="utf-8") as fh:
    data = json.load(fh)
targets = data.get("targets", {})
if target not in targets:
    sys.exit(f"Unknown EasyTier target {target!r}; known: {', '.join(sorted(targets))}")
entry = targets[target]
missing = [k for k in ("url", "sha256", "files") if not entry.get(k)]
if missing:
    sys.exit(f"EasyTier pin for {target} is missing: {', '.join(missing)}")
version = entry.get("version") or data.get("version")
if not version:
    sys.exit("EasyTier pin has no version")
print(f"pin_version={shlex.quote(str(version))}")
print(f"url={shlex.quote(entry['url'])}")
print(f"sha256={shlex.quote(entry['sha256'])}")
print("files=(" + " ".join(shlex.quote(f) for f in entry["files"]) + ")")
PY
)
eval "$pin_sh"

if ! [[ "$sha256" =~ ^[0-9a-fA-F]{64}$ ]]; then
    echo "EasyTier pin for $target has a non-hex or unfilled sha256: $sha256" >&2
    exit 1
fi

mkdir -p "$cache" "$dest"
archive="$cache/$(basename "$url")"

archive_hash() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$archive" | awk '{print $1}'
    else
        shasum -a 256 "$archive" | awk '{print $1}'
    fi
}

if [[ ! -f "$archive" ]] || [[ "$(archive_hash)" != "$sha256" ]]; then
    echo "Fetching EasyTier $pin_version ($target)" >&2
    if ! curl -fL --retry 5 --retry-delay 3 --connect-timeout 20 -o "$archive.part" "$url"; then
        rm -f "$archive.part"
        echo "Failed to download $url" >&2
        exit 1
    fi
    mv "$archive.part" "$archive"
    if [[ "$(archive_hash)" != "$sha256" ]]; then
        echo "EasyTier asset hash mismatch for $(basename "$url"): expected $sha256, got $(archive_hash)" >&2
        exit 1
    fi
fi

for member in "${files[@]}"; do
    if ! unzip -l "$archive" "$member" >/dev/null 2>&1; then
        echo "EasyTier asset $(basename "$url") does not contain $member" >&2
        exit 1
    fi
    unzip -j -o -q "$archive" "$member" -d "$dest"
done

# The staging dir keeps a copy of the pin so the app can re-verify what it is
# about to execute at runtime.
cp "$pin_file" "$dest/version.json"

for staged in "${files[@]}"; do
    name=$(basename "$staged")
    case "$name" in
        *.dll|*.sys) ;;
        *) chmod 755 "$dest/$name" ;;
    esac
done

printf '%s\n' "$dest"
