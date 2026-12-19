#!/bin/bash
# Restore the backup made by install.sh (the latest one unless a backup
# directory is given) and restart the services.
#
# Usage: ./rollback.sh [backup-dir]
set -euo pipefail

UIDV=$(id -u)
RD="$HOME/Library/Application Support/RemoteDisplay"
AGENTS="$HOME/Library/LaunchAgents"
LABELS="local.remotedisplay.shell local.remotedisplay.sunshine local.remotedisplay.owner"
BACKUP=${1:-$(ls -d "$RD"/backups/*/ 2>/dev/null | sort | tail -1)}
BACKUP=${BACKUP%/}
[ -n "$BACKUP" ] && [ -d "$BACKUP" ] || { echo "找不到备份。" >&2; exit 1; }
echo "== 从 $BACKUP 回退"
OWNER_WAS_RUNNING=0
pgrep -f "$RD/bin/remote-display" >/dev/null 2>&1 && OWNER_WAS_RUNNING=1

for l in $LABELS; do launchctl bootout "gui/$UIDV/$l" >/dev/null 2>&1 || true; done
for _ in $(seq 1 20); do
  pgrep -f "Sunshine.app/Contents/MacOS/Sunshine|SunshineShell|$RD/bin/remote-display" >/dev/null || break
  sleep 0.5
done
pkill -x SunshineShell >/dev/null 2>&1 || true

if [ -d "$BACKUP/Sunshine.app" ]; then
  rm -rf /Applications/Sunshine.app
  ditto "$BACKUP/Sunshine.app" /Applications/Sunshine.app
fi
for f in bin SunshineShell.app openssl.cnf; do
  if [ -e "$BACKUP/RemoteDisplay/$f" ]; then
    rm -rf "${RD:?}/$f"
    ditto "$BACKUP/RemoteDisplay/$f" "$RD/$f"
  fi
done
for l in $LABELS; do
  if [ -f "$BACKUP/LaunchAgents/$l.plist" ]; then
    cp -p "$BACKUP/LaunchAgents/$l.plist" "$AGENTS/"
    launchctl bootstrap "gui/$UIDV" "$AGENTS/$l.plist" || true
  fi
done
# Bring back the virtual screen if it was in use, so other tools do not raise their own.
if [ "$OWNER_WAS_RUNNING" = 1 ]; then
  LAST_MODE=$(sed -n 's/^mode \([0-9][0-9]*\)x\([0-9][0-9]*\)\(@\([0-9][0-9]*\)\)\{0,1\}$/\1 \2 \4/p' "$RD/last-mode" 2>/dev/null || true)
  launchctl kickstart "gui/$UIDV/local.remotedisplay.owner" || true
  for _ in $(seq 1 20); do
    "$RD/bin/remote-display" --check >/dev/null 2>&1 && break
    sleep 0.5
  done
  if "$RD/bin/remote-display" --check >/dev/null 2>&1 && [ -n "$LAST_MODE" ]; then
    # shellcheck disable=SC2086
    "$RD/bin/remote-display" --set-mode $LAST_MODE >/dev/null 2>&1 || true
  fi
fi
echo "回退完成。"
