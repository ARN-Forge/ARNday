#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Runs a command with a private D-Bus session and a throwaway gnome-keyring,
# so the libsecret secret-store test never touches the user's own keyring.
# HOME, XDG_DATA_HOME, XDG_RUNTIME_DIR and friends point into a temporary
# directory that is removed afterwards. The keyring's password is a fixed
# test value; the keyring and everything in it is deleted with the directory.
#
# Exit 77 (CTest skip) when dbus-run-session or gnome-keyring-daemon is missing.
#
# Usage: run_with_test_keyring.sh <command> [args...]
set -eu

if ! command -v dbus-run-session >/dev/null 2>&1 || ! command -v gnome-keyring-daemon >/dev/null 2>&1; then
    echo "SKIPPED: needs dbus-run-session and gnome-keyring-daemon (Debian/Ubuntu: dbus gnome-keyring)"
    exit 77
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/arnday-keyring-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT INT TERM
mkdir -m 700 "$tmp/home" "$tmp/data" "$tmp/config" "$tmp/cache" "$tmp/runtime"

export HOME="$tmp/home" XDG_DATA_HOME="$tmp/data" XDG_CONFIG_HOME="$tmp/config" \
       XDG_CACHE_HOME="$tmp/cache" XDG_RUNTIME_DIR="$tmp/runtime"
unset DBUS_SESSION_BUS_ADDRESS GNOME_KEYRING_CONTROL SSH_AUTH_SOCK

# Inside the private bus: start the keyring daemon unlocked with the test
# password (this creates the "login" collection as the default), then run the
# command. dbus-run-session stops the bus, and the daemon with it, at the end.
dbus-run-session -- sh -c '
    printf "%s" "arnday-test-keyring-password" |
        gnome-keyring-daemon --unlock --components=secrets >/dev/null 2>&1 &
    i=0
    until busctl --user status org.freedesktop.secrets >/dev/null 2>&1 ||
          dbus-send --session --print-reply --dest=org.freedesktop.DBus / org.freedesktop.DBus.NameHasOwner \
              string:org.freedesktop.secrets 2>/dev/null | grep -q "boolean true"; do
        i=$((i + 1))
        if [ "$i" -gt 100 ]; then echo "gnome-keyring-daemon did not start" >&2; exit 1; fi
        sleep 0.05
    done
    exec "$@"
' arnday-keyring "$@"
