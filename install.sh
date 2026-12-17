#!/usr/bin/env bash
set -euo pipefail

REPO_RAW="https://raw.githubusercontent.com/godsplanhk/kreo-knob-filter/main"
BIN_PATH="/usr/local/bin/kreo-knob-filter"

LOCK_MS="${LOCK_MS:-1000}"
BOUNCE_MS="${BOUNCE_MS:-30}"
REV_TICKS="${REV_TICKS:-3}"
REV_GAP_MS="${REV_GAP_MS:-450}"
RELEASE_TIMEOUT_MS="${RELEASE_TIMEOUT_MS:-120}"
ALLOW_MUTE_REPEAT="${ALLOW_MUTE_REPEAT:-0}"
LOG_MAX_KB="${LOG_MAX_KB:-2048}"

SCRIPT_DIR=""
if [ -n "${BASH_SOURCE[0]:-}" ] && [ -f "${BASH_SOURCE[0]}" ]; then
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

fetch_file() {
    local rel="$1"
    local dst="$2"
    mkdir -p "$(dirname "$dst")"
    if [ -n "$SCRIPT_DIR" ] && [ -f "$SCRIPT_DIR/$rel" ]; then
        cp "$SCRIPT_DIR/$rel" "$dst"
    else
        curl -fsSL "$REPO_RAW/$rel" -o "$dst"
    fi
}

install_linux() {
    echo "==> Detecting Linux environment..."

    local cc=""
    if command -v gcc >/dev/null 2>&1; then
        cc="gcc"
    elif command -v cc >/dev/null 2>&1; then
        cc="cc"
    elif command -v clang >/dev/null 2>&1; then
        cc="clang"
    else
        echo "Error: No C compiler found. Install gcc first:" >&2
        echo "  Arch:          sudo pacman -S gcc libevdev" >&2
        echo "  Debian/Ubuntu: sudo apt install gcc libevdev-dev pkg-config" >&2
        echo "  Fedora:        sudo dnf install gcc libevdev-devel pkgconf" >&2
        exit 1
    fi

    local cflags=""
    local libs="-levdev"
    if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists libevdev; then
        cflags="$(pkg-config --cflags libevdev)"
        libs="$(pkg-config --libs libevdev)"
    elif [ -d /usr/include/libevdev-1.0 ]; then
        cflags="-I/usr/include/libevdev-1.0"
    else
        echo "Error: libevdev development headers not found. Install them first:" >&2
        echo "  Arch:          sudo pacman -S libevdev" >&2
        echo "  Debian/Ubuntu: sudo apt install libevdev-dev pkg-config" >&2
        echo "  Fedora:        sudo dnf install libevdev-devel pkgconf" >&2
        exit 1
    fi

    echo "==> Fetching Linux source..."
    fetch_file "common/filter.h" "$TMP_DIR/common/filter.h"
    fetch_file "linux/kreo-knob-filter.c" "$TMP_DIR/linux/kreo-knob-filter.c"

    echo "==> Compiling Linux binary with $cc..."
    # shellcheck disable=SC2086
    "$cc" -O2 -Wall -Wextra -Werror -I"$TMP_DIR/common" \
        "$TMP_DIR/linux/kreo-knob-filter.c" \
        -o "$TMP_DIR/kreo-knob-filter" $cflags $libs

    echo "==> Installing binary to $BIN_PATH..."
    sudo mkdir -p /usr/local/bin
    sudo install -m 755 "$TMP_DIR/kreo-knob-filter" "$BIN_PATH"

    if [ ! -e /dev/uinput ]; then
        echo "==> Loading uinput kernel module..."
        sudo modprobe uinput || true
    fi

    local log_file="${LOG_FILE:-/var/log/kreo-knob-filter.csv}"

    echo "==> Installing systemd service..."
    cat > "$TMP_DIR/kreo-knob-filter.service" <<EOF
[Unit]
Description=Kreo 2.4G Volume Knob Bounce Filter
After=local-fs.target systemd-udevd.service

[Service]
Type=simple
ExecStart=$BIN_PATH --lock-ms $LOCK_MS --bounce-ms $BOUNCE_MS --rev-ticks $REV_TICKS --rev-gap-ms $REV_GAP_MS --release-timeout-ms $RELEASE_TIMEOUT_MS --log-file $log_file --log-max-kb $LOG_MAX_KB
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF

    sudo install -m 644 "$TMP_DIR/kreo-knob-filter.service" /etc/systemd/system/kreo-knob-filter.service
    sudo systemctl daemon-reload
    sudo systemctl enable kreo-knob-filter.service
    sudo systemctl restart kreo-knob-filter.service

    echo ""
    echo "Done! kreo-knob-filter is installed and running."
    echo "  Status:    systemctl status kreo-knob-filter.service"
    echo "  Knob log:  $log_file (auto-rotates at ${LOG_MAX_KB} KB)"
    echo "  Uninstall: curl -fsSL $REPO_RAW/uninstall.sh | bash"
}

install_macos() {
    echo "==> Detecting macOS environment..."

    if ! command -v clang >/dev/null 2>&1; then
        echo "Error: clang not found. Install Xcode Command Line Tools first:" >&2
        echo "  xcode-select --install" >&2
        exit 1
    fi

    echo "==> Fetching macOS source..."
    fetch_file "common/filter.h" "$TMP_DIR/common/filter.h"
    fetch_file "macos/kreo-knob-filter-mac.m" "$TMP_DIR/macos/kreo-knob-filter-mac.m"

    echo "==> Compiling macOS binary with clang..."
    clang -O2 -Wall -Wextra -Wno-deprecated-declarations -fobjc-arc \
        -I"$TMP_DIR/common" \
        -framework Cocoa \
        -framework ApplicationServices \
        -framework CoreGraphics \
        -framework CoreFoundation \
        "$TMP_DIR/macos/kreo-knob-filter-mac.m" \
        -o "$TMP_DIR/kreo-knob-filter"

    echo "==> Installing binary to $BIN_PATH..."
    sudo mkdir -p /usr/local/bin
    sudo install -m 755 "$TMP_DIR/kreo-knob-filter" "$BIN_PATH"

    local plist_dir="$HOME/Library/LaunchAgents"
    local plist_path="$plist_dir/com.local.kreo-knob-filter.plist"
    local log_file="${LOG_FILE:-$HOME/Library/Logs/kreo-knob-filter.csv}"
    mkdir -p "$plist_dir" "$(dirname "$log_file")"

    echo "==> Installing LaunchAgent ($plist_path)..."
    {
        cat <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>com.local.kreo-knob-filter</string>
    <key>ProgramArguments</key>
    <array>
        <string>$BIN_PATH</string>
        <string>--lock-ms</string>
        <string>$LOCK_MS</string>
        <string>--bounce-ms</string>
        <string>$BOUNCE_MS</string>
        <string>--rev-ticks</string>
        <string>$REV_TICKS</string>
        <string>--rev-gap-ms</string>
        <string>$REV_GAP_MS</string>
        <string>--log-file</string>
        <string>$log_file</string>
        <string>--log-max-kb</string>
        <string>$LOG_MAX_KB</string>
EOF
        if [ "$ALLOW_MUTE_REPEAT" = "1" ]; then
            echo "        <string>--allow-mute-repeat</string>"
        fi
        cat <<EOF
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
</dict>
</plist>
EOF
    } > "$plist_path"

    local uid
    uid="$(id -u)"
    launchctl bootout "gui/$uid" "$plist_path" 2>/dev/null || true
    launchctl bootstrap "gui/$uid" "$plist_path"

    echo ""
    echo "Done! Installed to $BIN_PATH and registered LaunchAgent."
    echo "  Knob log:  $log_file (auto-rotates at ${LOG_MAX_KB} KB)"
    echo ""
    echo "IMPORTANT (one-time macOS permission):"
    echo "  1. Open System Settings -> Privacy & Security -> Accessibility"
    echo "  2. Click '+', press Cmd+Shift+G, enter /usr/local/bin, and add kreo-knob-filter"
    echo "  3. Restart the agent:"
    echo "       launchctl kickstart -k gui/$uid/com.local.kreo-knob-filter"
    echo ""
    echo "  Uninstall: curl -fsSL $REPO_RAW/uninstall.sh | bash"
}

case "$(uname -s)" in
    Linux)  install_linux ;;
    Darwin) install_macos ;;
    *)
        echo "Error: Unsupported OS '$(uname -s)'. Supports Linux and macOS." >&2
        exit 1
        ;;
esac
