#!/bin/sh
set -eu

ROOT_DIR=$(CDPATH= cd "$(dirname "$0")/.." && pwd)
cd "$ROOT_DIR"
.agent-tasks/_verify.sh cross

staging=$(mktemp -d "${TMPDIR:-/tmp}/dot-station-package.XXXXXX")
trap 'rm -rf "$staging"' 0
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
package=$staging/dot-station-linux-arm64
mkdir -p "$package/assets" "$package/scripts" dist

strip_tool=
if [ -x /opt/homebrew/opt/llvm@22/bin/llvm-strip ]; then
    strip_tool=/opt/homebrew/opt/llvm@22/bin/llvm-strip
elif command -v llvm-strip >/dev/null 2>&1; then
    strip_tool=llvm-strip
fi
if [ -n "$strip_tool" ] && "$strip_tool" -o "$package/dot-station" build-plum/dot-station; then
    :
elif command -v zig >/dev/null 2>&1 && zig objcopy --strip-all build-plum/dot-station "$package/dot-station"; then
    :
else
    printf 'Warning: no usable strip tool; packaging the unstripped binary\n' >&2
    cp build-plum/dot-station "$package/dot-station"
fi
chmod 755 "$package/dot-station"
cp config.example.toml README.md LICENSE "$package/"
cp assets/notification.wav "$package/assets/"
cp scripts/install.sh scripts/uninstall.sh scripts/service.sh scripts/uniproxy_hook.sh "$package/scripts/"
chmod 755 "$package/scripts/"*.sh

archive=$ROOT_DIR/dist/dot-station-linux-arm64.tar.gz
COPYFILE_DISABLE=1 tar -czf "$archive" -C "$staging" dot-station-linux-arm64
printf 'Created %s (%s bytes)\n' "$archive" "$(wc -c < "$archive" | tr -d ' ')"
tar -tzf "$archive"
