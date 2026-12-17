#!/usr/bin/env bash
set -euo pipefail

BIN_PATH="/usr/local/bin/kreo-knob-filter"

case "$(uname -s)" in
    Linux)
        echo "==> Stopping and removing systemd service..."
        sudo systemctl disable --now kreo-knob-filter.service 2>/dev/null || true
        sudo rm -f /etc/systemd/system/kreo-knob-filter.service
        sudo systemctl daemon-reload
        echo "==> Removing $BIN_PATH..."
        sudo rm -f "$BIN_PATH"
        echo "Uninstalled kreo-knob-filter."
        ;;
    Darwin)
        PLIST="$HOME/Library/LaunchAgents/com.local.kreo-knob-filter.plist"
        echo "==> Unloading LaunchAgent..."
        launchctl bootout "gui/$(id -u)" "$PLIST" 2>/dev/null || true
        rm -f "$PLIST"
        echo "==> Removing $BIN_PATH..."
        sudo rm -f "$BIN_PATH"
        echo "Uninstalled kreo-knob-filter."
        ;;
    *)
        echo "Unsupported OS: $(uname -s)" >&2
        exit 1
        ;;
esac
