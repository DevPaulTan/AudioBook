#!/bin/sh
# Launcher for Audiobooks (App Center). The app lives in the Audiobooks folder next to this script.
DIR="$(cd "$(dirname "$0")" && pwd)/Audiobooks"
cd "$DIR" || exit 1
chmod +x ./audiobooks 2>/dev/null
./audiobooks > "$DIR/log.txt" 2>&1
sync
