#!/bin/sh
set -eu

DOT_STATION_DIR=${DOT_STATION_DIR:-/data/opt/dot-station}
DOT_STATION_INIT_DIR=${DOT_STATION_INIT_DIR:-/etc/init.d}
DOT_STATION_PID_FILE=${DOT_STATION_PID_FILE:-/tmp/dot-station.pid}
DOT_STATION_LOG_FILE=${DOT_STATION_LOG_FILE:-/tmp/dot-station.log}
QUASAR_BACKUP=${QUASAR_BACKUP:-/data/opt/backup/quasar.cfg.orig}
export DOT_STATION_DIR DOT_STATION_INIT_DIR DOT_STATION_PID_FILE DOT_STATION_LOG_FILE

case "${1:-}" in
    '') keep_config=0 ;;
    --keep-config) keep_config=1 ;;
    *) printf 'Usage: %s [--keep-config]\n' "$0" >&2; exit 2 ;;
esac

uninstall() {
    # Reject a filesystem root before recursive removal, including paths such as /tmp/.. .
    if [ -d "$DOT_STATION_DIR" ]; then
        resolved_dir=$(CDPATH= cd "$DOT_STATION_DIR" && pwd -P)
        if [ "$resolved_dir" = / ]; then
            printf 'Refusing to uninstall from the filesystem root\n' >&2
            return 1
        fi
    fi
    if [ -f "$DOT_STATION_DIR/scripts/service.sh" ]; then
        sh "$DOT_STATION_DIR/scripts/service.sh" stop || :
    fi
    if [ -f "$DOT_STATION_DIR/scripts/uniproxy_hook.sh" ]; then
        sh "$DOT_STATION_DIR/scripts/uniproxy_hook.sh" disable
    elif [ -f "$QUASAR_BACKUP" ]; then
        # A package-side copy also restores backups from a partial installation.
        sh "$(dirname "$0")/uniproxy_hook.sh" disable
    fi
    rm -f "$DOT_STATION_INIT_DIR/S99dot-station"
    if [ "$keep_config" = 1 ] && [ -d "$DOT_STATION_DIR" ]; then
        for entry in "$DOT_STATION_DIR"/* "$DOT_STATION_DIR"/.[!.]* "$DOT_STATION_DIR"/..?*; do
            [ -e "$entry" ] || [ -L "$entry" ] || continue
            case "${entry##*/}" in config.toml|state) continue ;; esac
            rm -rf "$entry"
        done
        printf 'Removed Dot Station; preserved config.toml and state/ in %s\n' "$DOT_STATION_DIR"
    else
        rm -rf "$DOT_STATION_DIR"
        printf 'Removed Dot Station\n'
    fi
}

uninstall
