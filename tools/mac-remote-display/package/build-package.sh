#!/bin/bash
# Build a self-contained Mac install package: Sunshine.app (Qt, OpenSSL and
# miniupnpc bundled), the RemoteDisplay virtual screen, the launcher, the menu
# bar shell, launchd templates and install/rollback scripts.
#
# Usage: build-package.sh <cmake-build-dir> <output-dir>
set -euo pipefail

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
TOOLS=$(dirname "$HERE")
REPO=$(CDPATH= cd -- "$TOOLS/../.." && pwd)
BUILD=$(CDPATH= cd -- "${1:?cmake build dir}" && pwd)
OUT=${2:?output dir}
BREW=${SUNSHINE_BREW_PREFIX:-$(brew --prefix 2>/dev/null || echo /opt/homebrew)}
QT=${QT_DIR:-$(brew --prefix qt 2>/dev/null || echo "$BREW/opt/qt")}
IDENTITY=${SUNSHINE_CODESIGN_IDENTITY:--}
export PATH="$BREW/bin:$HOME/.local/bin:$PATH"

if [ -n "$(git -C "$REPO" status --porcelain -- src src_assets tools cmake CMakeLists.txt)" ]; then
  echo "Source tree has uncommitted changes; commit before packaging." >&2
  exit 1
fi
NAME="Sunshine-Mac-$(date +%Y%m%d)-$(git -C "$REPO" rev-parse --short HEAD)"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
STAGE="$WORK/$NAME"
mkdir -p "$STAGE/RemoteDisplay/bin" "$STAGE/launchd" "$OUT"

echo "== build Sunshine and web UI"
ninja -C "$BUILD" sunshine web-ui >/dev/null

echo "== Sunshine.app"
APP="$STAGE/Sunshine.app"
ditto "$BUILD/Sunshine.app" "$APP"
rsync -a --delete "$BUILD/assets/web/" "$APP/Contents/Resources/assets/web/"
# Default app list Sunshine copies into the user config on first start.
cp "$REPO/src_assets/macos/assets/apps.json" "$APP/Contents/Resources/assets/apps.json"
"$QT/bin/macdeployqt" "$APP" -libpath="$BREW/opt/openssl@3/lib" -libpath="$BREW/opt/miniupnpc/lib" >/dev/null 2>&1
if otool -L "$APP"/Contents/MacOS/* "$APP"/Contents/Frameworks/*.dylib | grep -qE "($BREW|$QT)"; then
  echo "Bundle still links libraries outside the app." >&2
  exit 1
fi
# Sign inside-out: libraries, frameworks, plug-ins, helpers, then the app.
find "$APP/Contents/Frameworks" "$APP/Contents/PlugIns" -name '*.dylib' -type f -print0 |
  xargs -0 codesign -f -s "$IDENTITY" --options runtime
for fw in "$APP"/Contents/Frameworks/*.framework; do
  codesign -f -s "$IDENTITY" --options runtime "$fw"
done
for helper in sunshine-display-mode sunshine-status; do
  codesign -f -s "$IDENTITY" --options runtime "$APP/Contents/MacOS/$helper"
done
codesign -f -s "$IDENTITY" --options runtime --entitlements "$HERE/sunshine.entitlements" "$APP"
codesign --verify --strict --deep "$APP"

echo "== RemoteDisplay virtual screen"
clang -fobjc-arc -O2 -framework Cocoa -framework CoreGraphics -o "$STAGE/RemoteDisplay/bin/remote-display" "$TOOLS/remote-display.m"
codesign -f -s - "$STAGE/RemoteDisplay/bin/remote-display"
# 0: our screen is online, 1: it is not (another tool's screen may be); 2 means the build is unusable.
check_status=0
"$STAGE/RemoteDisplay/bin/remote-display" --check >/dev/null || check_status=$?
[ "$check_status" -le 1 ] || { echo "remote-display --check failed ($check_status)." >&2; exit 1; }
cp "$TOOLS/start-sunshine.py" "$STAGE/RemoteDisplay/bin/"
cp "$TOOLS/printer-bridge.py" "$STAGE/RemoteDisplay/bin/"
chmod +x "$STAGE/RemoteDisplay/bin/start-sunshine.py" "$STAGE/RemoteDisplay/bin/printer-bridge.py"
cp "$BREW/etc/openssl@3/openssl.cnf" "$STAGE/RemoteDisplay/openssl.cnf"

echo "== SunshineShell.app"
sh "$TOOLS/build-shell.sh" "$STAGE/RemoteDisplay/SunshineShell.app" >/dev/null

cp "$TOOLS"/launchd/*.template "$STAGE/launchd/"
cp "$HERE/install.sh" "$HERE/rollback.sh" "$HERE/安装说明.md" "$STAGE/"
chmod +x "$STAGE/install.sh" "$STAGE/rollback.sh"
git -C "$REPO" log -1 --format='commit %H%nbranch %D%ndate %ci' > "$STAGE/VERSION.txt"
(cd "$STAGE" && find . -type f ! -name SHA256SUMS.txt -print0 | sort -z | xargs -0 shasum -a 256 > SHA256SUMS.txt)

echo "== zip"
rm -f "$OUT/$NAME.zip"
ditto -c -k --sequesterRsrc --keepParent "$STAGE" "$OUT/$NAME.zip"
shasum -a 256 "$OUT/$NAME.zip"
