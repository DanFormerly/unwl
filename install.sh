#!/bin/sh
# Build unwl, install it to ~/.local/bin and optionally start it on login.
set -eu

usage() {
    cat <<'USAGE'
usage: sh install.sh [--startup | --no-startup]
  --startup      start the daemon now and on every login
  --no-startup   do not start on login (turns it off if it was on)
With no option the script asks. Without a terminal it leaves the setting alone.
USAGE
}

die() { echo "install: $*" >&2; exit 1; }

startup=
for arg in "$@"; do
    case $arg in
        --startup) startup=yes ;;
        --no-startup) startup=no ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done

[ "$(id -u)" -ne 0 ] || die "run as your normal user, not root"

for tool in gcc pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || die "$tool is not installed"
done
for lib in libsystemd libevdev libpng; do
    pkg-config --exists "$lib" || die "development files for $lib are missing"
done

src=$(cd "$(dirname "$0")" && pwd)
bin=$HOME/.local/bin
unit=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/unwl.service

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

echo "building..."
# pkg-config output is meant to be split into words
# shellcheck disable=SC2046
gcc -O2 -o "$tmp/unwl" "$src/unwl.c" $(pkg-config --cflags --libs libsystemd libevdev libpng) -lm || die "build failed"
install -Dm755 "$tmp/unwl" "$bin/unwl"
echo "installed $bin/unwl"

# KWin only lets a program take screenshots if a desktop file asks for it
apps=${XDG_DATA_HOME:-$HOME/.local/share}/applications
mkdir -p "$apps"
cat > "$apps/unwl.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=unwl
Exec=$bin/unwl
NoDisplay=true
X-KDE-DBUS-Restricted-Interfaces=org.kde.KWin.ScreenShot2
DESKTOP
if command -v kbuildsycoca6 >/dev/null 2>&1; then
    kbuildsycoca6 >/dev/null 2>&1 || true
fi

if [ -z "$startup" ] && [ -t 0 ]; then
    echo
    echo "Start unwl automatically on login?"
    echo "While it runs, any program in your session can control your keyboard and mouse."
    echo "Answering no also turns off startup if it is on now."
    printf '[y/N] '
    read -r reply || reply=
    case $reply in
        [Yy]|[Yy][Ee][Ss]) startup=yes ;;
        *) startup=no ;;
    esac
fi

have_systemd() { systemctl --user show-environment >/dev/null 2>&1; }

case $startup in
yes)
    have_systemd || die "no systemd user session; unwl is installed but startup was not set up"
    mkdir -p "$(dirname "$unit")"
    cat > "$unit" <<'UNIT'
[Unit]
Description=unwl daemon
PartOf=graphical-session.target
After=graphical-session.target

[Service]
ExecStart=%h/.local/bin/unwl daemon
Restart=on-failure

[Install]
WantedBy=graphical-session.target
UNIT
    systemctl --user daemon-reload
    # only one daemon can run: stop the service and any copy started by hand
    systemctl --user stop unwl.service 2>/dev/null || true
    pkill -u "$(id -u)" -f '^([^ ]*/)?unwl daemon$' 2>/dev/null || true
    sleep 1
    systemctl --user enable unwl.service
    systemctl --user restart unwl.service
    echo "startup: on (the daemon is running now)"
    ;;
no)
    if [ -f "$unit" ] && have_systemd; then
        systemctl --user disable --now unwl.service
        echo "startup: off (service disabled and stopped)"
    else
        echo "startup: off"
    fi
    echo "start it when you need it: unwl daemon &"
    ;;
*)
    echo "startup: unchanged"
    if have_systemd && systemctl --user is-active --quiet unwl.service; then
        systemctl --user restart unwl.service
        echo "restarted the running service"
    fi
    ;;
esac

[ -w /dev/uinput ] || echo "warning: /dev/uinput is not writable, so input injection will not work (see README)"
case ":$PATH:" in
    *":$bin:"*) ;;
    *) echo "warning: $bin is not in your PATH" ;;
esac
if [ "$startup" != yes ]; then
    echo "if a daemon was already running, restart it to use this build"
fi
echo "check with: unwl status"
