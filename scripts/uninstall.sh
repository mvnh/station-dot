#!/bin/sh
set -eu

STATION_DOT_DIR=${STATION_DOT_DIR:-/data/opt/station-dot}
STATION_DOT_INIT_DIR=${STATION_DOT_INIT_DIR:-/etc/init.d}
STATION_DOT_PID_FILE=${STATION_DOT_PID_FILE:-/tmp/station-dot.pid}
STATION_DOT_LOG_FILE=${STATION_DOT_LOG_FILE:-/tmp/station-dot.log}
QUASAR_BACKUP=${QUASAR_BACKUP:-/data/opt/backup/quasar.cfg.orig}
export STATION_DOT_DIR STATION_DOT_INIT_DIR STATION_DOT_PID_FILE STATION_DOT_LOG_FILE

case "${1:-}" in
    '') keep_config=0 ;;
    --keep-config) keep_config=1 ;;
    *) printf 'Usage: %s [--keep-config]\n' "$0" >&2; exit 2 ;;
esac

uninstall() {
    # Reject a filesystem root before recursive removal, including paths such as /tmp/.. .
    if [ -d "$STATION_DOT_DIR" ]; then
        resolved_dir=$(CDPATH= cd "$STATION_DOT_DIR" && pwd -P)
        if [ "$resolved_dir" = / ]; then
            printf 'Refusing to uninstall from the filesystem root\n' >&2
            return 1
        fi
    fi
    if [ -f "$STATION_DOT_DIR/scripts/service.sh" ]; then
        sh "$STATION_DOT_DIR/scripts/service.sh" stop || :
    fi
    if [ -f "$STATION_DOT_DIR/scripts/uniproxy_hook.sh" ]; then
        sh "$STATION_DOT_DIR/scripts/uniproxy_hook.sh" disable
    elif [ -f "$QUASAR_BACKUP" ]; then
        # A package-side copy also restores backups from a partial installation.
        sh "$(dirname "$0")/uniproxy_hook.sh" disable
    fi
    rm -f "$STATION_DOT_INIT_DIR/S99station-dot"
    if [ "$keep_config" = 1 ] && [ -d "$STATION_DOT_DIR" ]; then
        for entry in "$STATION_DOT_DIR"/* "$STATION_DOT_DIR"/.[!.]* "$STATION_DOT_DIR"/..?*; do
            [ -e "$entry" ] || [ -L "$entry" ] || continue
            case "${entry##*/}" in config.toml|state) continue ;; esac
            rm -rf "$entry"
        done
        printf 'Removed station-dot; preserved config.toml and state/ in %s\n' "$STATION_DOT_DIR"
    else
        rm -rf "$STATION_DOT_DIR"
        printf 'Removed station-dot\n'
    fi
}

uninstall
