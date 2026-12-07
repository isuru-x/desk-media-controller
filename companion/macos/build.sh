#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="$SCRIPT_DIR/desk_media_sync"

echo "Compiling native macOS companion -> $OUT"
clang -O2 -Wall -Wextra -fobjc-arc \
  -framework Foundation \
  -framework CoreAudio \
  -framework AudioToolbox \
  -framework IOKit \
  -framework CoreGraphics \
  -framework ImageIO \
  "$SCRIPT_DIR/desk_media_sync.m" \
  -o "$OUT"

strip -x "$OUT" 2>/dev/null || true
ls -lh "$OUT"
echo "Done! Test with: $OUT --check-ble"
