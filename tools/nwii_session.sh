#!/bin/sh
# Run a command in a private headless sway and capture the screen.
#
# The beds' kiosk may be in use for something else (Vita2Native, a manual
# session, another agent). This starts its own compositor on a fresh socket, so
# a test never touches what a person is looking at, and captures with grim.
#
#   tools/nwii_session.sh -o /tmp/shot.png -d 12 -- ./run.sh config_vulkan.toml
#
#   -o FILE   capture here (BMP-free PNG, needs grim on the target)
#   -d SECS   wait this long before capturing (default 10)
#   -w WxH    compositor resolution (default 640x480)
#   -k        keep the compositor running and print its socket
#
# Run it on the bed, as the user that owns the kiosk, with XDG_RUNTIME_DIR set.
set -eu

out=""
delay=10
size=640x480
keep=0
while [ $# -gt 0 ]; do
    case "$1" in
        -o) out=$2; shift 2 ;;
        -d) delay=$2; shift 2 ;;
        -w) size=$2; shift 2 ;;
        -k) keep=1; shift ;;
        --) shift; break ;;
        *) echo "usage: $0 [-o out.png] [-d secs] [-w WxH] [-k] -- command..." >&2; exit 2 ;;
    esac
done
[ $# -gt 0 ] || { echo "no command given" >&2; exit 2; }

runtime=${XDG_RUNTIME_DIR:?XDG_RUNTIME_DIR must be set}
work=$(mktemp -d "${TMPDIR:-/tmp}/nwii-session.XXXXXX")
conf="$work/sway.conf"
log="$work/sway.log"

printf 'xwayland disable\noutput * resolution %s\noutput * bg #000000 solid_color\nfor_window [app_id=".*"] fullscreen enable\nfor_window [class=".*"] fullscreen enable\n' \
    "$size" > "$conf"

before=$(ls "$runtime"/wayland-[0-9]* 2>/dev/null | grep -v '\.lock$' || true)

WLR_BACKENDS=headless WLR_RENDERER=gles2 WLR_LIBINPUT_NO_DEVICES=1 \
    WLR_NO_HARDWARE_CURSORS=1 sway -c "$conf" > "$log" 2>&1 &
sway_pid=$!

cleanup() {
    [ "$keep" -eq 1 ] && return 0
    kill "$sway_pid" 2>/dev/null || true
    wait "$sway_pid" 2>/dev/null || true
    rm -rf "$work"
}
trap 'cleanup' EXIT INT TERM

# Wait for the compositor to create its socket.
socket=""
i=0
while [ $i -lt 100 ]; do
    i=$((i + 1))
    for s in $(ls "$runtime"/wayland-[0-9]* 2>/dev/null | grep -v '\.lock$'); do
        case " $before " in *" $s "*) ;; *) socket=$s ;; esac
    done
    [ -n "$socket" ] && break
    sleep 0.1
done
if [ -z "$socket" ]; then
    echo "private sway did not start; log follows" >&2
    cat "$log" >&2
    exit 1
fi
echo "private session: $socket" >&2

if [ "$keep" -eq 1 ]; then
    echo "$socket"
    trap - EXIT INT TERM
fi

WAYLAND_DISPLAY=$(basename "$socket") "$@" &
cmd_pid=$!

if [ -n "$out" ] && [ "$delay" -gt 0 ]; then
    sleep "$delay"
    WAYLAND_DISPLAY=$(basename "$socket") grim "$out" || echo "grim failed" >&2
fi

wait "$cmd_pid"
