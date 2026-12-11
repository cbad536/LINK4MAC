#!/bin/sh
# Build LINK4MAC.driver (universal arm64 + x86_64) into ../build and ad-hoc sign it (SPEC.md D-8).
# Installing it is a separate, admin step: see the README.
set -eu
cd "$(dirname "$0")"
OUT=../build/LINK4MAC.driver
rm -rf "$OUT"
mkdir -p "$OUT/Contents/MacOS"
cp Info.plist "$OUT/Contents/Info.plist"
clang -std=c11 -O2 -Wall -Wextra -Werror -arch arm64 -arch x86_64 -mmacosx-version-min=14.0 \
    -bundle -o "$OUT/Contents/MacOS/LINK4MAC" LINK4MAC.c \
    -framework CoreAudio -framework CoreFoundation
plutil -lint "$OUT/Contents/Info.plist" >/dev/null
codesign --force --sign - "$OUT"
echo "built $(cd "$(dirname "$OUT")" && pwd)/LINK4MAC.driver"
