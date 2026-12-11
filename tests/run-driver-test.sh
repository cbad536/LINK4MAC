#!/bin/sh
# Build the driver, then load it in-process with a simulated host and check it. Installs nothing.
set -eu
cd "$(dirname "$0")/.."
driver/build.sh >/dev/null
mkdir -p build
clang -std=c11 -O1 -Wall -Wextra -Werror -o build/driver-test tests/driver-test.c -framework CoreAudio -framework CoreFoundation
build/driver-test build/LINK4MAC.driver/Contents/MacOS/LINK4MAC
