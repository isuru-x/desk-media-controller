#!/usr/bin/env bash
set -euo pipefail

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  cat <<'EOF'
Usage: ./companion/macos/install_autostart.sh [host]

Builds (if needed) and installs desk_media_sync into ~/.local/bin and registers a
LaunchAgent (~/Library/LaunchAgents/com.deskmediacontroller.sync.plist) so it
starts automatically in the background on macOS login.

  host   Optional ESP32 IP or hostname. Omit for zero-config UDP auto-discovery.
EOF
  exit 0
fi

HOST_ADDR="${1:-}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN_SRC="$SCRIPT_DIR/desk_media_sync"
INSTALL_DIR="$HOME/.local/bin"
INSTALL_BIN="$INSTALL_DIR/desk_media_sync"
LAUNCH_AGENTS_DIR="$HOME/Library/LaunchAgents"
LABEL="com.deskmediacontroller.sync"
PLIST="$LAUNCH_AGENTS_DIR/$LABEL.plist"
LOG_FILE="/tmp/desk_media_sync.log"

if [[ ! -x "$BIN_SRC" ]]; then
  echo "Binary not found at $BIN_SRC — compiling..."
  bash "$SCRIPT_DIR/build.sh"
fi

mkdir -p "$INSTALL_DIR" "$LAUNCH_AGENTS_DIR"
cp -f "$BIN_SRC" "$INSTALL_BIN"
chmod +x "$INSTALL_BIN"

xml_escape() {
  local s="$1"
  s="${s//&/&amp;}"
  s="${s//</&lt;}"
  s="${s//>/&gt;}"
  printf '%s' "$s"
}

HOST_ARG_XML=""
if [[ -n "$HOST_ADDR" ]]; then
  HOST_ARG_XML="        <string>$(xml_escape "$HOST_ADDR")</string>"$'\n'
fi

cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$LABEL</string>
    <key>ProgramArguments</key>
    <array>
        <string>$(xml_escape "$INSTALL_BIN")</string>
${HOST_ARG_XML}        <string>--quiet</string>
    </array>
    <key>EnvironmentVariables</key>
    <dict>
        <key>PATH</key>
        <string>/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin</string>
    </dict>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>ProcessType</key>
    <string>Background</string>
    <key>StandardOutPath</key>
    <string>$LOG_FILE</string>
    <key>StandardErrorPath</key>
    <string>$LOG_FILE</string>
</dict>
</plist>
EOF

UID_NUM="$(id -u)"
launchctl bootout "gui/$UID_NUM" "$PLIST" 2>/dev/null || launchctl unload -w "$PLIST" 2>/dev/null || true
if ! launchctl bootstrap "gui/$UID_NUM" "$PLIST" 2>/dev/null; then
  launchctl load -w "$PLIST"
fi

echo "Installed binary : $INSTALL_BIN"
echo "LaunchAgent      : $PLIST"
echo "Logs             : $LOG_FILE"
echo "Status check     : launchctl list | grep $LABEL"
