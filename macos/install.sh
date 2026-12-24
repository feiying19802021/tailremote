#!/bin/bash
set -eu
cd "$(dirname "$0")"
./build.sh
app="$HOME/Applications/TailRemote.app"
mkdir -p "$HOME/Applications"
if [[ -e "$app" ]] && [[ "$(defaults read "$app/Contents/Info" CFBundleIdentifier)" != com.reddawn.tailremote ]]; then
    echo "Another app occupies $app." >&2
    exit 1
fi
rsync -a --delete .build/TailRemote.app/ "$app/"
codesign --verify --deep --strict "$app"

# The EasyTier node runs as root under the com.reddawn.tailremote.daemon LaunchDaemon, so it must
# execute a root-owned copy outside the .app. Keep the mode/ownership hygiene the runtime expects:
# root:wheel 0755 with no group or world write bit, and prove the copy actually runs.
et_dir="$app/Contents/Resources/EasyTier"
et_target="/usr/local/libexec/tailremote"
if [[ -x "$et_dir/easytier-core" && -x "$et_dir/easytier-cli" ]]; then
    if sudo -n true 2>/dev/null || sudo -v; then
        sudo install -d -o root -g wheel -m 0755 "$et_target"
        for bin in easytier-core easytier-cli; do
            sudo install -o root -g wheel -m 0755 "$et_dir/$bin" "$et_target/$bin"
            owner=$(stat -f '%Su:%Sg' "$et_target/$bin")
            mode=$(stat -f '%Lp' "$et_target/$bin")
            if [[ "$owner" != root:wheel ]] || (( (8#$mode & 8#022) != 0 )); then
                echo "EasyTier $bin has unsafe ownership ($owner) or mode ($mode)." >&2
                exit 1
            fi
            "$et_target/$bin" --version >/dev/null || { echo "EasyTier $bin does not run." >&2; exit 1; }
        done
        printf 'Installed EasyTier node binaries in %s (root:wheel 0755)\n' "$et_target"
    else
        printf 'Warning: EasyTier binaries were not installed; %s needs root access.\n' "$et_target" >&2
        printf '         The overlay transport stays unavailable until you re-run install.sh with sudo rights.\n' >&2
    fi
else
    printf 'Note: no bundled EasyTier binaries in %s.\n' "$et_dir" >&2
fi

cli_target="$app/Contents/MacOS/TailRemote"
if [[ -d /opt/homebrew/bin && -w /opt/homebrew/bin ]]; then
    ln -sf "$cli_target" /opt/homebrew/bin/tailremote
    printf 'Installed %s (CLI: /opt/homebrew/bin/tailremote)\n' "$app"
else
    mkdir -p "$HOME/.local/bin"
    ln -sf "$cli_target" "$HOME/.local/bin/tailremote"
    printf 'Installed %s (CLI: %s/.local/bin/tailremote)\n' "$app" "$HOME"
fi
