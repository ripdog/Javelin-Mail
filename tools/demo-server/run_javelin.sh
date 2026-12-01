#!/usr/bin/env bash
# Runs a development build of Javelin in a profile of its own, separate from your real accounts,
# settings and mail cache, for use with the demo server.
#
# Usage: tools/demo-server/run_javelin.sh [--reset] [BUILD_DIR]
#
# BUILD_DIR defaults to out/build/debug. The profile lives in
# $XDG_STATE_HOME/javelin-demo-server/javelin-profile; --reset deletes it first.
set -euo pipefail

reset=false
if [[ "${1:-}" == "--reset" ]]; then
    reset=true
    shift
fi

repository="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build_dir="$(realpath "${1:-$repository/out/build/debug}")"
for executable in javelind javelin; do
    if [[ ! -x "$build_dir/bin/$executable" ]]; then
        echo "run_javelin: $build_dir/bin/$executable not found; build Javelin first" >&2
        exit 1
    fi
done

profile="${XDG_STATE_HOME:-$HOME/.local/state}/javelin-demo-server/javelin-profile"
if $reset; then
    rm -rf "$profile"
fi
mkdir -p "$profile/config" "$profile/data" "$profile/cache" "$profile/state"

# A Unix socket path is limited to about 100 bytes, so the runtime directory stays short.
runtime_dir="$(mktemp -d /tmp/javelin-demo.XXXXXX)"
chmod 700 "$runtime_dir"
daemon=""
cleanup() {
    if [[ -n "$daemon" ]]; then
        kill "$daemon" 2>/dev/null || true
        wait "$daemon" 2>/dev/null || true
    fi
    rm -rf "$runtime_dir"
}
trap cleanup EXIT

# Follow the desktop's look: colour scheme, fonts, icons and widget style. The theme configuration is
# copied rather than linked, so nothing the demo profile writes can reach the real files.
real_config="${XDG_CONFIG_HOME:-$HOME/.config}"
real_data="${XDG_DATA_HOME:-$HOME/.local/share}"
for item in kdeglobals kcminputrc Trolltech.conf breezerc klassy Kvantum darklyrc lightlyrc; do
    rm -rf "${profile:?}/config/$item"
    if [[ -e "$real_config/$item" ]]; then
        cp -a "$real_config/$item" "$profile/config/$item"
    fi
done
# Icon themes, colour schemes and styles installed per user stay readable. Javelin writes only to
# its own data directory, which remains the profile's.
export XDG_DATA_DIRS="${XDG_DATA_DIRS:-/usr/local/share:/usr/share}:$real_data"

export XDG_CONFIG_HOME="$profile/config"
export XDG_DATA_HOME="$profile/data"
export XDG_CACHE_HOME="$profile/cache"
export XDG_STATE_HOME="$profile/state"
if [[ -f "$build_dir/prefix.sh" ]]; then
    # The build's environment script expects unset variables to expand to nothing.
    set +u
    # shellcheck source=/dev/null
    . "$build_dir/prefix.sh"
    set -u
fi

"$build_dir/bin/javelind" --runtime-directory "$runtime_dir" &
daemon=$!

"$build_dir/bin/javelin" --runtime-directory "$runtime_dir"
