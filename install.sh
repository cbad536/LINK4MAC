#!/bin/bash
# LINK4MAC one-line install (SPEC.md X-6):
#   curl -fsSL https://raw.githubusercontent.com/cbad536/LINK4MAC/main/install.sh | bash
# Checks for the Xcode Command Line Tools, downloads the source, builds it, then runs `link4mac install`.
# Run from a LINK4MAC folder (bash install.sh), it builds that folder instead of downloading.
set -euo pipefail

REPO="${LINK4MAC_REPO:-https://github.com/cbad536/LINK4MAC.git}"

if ! xcode-select -p >/dev/null 2>&1 || ! /usr/bin/xcrun --find clang >/dev/null 2>&1; then
    echo "LINK4MAC is built from source and needs the Xcode Command Line Tools."
    xcode-select --install 2>/dev/null || true
    echo "Finish that install, then run this command again."
    exit 1
fi

here=""
if [ -n "${BASH_SOURCE[0]:-}" ] && [ -f "${BASH_SOURCE[0]}" ]; then
    here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
fi

if [ -n "$here" ] && [ -f "$here/src/build.sh" ] && [ -f "$here/driver/build.sh" ]; then
    root="$here"
    echo "building $root"
else
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/link4mac.XXXXXX")
    trap 'rm -rf "$tmp"' EXIT
    echo "downloading LINK4MAC"
    git clone -q --depth 1 "$REPO" "$tmp/LINK4MAC"
    root="$tmp/LINK4MAC"
fi

"$root/driver/build.sh"
"$root/src/build.sh"
/bin/sh "$root/src/link4mac" install
