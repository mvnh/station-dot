#!/bin/sh
set -eu

QUASAR_CFG=${QUASAR_CFG:-/system/vendor/quasar/quasar.cfg}
QUASAR_BACKUP=${QUASAR_BACKUP:-/data/opt/backup/quasar.cfg.orig}
QUASAR_OVERLAY=${QUASAR_OVERLAY:-/tmp/station-dot-quasar.cfg}
UNIPROXY_PORT=${UNIPROXY_PORT:-18080}
UNIPROXY_RESTART_MAIND=${UNIPROXY_RESTART_MAIND:-1}
UNIPROXY_USE_BIND_MOUNT=${UNIPROXY_USE_BIND_MOUNT:-1}

usage() {
    printf 'Usage: %s {enable [--json-api]|disable|status}\n' "$0" >&2
    exit 2
}

is_mounted() {
    if [ -r /proc/mounts ]; then
        awk -v target="$QUASAR_CFG" '$2 == target { found = 1 } END { exit !found }' /proc/mounts
    else
        mount | awk -v target="$QUASAR_CFG" '
            index($0, " on " target " (") || index($0, " on " target " type ") { found = 1 }
            END { exit !found }'
    fi
}

restart_maind() {
    [ "$UNIPROXY_RESTART_MAIND" = 1 ] || return 0
    # quasar_launcher2 respawns maind; do not kill the launcher or other processes.
    ps | grep '[m]aind --plum' | while read -r pid rest; do
        case "$pid" in ''|*[!0-9]*) continue ;; esac
        kill -TERM "$pid"
    done
}

command=${1:-}
[ "$#" -gt 0 ] || usage
shift
case "$command" in
    status)
        [ "$#" -eq 0 ] || usage
        if is_mounted; then
            printf 'Bind mount active: %s\n' "$QUASAR_CFG"
        else
            printf 'Not mounted: %s\n' "$QUASAR_CFG"
        fi
        grep -e '"uniProxyUrl"' -e '"useProtoAliceApi"' "$QUASAR_CFG"
        exit 0
        ;;
    enable)
        json_api=0
        case "$#" in
            0) ;;
            1) [ "$1" = --json-api ] || usage; json_api=1 ;;
            *) usage ;;
        esac
        if [ "$UNIPROXY_USE_BIND_MOUNT" = 1 ] && is_mounted; then
            umount "$QUASAR_CFG"
        fi
        if [ ! -f "$QUASAR_CFG" ] || ! grep -q '"uniProxyUrl"' "$QUASAR_CFG"; then
            printf 'Missing quasar.cfg or uniProxyUrl: %s\n' "$QUASAR_CFG" >&2
            exit 1
        fi
        case "$UNIPROXY_PORT" in
            ''|*[!0-9]*) printf 'Invalid Uniproxy port: %s\n' "$UNIPROXY_PORT" >&2; exit 1 ;;
        esac
        # Strip leading zeroes so shell numeric comparisons never interpret octal.
        port=$(printf '%s\n' "$UNIPROXY_PORT" | sed 's/^0*//')
        if [ "${#port}" -gt 5 ] || [ "${port:-0}" -lt 1024 ] || [ "${port:-0}" -gt 65535 ]; then
            printf 'Uniproxy port must be in [1024, 65535]\n' >&2
            exit 1
        fi
        ;;
    disable)
        [ "$#" -eq 0 ] || usage
        if [ "$UNIPROXY_USE_BIND_MOUNT" = 1 ]; then
            if is_mounted; then
                umount "$QUASAR_CFG"
            fi
            rm -f "$QUASAR_OVERLAY"
            restart_maind
            exit 0
        fi
        if [ ! -f "$QUASAR_BACKUP" ]; then
            printf 'No backup to restore: %s\n' "$QUASAR_BACKUP"
            exit 0
        fi
        ;;
    *) usage ;;
esac

tmp=${QUASAR_CFG}.tmp
if [ "$UNIPROXY_USE_BIND_MOUNT" = 1 ]; then
    tmp=${QUASAR_OVERLAY}.tmp
fi
trap 'rm -f "$tmp"' 0
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

if [ "$command" = enable ]; then
    source=$QUASAR_CFG
    if [ "$UNIPROXY_USE_BIND_MOUNT" = 0 ]; then
        mkdir -p "$(dirname "$QUASAR_BACKUP")"
        if [ ! -e "$QUASAR_BACKUP" ] && [ ! -L "$QUASAR_BACKUP" ]; then
            cp -p "$QUASAR_CFG" "$QUASAR_BACKUP"
            cmp -s "$QUASAR_CFG" "$QUASAR_BACKUP"
        fi
        source=$QUASAR_BACKUP
        # Preserve the live file's permissions in host copy mode.
        cp -p "$QUASAR_CFG" "$tmp"
    fi
    if [ "$json_api" = 1 ]; then
        sed -e "s|\(\"uniProxyUrl\"[[:space:]]*:[[:space:]]*\)\"[^\"]*\"|\1\"ws://127.0.0.1:${UNIPROXY_PORT}/uni.ws\"|g" \
            -e 's/\("useProtoAliceApi"[[:space:]]*:[[:space:]]*\)true/\1false/g' \
            "$source" > "$tmp"
    else
        sed "s|\(\"uniProxyUrl\"[[:space:]]*:[[:space:]]*\)\"[^\"]*\"|\1\"ws://127.0.0.1:${UNIPROXY_PORT}/uni.ws\"|g" \
            "$source" > "$tmp"
    fi
    [ -s "$tmp" ]
    grep -Fq "ws://127.0.0.1:${UNIPROXY_PORT}/uni.ws" "$tmp"
    if [ "$UNIPROXY_USE_BIND_MOUNT" = 1 ]; then
        chmod 644 "$tmp"
        mv -f "$tmp" "$QUASAR_OVERLAY"
        mount --bind "$QUASAR_OVERLAY" "$QUASAR_CFG"
    else
        mv -f "$tmp" "$QUASAR_CFG"
    fi
else
    cp -p "$QUASAR_BACKUP" "$tmp"
    mv -f "$tmp" "$QUASAR_CFG"
    cmp -s "$QUASAR_BACKUP" "$QUASAR_CFG"
fi
restart_maind
