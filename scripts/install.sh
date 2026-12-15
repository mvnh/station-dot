#!/bin/sh
set -eu

PKG_DIR=$(CDPATH= cd "$(dirname "$0")/.." && pwd)
STATION_DOT_DIR=${STATION_DOT_DIR:-/data/opt/station-dot}
STATION_DOT_INIT_DIR=${STATION_DOT_INIT_DIR:-/etc/init.d}
STATION_DOT_PID_FILE=${STATION_DOT_PID_FILE:-/tmp/station-dot.pid}
STATION_DOT_LOG_FILE=${STATION_DOT_LOG_FILE:-/tmp/station-dot.log}
export STATION_DOT_DIR STATION_DOT_INIT_DIR STATION_DOT_PID_FILE STATION_DOT_LOG_FILE

remounted_root=0
cleanup_root_mount() {
    if [ "$remounted_root" = 1 ]; then
        mount -o remount,ro / 2>/dev/null || :
        remounted_root=0
    fi
}
trap cleanup_root_mount 0
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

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

mkdir -p "$STATION_DOT_DIR/assets" "$STATION_DOT_DIR/scripts" \
    "$STATION_DOT_DIR/state" "$STATION_DOT_DIR/credentials"
chmod 700 "$STATION_DOT_DIR/credentials"
cp "$PKG_DIR/station-dot" "$STATION_DOT_DIR/station-dot.tmp"
chmod 755 "$STATION_DOT_DIR/station-dot.tmp"
mv -f "$STATION_DOT_DIR/station-dot.tmp" "$STATION_DOT_DIR/station-dot"
cp "$PKG_DIR/assets/notification.wav" "$STATION_DOT_DIR/assets/notification.wav"
cp "$PKG_DIR/scripts/service.sh" "$PKG_DIR/scripts/uninstall.sh" \
    "$PKG_DIR/scripts/uniproxy_hook.sh" "$STATION_DOT_DIR/scripts/"
chmod 755 "$STATION_DOT_DIR/scripts/service.sh" "$STATION_DOT_DIR/scripts/uninstall.sh" \
    "$STATION_DOT_DIR/scripts/uniproxy_hook.sh"
cp "$PKG_DIR/config.example.toml" "$STATION_DOT_DIR/config.example.toml"

if [ -f "$STATION_DOT_DIR/config.toml" ]; then
    printf 'Preserving existing config.toml\n'
elif [ -f "$PKG_DIR/config.toml" ]; then
    (umask 077; cp "$PKG_DIR/config.toml" "$STATION_DOT_DIR/config.toml")
    chmod 600 "$STATION_DOT_DIR/config.toml"
elif [ -t 0 ] && [ "${STATION_DOT_NONINTERACTIVE:-0}" != 1 ]; then
    "$STATION_DOT_DIR/scripts/service.sh" configure
else
    (umask 077; cp "$STATION_DOT_DIR/config.example.toml" "$STATION_DOT_DIR/config.toml")
    chmod 600 "$STATION_DOT_DIR/config.toml"
    printf 'Created template config.toml. Edit %s/config.toml or run %s/scripts/service.sh configure.\n' \
        "$STATION_DOT_DIR" "$STATION_DOT_DIR"
fi

shell_quote() {
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

if [ "$enable_uniproxy" = 1 ]; then
    if [ "$json_api" = 1 ]; then
        printf 'json-api\n' > "$STATION_DOT_DIR/.uniproxy_enabled"
    else
        printf 'default\n' > "$STATION_DOT_DIR/.uniproxy_enabled"
    fi
fi

if ! { [ -d "$STATION_DOT_INIT_DIR" ] || mkdir -p "$STATION_DOT_INIT_DIR"; } 2>/dev/null ||
    ! (init_probe=$(mktemp "$STATION_DOT_INIT_DIR/.station-dot.XXXXXX") &&
        rm -f "$init_probe") 2>/dev/null; then
    case "$STATION_DOT_INIT_DIR" in
        /etc|/etc/*)
            mount -o remount,rw /
            remounted_root=1
            ;;
        *) printf 'Cannot write init directory: %s\n' "$STATION_DOT_INIT_DIR" >&2; exit 1 ;;
    esac
fi
[ -d "$STATION_DOT_INIT_DIR" ] || mkdir -p "$STATION_DOT_INIT_DIR"

{
    printf '#!/bin/sh\n'
    printf 'installed_dir=%s\n' "$(shell_quote "$STATION_DOT_DIR")"
    printf 'installed_init_dir=%s\n' "$(shell_quote "$STATION_DOT_INIT_DIR")"
    printf 'installed_pid_file=%s\n' "$(shell_quote "$STATION_DOT_PID_FILE")"
    printf 'installed_log_file=%s\n' "$(shell_quote "$STATION_DOT_LOG_FILE")"
    cat <<'INIT_SCRIPT'
STATION_DOT_DIR=${STATION_DOT_DIR:-$installed_dir}
STATION_DOT_INIT_DIR=${STATION_DOT_INIT_DIR:-$installed_init_dir}
STATION_DOT_PID_FILE=${STATION_DOT_PID_FILE:-$installed_pid_file}
STATION_DOT_LOG_FILE=${STATION_DOT_LOG_FILE:-$installed_log_file}
export STATION_DOT_DIR STATION_DOT_INIT_DIR STATION_DOT_PID_FILE STATION_DOT_LOG_FILE
case "${1:-}" in
    start)
        (
            attempt=0
            while [ "$attempt" -lt 12 ]; do
                if "$STATION_DOT_DIR/scripts/service.sh" start; then
                    if [ -f "$STATION_DOT_DIR/.uniproxy_enabled" ]; then
                        mode=$(cat "$STATION_DOT_DIR/.uniproxy_enabled")
                        if [ "$mode" = json-api ]; then
                            exec "$STATION_DOT_DIR/scripts/uniproxy_hook.sh" enable --json-api
                        else
                            exec "$STATION_DOT_DIR/scripts/uniproxy_hook.sh" enable
                        fi
                    fi
                    exit 0
                fi
                attempt=$((attempt + 1))
                [ "$attempt" -ge 12 ] || sleep 5
            done
            printf 'station-dot failed to start after 12 attempts\n' >&2
            exit 1
        ) >> "$STATION_DOT_LOG_FILE" 2>&1 </dev/null &
        ;;
    stop|restart|status) exec "$STATION_DOT_DIR/scripts/service.sh" "$1" ;;
    *) printf 'Usage: %s {start|stop|restart|status}\n' "$0" >&2; exit 2 ;;
esac
INIT_SCRIPT
} > "$STATION_DOT_INIT_DIR/S99zstation-dot"
chmod 755 "$STATION_DOT_INIT_DIR/S99zstation-dot"
cleanup_root_mount

if "$STATION_DOT_DIR/station-dot" --check-config "$STATION_DOT_DIR/config.toml"; then
    if [ "${STATION_DOT_NO_START:-0}" != 1 ]; then
        "$STATION_DOT_DIR/scripts/service.sh" start
    fi
else
    printf 'Configuration check failed; edit config.toml or run service.sh configure before starting.\n' >&2
fi

if [ "$enable_uniproxy" = 1 ]; then
    if [ "$json_api" = 1 ]; then
        "$STATION_DOT_DIR/scripts/uniproxy_hook.sh" enable --json-api
    else
        "$STATION_DOT_DIR/scripts/uniproxy_hook.sh" enable
    fi
fi
printf 'Installed station-dot in %s\n' "$STATION_DOT_DIR"
