# kreo-knob-filter

Lightweight C / Objective-C rotary-encoder bounce filter for the **Kreo 2.4G wireless keyboard** volume knob on **Linux** (`libevdev`/`uinput`) and **macOS** (`CGEventTap`).

Fixes mechanical EC11 rotary encoder contact bounce (where turning the volume knob up sends erratic opposite-direction volume-down jumps) and adds mute hold-repeat protection plus CSV telemetry.

## One-Line Install & Setup (Linux & macOS)

```bash
curl -fsSL https://raw.githubusercontent.com/godsplanhk/kreo-knob-filter/main/install.sh | bash
```

Or from a local clone:

```bash
./install.sh
```

What this does automatically:
- **Linux**: Compiles `linux/kreo-knob-filter.c` against `libevdev`, installs `/usr/local/bin/kreo-knob-filter`, and enables/restarts `kreo-knob-filter.service` via `systemd` (auto-grabs `CX 2.4G Wireless Receiver Consumer Control` and exposes a clean keyboard-only virtual `uinput` device).
- **macOS**: Compiles `macos/kreo-knob-filter-mac.m` with `clang`, installs `/usr/local/bin/kreo-knob-filter`, and registers `~/Library/LaunchAgents/com.local.kreo-knob-filter.plist` (works over 2.4G dongle, Bluetooth, and wired USB).

### macOS One-Time Permission
After running `./install.sh` on macOS, grant Accessibility access so the event tap can filter system volume events:
1. Open **System Settings → Privacy & Security → Accessibility**
2. Click **+**, press `Cmd+Shift+G`, go to `/usr/local/bin`, and select `kreo-knob-filter`
3. Restart the agent:
   ```bash
   launchctl kickstart -k gui/$(id -u)/com.local.kreo-knob-filter
   ```

## How It Works

Both Linux and macOS share the exact same state machine in `common/filter.h`:
- **Direction lock (`--lock-ms`, default `1000`)**: Locks the active turn direction for 1 second after each valid tick. After a pause longer than this, the first tick in either direction responds immediately.
- **Bounce burst suppression (`--bounce-ms`, default `30`)**: Ignores back-to-back firmware bounce bursts (< 30 ms apart; calibrated to Kreo's 20 ms pulse / 22 ms minimum cadence).
- **Reversal confirmation (`--rev-ticks`, default `3`)**: While actively turning, requires 3 consecutive valid opposite ticks (each within `--rev-gap-ms`, default `450 ms`) to flip direction.
- **Paired press/release suppression**: When a bounced volume key press is dropped, its matching release is also suppressed cleanly.
- **Mute reset & anti-repeat**: Clicking mute resets the direction lock so the next turn in either direction responds on the first detent. On macOS, held mute auto-repeat is suppressed by default (`--allow-mute-repeat` to re-enable).
- **Linux sleep / stuck-key safeguards**: Synthesizes a release if a volume key stays down past `--release-timeout-ms` (`120 ms`) and passively monitors sibling `/dev/hidraw*` to detect/recover any `hid-input`-swallowed volume reports.

## Customizing Parameters

Override defaults via environment variables during install:

```bash
LOCK_MS=800 REV_TICKS=2 ./install.sh
```

| Flag | Env Var | Default | Description |
| --- | --- | --- | --- |
| `-l, --lock-ms` | `LOCK_MS` | `1000` | Direction lock window (ms) after last accepted tick |
| `-b, --bounce-ms` | `BOUNCE_MS` | `30` | Minimum gap (ms) between reversal ticks to filter bounce bursts |
| `-r, --rev-ticks` | `REV_TICKS` | `3` | Opposite ticks needed to reverse within lock window |
| `-g, --rev-gap-ms` | `REV_GAP_MS` | `450` | Max gap (ms) between reversal ticks before counter resets |
| `-t, --release-timeout-ms` | `RELEASE_TIMEOUT_MS` | `120` | *(Linux)* Synthesize key release if stuck down past N ms |
| `--allow-mute-repeat` | `ALLOW_MUTE_REPEAT=1` | off | *(macOS)* Allow held mute key to auto-repeat |
| `-L, --log-file` | `LOG_FILE` | OS default | CSV log path (`/var/log/kreo-knob-filter.csv` on Linux, `~/Library/Logs/kreo-knob-filter.csv` on macOS) |
| `-M, --log-max-kb` | `LOG_MAX_KB` | `2048` | Max CSV log size (KB) before rotating to `.1` |
| `-v, --verbose` | — | off | Print live `ALLOW` / `DROP` decisions to stderr |

## Development & Unit Tests

```bash
make clean all test
```

## Uninstall

```bash
curl -fsSL https://raw.githubusercontent.com/godsplanhk/kreo-knob-filter/main/uninstall.sh | bash
```

## License

MIT
