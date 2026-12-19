#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
APP="$HOME/Library/Application Support/RemoteDisplay/SunshineShell.app"
PLIST="$HOME/Library/LaunchAgents/local.remotedisplay.shell.plist"
LOG_DIR="$HOME/Library/Logs/RemoteDisplay"
PLIST_DIR="$HOME/Library/LaunchAgents"
LABEL="local.remotedisplay.shell"
UID_VALUE=$(id -u)

mkdir -p "$APP" "$PLIST_DIR" "$LOG_DIR"

# Stop an older shell before replacing its executable. The shell protects
# against duplicate launches, so leaving the old process alive would make the
# new launchd job exit immediately after an update.
/bin/launchctl bootout "gui/$UID_VALUE/$LABEL" >/dev/null 2>&1 || true
for _pid in $(/usr/bin/pgrep -x SunshineShell || true); do
    /bin/kill "$_pid" >/dev/null 2>&1 || true
done
/bin/sleep 1

# Build the bundle in place, then render the per-user launchd path.
sh "$ROOT/build-shell.sh" "$APP" >/dev/null
/usr/bin/sed "s|__HOME__|$HOME|g" "$ROOT/launchd/$LABEL.plist.template" > "$PLIST"

/bin/launchctl bootstrap "gui/$UID_VALUE" "$PLIST"
/bin/launchctl kickstart -k "gui/$UID_VALUE/$LABEL"

# Keep the launchd job attached to the bundle through /usr/bin/open -W. A plain
# open returns before the application is attached to the login session, so the
# startup job can look successful while the control shell never appears.
for _attempt in 1 2 3 4 5; do
    if /usr/bin/pgrep -f "$APP/Contents/MacOS/SunshineShell" >/dev/null 2>&1; then
        break
    fi
    /bin/sleep 1
done
echo "$APP"
