#!/bin/bash
# Install or update Sunshine, the RemoteDisplay virtual screen, the launcher and
# the menu bar shell for the current user. Everything replaced is backed up
# first; rollback.sh restores the latest backup.
#
# Usage: ./install.sh [--yes]
set -euo pipefail

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
YES=${1:-}
UIDV=$(id -u)
RD="$HOME/Library/Application Support/RemoteDisplay"
AGENTS="$HOME/Library/LaunchAgents"
LOGS="$HOME/Library/Logs/RemoteDisplay"
STAMP=$(date +%Y%m%d-%H%M%S)
BACKUP="$RD/backups/$STAMP"
LABELS="local.remotedisplay.shell local.remotedisplay.sunshine local.remotedisplay.owner"

[ "$(uname -m)" = arm64 ] || { echo "需要 Apple 芯片的 Mac。" >&2; exit 1; }
(cd "$HERE" && shasum -a 256 -c SHA256SUMS.txt >/dev/null) || { echo "安装包文件校验不通过，请重新解压。" >&2; exit 1; }

[ "$(sw_vers -productVersion | cut -d. -f1)" -ge 27 ] || { echo "This package requires macOS 27.0 or later."; exit 1; }
OWNER_WAS_RUNNING=0
pgrep -f "$RD/bin/remote-display" >/dev/null 2>&1 && OWNER_WAS_RUNNING=1
if [ "$OWNER_WAS_RUNNING" = 1 ] && [ "$YES" != "--yes" ]; then
  echo "虚拟屏正在使用，安装时会短暂关闭再自动打开，正在串流的连接会断开。"
  read -r -p "继续安装？[y/N] " answer
  [ "$answer" = y ] || [ "$answer" = Y ] || exit 1
fi

xattr -dr com.apple.quarantine "$HERE" 2>/dev/null || true

echo "== 备份到 $BACKUP"
mkdir -p "$BACKUP/LaunchAgents" "$BACKUP/RemoteDisplay"
[ -d /Applications/Sunshine.app ] && ditto /Applications/Sunshine.app "$BACKUP/Sunshine.app"
for f in bin SunshineShell.app openssl.cnf; do
  [ -e "$RD/$f" ] && ditto "$RD/$f" "$BACKUP/RemoteDisplay/$f"
done
for l in $LABELS; do
  [ -f "$AGENTS/$l.plist" ] && cp -p "$AGENTS/$l.plist" "$BACKUP/LaunchAgents/"
done

echo "== 停止服务"
for l in $LABELS; do launchctl bootout "gui/$UIDV/$l" >/dev/null 2>&1 || true; done
for _ in $(seq 1 20); do
  pgrep -f "Sunshine.app/Contents/MacOS/Sunshine|SunshineShell|$RD/bin/remote-display" >/dev/null || break
  sleep 0.5
done
pkill -x SunshineShell >/dev/null 2>&1 || true
pkill -f "$RD/bin/start-sunshine.py --status" >/dev/null 2>&1 || true

echo "== 安装"
rm -rf /Applications/Sunshine.app
ditto "$HERE/Sunshine.app" /Applications/Sunshine.app
mkdir -p "$RD/bin" "$AGENTS" "$LOGS"
chmod 700 "$RD"
ditto "$HERE/RemoteDisplay/bin" "$RD/bin"
cp "$HERE/RemoteDisplay/openssl.cnf" "$RD/openssl.cnf"
rm -rf "$RD/SunshineShell.app"
ditto "$HERE/RemoteDisplay/SunshineShell.app" "$RD/SunshineShell.app"
for l in $LABELS; do
  sed "s|__HOME__|$HOME|g" "$HERE/launchd/$l.plist.template" > "$AGENTS/$l.plist"
done

echo "== 启动"
# The virtual screen service is loaded but not started: Sunshine raises it on demand.
launchctl bootstrap "gui/$UIDV" "$AGENTS/local.remotedisplay.owner.plist"
launchctl bootstrap "gui/$UIDV" "$AGENTS/local.remotedisplay.sunshine.plist"
launchctl bootstrap "gui/$UIDV" "$AGENTS/local.remotedisplay.shell.plist"
if [ "$OWNER_WAS_RUNNING" = 1 ]; then
  # Bring back the virtual screen that was in use before the update, at its last size and refresh rate.
  LAST_MODE=$(sed -n 's/^mode \([0-9][0-9]*\)x\([0-9][0-9]*\)\(@\([0-9][0-9]*\)\)\{0,1\}$/\1 \2 \4/p' "$RD/last-mode" 2>/dev/null || true)
  launchctl kickstart "gui/$UIDV/local.remotedisplay.owner"
  for _ in $(seq 1 20); do
    "$RD/bin/remote-display" --check >/dev/null 2>&1 && break
    sleep 0.5
  done
  if "$RD/bin/remote-display" --check >/dev/null 2>&1; then
    # shellcheck disable=SC2086
    [ -n "$LAST_MODE" ] && "$RD/bin/remote-display" --set-mode $LAST_MODE >/dev/null 2>&1 || true
    echo "虚拟屏已恢复"
  else
    echo "虚拟屏未能恢复，请看 $LOGS/owner-error.log。" >&2
  fi
else
  echo "虚拟屏按需启动：无屏连接时由 Sunshine 自动打开"
fi
codesign --verify --strict --deep /Applications/Sunshine.app || { echo "Sunshine.app 签名校验未通过。" >&2; exit 1; }
for _ in $(seq 1 30); do
  pgrep -f "/Applications/Sunshine.app/Contents/MacOS/Sunshine" >/dev/null && break
  sleep 1
done
if pgrep -f "/Applications/Sunshine.app/Contents/MacOS/Sunshine" >/dev/null; then
  # Keep the earliest baseline backup and this pre-install backup; prune intermediate ones.
  BASELINE_BACKUP=$(ls -1d "$RD"/backups/*/ 2>/dev/null | sort | head -n 1 || true)
  BASELINE_BACKUP=${BASELINE_BACKUP%/}
  for old_backup in "$RD"/backups/*/; do
    old_backup=${old_backup%/}
    [ -d "$old_backup" ] || continue
    if [ "$old_backup" != "$BACKUP" ] && [ "$old_backup" != "$BASELINE_BACKUP" ]; then
      rm -rf "$old_backup"
    fi
  done
  echo "安装完成，Sunshine 已启动。备份在 ${BACKUP}，需要回退时运行 rollback.sh。"
else
  echo "Sunshine 未启动，请看 $LOGS/sunshine-error.log；回退运行 rollback.sh。" >&2
  exit 1
fi
