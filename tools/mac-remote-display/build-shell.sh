#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUTPUT=${1:-"$HOME/Library/Application Support/RemoteDisplay/SunshineShell.app"}
mkdir -p "$OUTPUT/Contents/MacOS"
swiftc -O "$ROOT/MacSunshineShell.swift" \
  -framework Cocoa \
  -framework Security \
  -framework WebKit \
  -o "$OUTPUT/Contents/MacOS/SunshineShell"
/bin/cp "$ROOT/SunshineShell-Info.plist" "$OUTPUT/Contents/Info.plist"
mkdir -p "$OUTPUT/Contents/Resources"
/bin/cp "$ROOT/../../src_assets/common/assets/web/public/images/logo-sunshine-45.png" "$OUTPUT/Contents/Resources/SunshineMenu.png"
/usr/bin/xattr -cr "$OUTPUT"

# A stable local signing identity lets macOS keep the shell's privacy grants
# across rebuilt versions. Keep ad-hoc signing as an explicit escape hatch for
# one-off development builds, so a normal update can never silently change the
# app identity and trigger another privacy prompt.
SIGNING_IDENTITY=${SUNSHINE_CODESIGN_IDENTITY:-"Sunshine Local Development"}
SIGNING_KEYCHAIN=${SUNSHINE_CODESIGN_KEYCHAIN:-"$HOME/Library/Keychains/login.keychain-db"}
if /usr/bin/security find-certificate -c "$SIGNING_IDENTITY" "$SIGNING_KEYCHAIN" >/dev/null 2>&1; then
    /usr/bin/codesign --force --deep --sign "$SIGNING_IDENTITY" --keychain "$SIGNING_KEYCHAIN" "$OUTPUT"
elif [ "${SUNSHINE_ALLOW_ADHOC_SIGNING:-}" = "1" ]; then
    /usr/bin/codesign --force --deep --sign - "$OUTPUT"
else
    echo "Missing stable codesign identity '$SIGNING_IDENTITY'. Set SUNSHINE_ALLOW_ADHOC_SIGNING=1 only for a one-off development build." >&2
    exit 1
fi
/usr/bin/codesign --verify --strict --deep "$OUTPUT"
echo "$OUTPUT"
