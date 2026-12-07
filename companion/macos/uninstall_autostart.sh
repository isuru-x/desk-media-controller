#!/usr/bin/env bash
set -euo pipefail

LABEL="com.deskmediacontroller.sync"
PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"
INSTALL_BIN="$HOME/.local/bin/desk_media_sync"
UID_NUM="$(id -u)"

if [[ -f "$PLIST" ]]; then
  launchctl bootout "gui/$UID_NUM" "$PLIST" 2>/dev/null || launchctl unload -w "$PLIST" 2>/dev/null || true
  rm -f "$PLIST"
  echo "Removed LaunchAgent: $PLIST"
else
  echo "LaunchAgent not present: $PLIST"
fi

if [[ -f "$INSTALL_BIN" ]]; then
  rm -f "$INSTALL_BIN"
  echo "Removed binary: $INSTALL_BIN"
fi

echo "macOS companion auto-start uninstalled."
