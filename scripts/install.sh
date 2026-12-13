#!/bin/sh
set -eu

PKG_DIR=$(CDPATH= cd "$(dirname "$0")/.." && pwd)
DOT_STATION_DIR=${DOT_STATION_DIR:-/data/opt/dot-station}
DOT_STATION_INIT_DIR=${DOT_STATION_INIT_DIR:-/etc/init.d}
DOT_STATION_PID_FILE=${DOT_STATION_PID_FILE:-/tmp/dot-station.pid}
DOT_STATION_LOG_FILE=${DOT_STATION_LOG_FILE:-/tmp/dot-station.log}
export DOT_STATION_DIR DOT_STATION_INIT_DIR DOT_STATION_PID_FILE DOT_STATION_LOG_FILE

enable_uniproxy=0
json_api=0
for option in "$@"; do
    case "$option" in
        --enable-uniproxy) enable_uniproxy=1 ;;
        --json-api) json_api=1 ;;
        *) printf 'Usage: %s [--enable-uniproxy [--json-api]]\n' "$0" >&2; exit 2 ;;
    esac
done
if [ "$json_api" = 1 ] && [ "$enable_uniproxy" != 1 ]; then
    printf '%s requires --enable-uniproxy\n' --json-api >&2
    exit 2
fi

mkdir -p "$DOT_STATION_DIR/assets" "$DOT_STATION_DIR/scripts" \
    "$DOT_STATION_DIR/state" "$DOT_STATION_DIR/credentials" "$DOT_STATION_INIT_DIR"
chmod 700 "$DOT_STATION_DIR/credentials"
cp "$PKG_DIR/dot-station" "$DOT_STATION_DIR/dot-station.tmp"
chmod 755 "$DOT_STATION_DIR/dot-station.tmp"
mv -f "$DOT_STATION_DIR/dot-station.tmp" "$DOT_STATION_DIR/dot-station"
cp "$PKG_DIR/assets/notification.wav" "$DOT_STATION_DIR/assets/notification.wav"
cp "$PKG_DIR/scripts/service.sh" "$PKG_DIR/scripts/uninstall.sh" \
    "$PKG_DIR/scripts/uniproxy_hook.sh" "$DOT_STATION_DIR/scripts/"
chmod 755 "$DOT_STATION_DIR/scripts/service.sh" "$DOT_STATION_DIR/scripts/uninstall.sh" \
    "$DOT_STATION_DIR/scripts/uniproxy_hook.sh"
cp "$PKG_DIR/config.example.toml" "$DOT_STATION_DIR/config.example.toml"

if [ -f "$DOT_STATION_DIR/config.toml" ]; then
    printf 'Preserving existing config.toml\n'
elif [ -f "$PKG_DIR/config.toml" ]; then
    (umask 077; cp "$PKG_DIR/config.toml" "$DOT_STATION_DIR/config.toml")
    chmod 600 "$DOT_STATION_DIR/config.toml"
elif [ -t 0 ] && [ "${DOT_STATION_NONINTERACTIVE:-0}" != 1 ]; then
    "$DOT_STATION_DIR/scripts/service.sh" configure
else
    (umask 077; cp "$DOT_STATION_DIR/config.example.toml" "$DOT_STATION_DIR/config.toml")
    chmod 600 "$DOT_STATION_DIR/config.toml"
    printf 'Created template config.toml. Edit %s/config.toml or run %s/scripts/service.sh configure.\n' \
        "$DOT_STATION_DIR" "$DOT_STATION_DIR"
fi

shell_quote() {
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

{
    printf '#!/bin/sh\n'
    printf 'installed_dir=%s\n' "$(shell_quote "$DOT_STATION_DIR")"
    printf 'installed_init_dir=%s\n' "$(shell_quote "$DOT_STATION_INIT_DIR")"
    printf 'installed_pid_file=%s\n' "$(shell_quote "$DOT_STATION_PID_FILE")"
    printf 'installed_log_file=%s\n' "$(shell_quote "$DOT_STATION_LOG_FILE")"
    cat <<'INIT_SCRIPT'
DOT_STATION_DIR=${DOT_STATION_DIR:-$installed_dir}
DOT_STATION_INIT_DIR=${DOT_STATION_INIT_DIR:-$installed_init_dir}
DOT_STATION_PID_FILE=${DOT_STATION_PID_FILE:-$installed_pid_file}
DOT_STATION_LOG_FILE=${DOT_STATION_LOG_FILE:-$installed_log_file}
export DOT_STATION_DIR DOT_STATION_INIT_DIR DOT_STATION_PID_FILE DOT_STATION_LOG_FILE
case "${1:-}" in
    start)
        (
            attempt=0
            while [ "$attempt" -lt 12 ]; do
                "$DOT_STATION_DIR/scripts/service.sh" start && exit 0
                attempt=$((attempt + 1))
                [ "$attempt" -ge 12 ] || sleep 5
            done
            printf 'dot-station failed to start after 12 attempts\n' >&2
            exit 1
        ) >> "$DOT_STATION_LOG_FILE" 2>&1 </dev/null &
        ;;
    stop|restart|status) exec "$DOT_STATION_DIR/scripts/service.sh" "$1" ;;
    *) printf 'Usage: %s {start|stop|restart|status}\n' "$0" >&2; exit 2 ;;
esac
INIT_SCRIPT
} > "$DOT_STATION_INIT_DIR/S99dot-station"
chmod 755 "$DOT_STATION_INIT_DIR/S99dot-station"

if [ "$enable_uniproxy" = 1 ]; then
    if [ "$json_api" = 1 ]; then
        "$DOT_STATION_DIR/scripts/uniproxy_hook.sh" enable --json-api
    else
        "$DOT_STATION_DIR/scripts/uniproxy_hook.sh" enable
    fi
fi

if "$DOT_STATION_DIR/dot-station" --check-config "$DOT_STATION_DIR/config.toml"; then
    if [ "${DOT_STATION_NO_START:-0}" != 1 ]; then
        "$DOT_STATION_DIR/scripts/service.sh" start
    fi
else
    printf 'Configuration check failed; edit config.toml or run service.sh configure before starting.\n' >&2
fi
printf 'Installed Dot Station in %s\n' "$DOT_STATION_DIR"
