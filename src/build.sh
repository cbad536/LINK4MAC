#!/bin/sh
# Build LINK4MAC.app (universal, ad-hoc signed) into ../build. D-7, D-8.
set -eu
cd "$(dirname "$0")"
APP=../build/LINK4MAC.app
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"
clang -std=gnu11 -fobjc-arc -O2 -Wall -Wextra -Werror -Wno-unused-parameter \
  -arch arm64 -arch x86_64 -mmacosx-version-min=14.0 \
  -o "$APP/Contents/MacOS/LINK4MAC" main.c log.c audio.c worker.c bt.m \
  -framework Foundation -framework IOBluetooth -framework IOKit \
  -framework CoreAudio -framework AudioToolbox -framework CoreFoundation
cp Info.plist "$APP/Contents/Info.plist"
plutil -lint -s "$APP/Contents/Info.plist"
codesign --force --sign - "$APP"
echo "built $(cd ../build && pwd)/LINK4MAC.app"
