#!/bin/sh
set -eu

STATION_DOT_DIR=${STATION_DOT_DIR:-/data/opt/station-dot}
STATION_DOT_INIT_DIR=${STATION_DOT_INIT_DIR:-/etc/init.d}
STATION_DOT_PID_FILE=${STATION_DOT_PID_FILE:-/tmp/station-dot.pid}
STATION_DOT_LOG_FILE=${STATION_DOT_LOG_FILE:-/tmp/station-dot.log}
export STATION_DOT_DIR STATION_DOT_INIT_DIR STATION_DOT_PID_FILE STATION_DOT_LOG_FILE

read_pid() {
    pid=
    [ -f "$STATION_DOT_PID_FILE" ] || return 1
    IFS= read -r pid < "$STATION_DOT_PID_FILE" || [ -n "$pid" ] || return 1
    case "$pid" in ''|*[!0-9]*|0*) return 1 ;; esac
}

is_running() {
    read_pid && kill -0 "$pid" 2>/dev/null
}

start_service() {
    [ -w /proc/sys/kernel/printk ] && printf '1\n' > /proc/sys/kernel/printk 2>/dev/null || :
    [ -w /proc/sys/debug/exception-trace ] && printf '0\n' > /proc/sys/debug/exception-trace 2>/dev/null || :
    "$STATION_DOT_DIR/station-dot" --check-config "$STATION_DOT_DIR/config.toml" || return $?
    if is_running; then
        printf 'station-dot is already running (PID %s)\n' "$pid"
        return 0
    fi
    nohup "$STATION_DOT_DIR/station-dot" --run "$STATION_DOT_DIR/config.toml" >> "$STATION_DOT_LOG_FILE" 2>&1 </dev/null &
    pid=$!
    printf '%s\n' "$pid" > "$STATION_DOT_PID_FILE"
    printf 'Started station-dot (PID %s)\n' "$pid"
}

stop_service() {
    if is_running; then
        kill -TERM "$pid" 2>/dev/null || :
        waited=0
        while kill -0 "$pid" 2>/dev/null && [ "$waited" -lt 5 ]; do
            sleep 1
            waited=$((waited + 1))
        done
        if kill -0 "$pid" 2>/dev/null; then
            rm -f "$STATION_DOT_PID_FILE"
            printf 'station-dot (PID %s) has not exited after 5 seconds\n' "$pid" >&2
            return 1
        fi
    fi
    rm -f "$STATION_DOT_PID_FILE"
    printf 'station-dot stopped\n'
}

toml_string() {
    printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g'
}

configure() {
    umask 077
    tty_settings=
    config_tmp=
    cleanup_configure() {
        if [ -n "$tty_settings" ]; then
            stty "$tty_settings" || :
        fi
        if [ -n "$config_tmp" ]; then
            rm -f "$config_tmp"
        fi
    }
    trap cleanup_configure 0
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM

    printf 'Slack channel_id (C...): '
    IFS= read -r channel_id
    printf 'Dot bot_id (B...): '
    IFS= read -r bot_id
    if [ -t 0 ]; then
        tty_settings=$(stty -g)
        stty -echo
    fi
    printf 'SLACK_APP_TOKEN (xapp-...): '
    IFS= read -r app_token
    if [ -n "$tty_settings" ]; then
        stty "$tty_settings"
        printf '\n'
        stty -echo
    fi
    printf 'SLACK_BOT_TOKEN (xoxb-... or xoxp-...): '
    IFS= read -r bot_token
    if [ -n "$tty_settings" ]; then
        stty "$tty_settings"
        tty_settings=
        printf '\n'
    fi
    mkdir -p "$STATION_DOT_DIR"
    # Refuse an existing temporary file, including a symlink, before writing secrets.
    (set -C; : > "$STATION_DOT_DIR/config.toml.tmp") || return 1
    config_tmp=$STATION_DOT_DIR/config.toml.tmp
    {
        printf '[slack]\nchannel_id = "%s"\ndot_bot_id = "%s"\napp_token = "%s"\nbot_token = "%s"\n' \
            "$(toml_string "$channel_id")" "$(toml_string "$bot_id")" \
            "$(toml_string "$app_token")" "$(toml_string "$bot_token")"
        printf '\n[speech]\ntts_voice = "ermil.gpu"\n'
        printf '\n[hardware]\ndouble_tap_window_ms = 400\n'
        printf '\n[runtime]\nstate_dir = "%s"\nlog_level = "info"\n' "$(toml_string "$STATION_DOT_DIR/state")"
    } > "$config_tmp"
    chmod 600 "$config_tmp"
    mv -f "$config_tmp" "$STATION_DOT_DIR/config.toml"
    config_tmp=
    "$STATION_DOT_DIR/station-dot" --check-config "$STATION_DOT_DIR/config.toml"
}

case "${1:-}" in
    start) start_service ;;
    stop) stop_service ;;
    restart) stop_service && start_service ;;
    status)
        if is_running; then
            printf 'station-dot is running (PID %s)\n' "$pid"
        else
            printf 'station-dot is stopped\n'
            exit 3
        fi
        ;;
    configure) configure ;;
    *) printf 'Usage: %s {start|stop|restart|status|configure}\n' "$0" >&2; exit 2 ;;
esac
