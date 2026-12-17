#!/usr/bin/env python3
"""Live diagnostic capture for Kreo 2.4G Consumer Control (evdev + hidraw).

Simultaneously monitors the Kreo 3554:fa09 Consumer Control evdev node and
corresponding hidraw interface to diagnose:
  1. Rotary encoder bounce/reversal timing (dt between ticks, pulse width).
  2. Knob "sleep" state (whether raw USB HID packets arrive while evdev or
     Hyprland is silent, or whether release packets are dropped).
"""

import argparse
import glob
import os
import select
import signal
import struct
import sys
import time

EV_SYN = 0x00
EV_KEY = 0x01
EV_REL = 0x02
EV_MSC = 0x04

KEY_NAMES = {
    113: "KEY_MUTE",
    114: "KEY_VOLUMEDOWN",
    115: "KEY_VOLUMEUP",
    163: "KEY_NEXTSONG",
    164: "KEY_PLAYPAUSE",
    165: "KEY_PREVIOUSSONG",
    166: "KEY_STOPCD",
}

HID_CONSUMER_NAMES = {
    0x0000: "RELEASE",
    0x00E2: "MUTE",
    0x00E9: "VOL_UP",
    0x00EA: "VOL_DOWN",
    0x00B5: "SCAN_NEXT",
    0x00B6: "SCAN_PREV",
    0x00CD: "PLAY_PAUSE",
}

EVENT_STRUCT = struct.Struct("llHHi")  # 64-bit Linux struct input_event (24 bytes)

running = True


def handle_sig(_signum, _frame):
    global running
    running = False


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return f.read().strip()
    except OSError:
        return ""


def find_kreo_devices(vendor="3554", product="fa09"):
    event_path = None
    hidraw_path = None

    for ev_dir in sorted(glob.glob("/sys/class/input/event*")):
        dev_dir = os.path.join(ev_dir, "device")
        v = read_text(os.path.join(dev_dir, "id", "vendor")).lower()
        p = read_text(os.path.join(dev_dir, "id", "product")).lower()
        name = read_text(os.path.join(dev_dir, "name"))
        if v == vendor and p == product and "Consumer Control" in name and "Filtered" not in name:
            ev_name = os.path.basename(ev_dir)
            event_path = f"/dev/input/{ev_name}"
            # Walk up to HID device directory (e.g., .../0003:3554:FA09.0002)
            real_dev = os.path.realpath(dev_dir)
            hid_dev = os.path.dirname(os.path.dirname(real_dev))
            hidraw_matches = sorted(glob.glob(os.path.join(hid_dev, "hidraw", "hidraw*")))
            if hidraw_matches:
                hidraw_path = f"/dev/{os.path.basename(hidraw_matches[0])}"
            break

    return event_path, hidraw_path


def decode_hidraw(data):
    hex_str = " ".join(f"{b:02x}" for b in data)
    if len(data) >= 3 and data[0] == 0x05:
        usage = data[1] | (data[2] << 8)
        label = HID_CONSUMER_NAMES.get(usage, f"USAGE_0x{usage:04x}")
        return f"rid=0x05 {label} [{hex_str}]"
    return f"rid=0x{data[0]:02x} [{hex_str}]" if data else "empty"


def main():
    parser = argparse.ArgumentParser(description="Capture raw evdev + hidraw events for Kreo volume knob.")
    parser.add_argument("--event", help="Override evdev path (default: auto-detect)")
    parser.add_argument("--hidraw", help="Override hidraw path (default: auto-detect)")
    parser.add_argument("--duration", type=float, default=0.0, help="Stop after N seconds (0 = until Ctrl+C)")
    parser.add_argument("--log", help="Optional path to tee captured lines")
    args = parser.parse_args()

    auto_ev, auto_hid = find_kreo_devices()
    ev_path = args.event or auto_ev
    hid_path = args.hidraw or auto_hid

    if not ev_path:
        print("ERROR: Could not find Kreo 3554:fa09 Consumer Control evdev device.", file=sys.stderr)
        sys.exit(1)

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    ev_fd = os.open(ev_path, os.O_RDONLY | os.O_NONBLOCK)
    hid_fd = None
    if hid_path:
        try:
            hid_fd = os.open(hid_path, os.O_RDONLY | os.O_NONBLOCK)
        except OSError as e:
            print(f"WARN: Could not open {hid_path}: {e} (continuing with evdev only)", file=sys.stderr)

    log_fp = open(args.log, "w", encoding="utf-8") if args.log else None

    def emit(line):
        print(line, flush=True)
        if log_fp:
            log_fp.write(line + "\n")
            log_fp.flush()

    emit(f"# Capturing evdev={ev_path} hidraw={hid_path or 'none'}")
    emit("# Turn knob clockwise/counter-clockwise, reproduce sleep if possible, click mute/unmute. Ctrl+C to stop.")

    start_mono = time.monotonic()
    last_hid_ms = None
    last_vol_press_ms = None
    last_vol_dir = 0
    down_since_ms = {}
    counts = {"VOL_UP": 0, "VOL_DOWN": 0, "MUTE": 0, "HID_REPORTS": 0, "REVERSALS": 0}
    rev_dts = []
    pulse_widths = []

    fds = [ev_fd] + ([hid_fd] if hid_fd is not None else [])

    try:
        while running:
            if args.duration > 0 and (time.monotonic() - start_mono) >= args.duration:
                break

            rlist, _, _ = select.select(fds, [], [], 0.2)
            now_mono_ms = int((time.monotonic() - start_mono) * 1000)
            wall = time.strftime("%H:%M:%S") + f".{int((time.time() % 1) * 1000):03d}"

            if hid_fd is not None and hid_fd in rlist:
                while True:
                    try:
                        raw = os.read(hid_fd, 64)
                    except BlockingIOError:
                        break
                    if not raw:
                        break
                    counts["HID_REPORTS"] += 1
                    dt = -1 if last_hid_ms is None else (now_mono_ms - last_hid_ms)
                    last_hid_ms = now_mono_ms
                    emit(f"{wall} +{now_mono_ms:7d}ms [HIDRAW dt={dt:5d}ms] {decode_hidraw(raw)}")

            if ev_fd in rlist:
                while True:
                    try:
                        buf = os.read(ev_fd, EVENT_STRUCT.size * 16)
                    except BlockingIOError:
                        break
                    if not buf:
                        break
                    for off in range(0, len(buf), EVENT_STRUCT.size):
                        chunk = buf[off : off + EVENT_STRUCT.size]
                        if len(chunk) < EVENT_STRUCT.size:
                            break
                        _sec, _usec, ev_type, code, val = EVENT_STRUCT.unpack(chunk)
                        if ev_type == EV_SYN:
                            continue
                        if ev_type == EV_KEY:
                            kname = KEY_NAMES.get(code, f"KEY_{code}")
                            vname = {0: "UP  ", 1: "DOWN", 2: "REP "}.get(val, str(val))
                            extra = ""
                            if val == 1:
                                down_since_ms[code] = now_mono_ms
                                if code == 115:
                                    counts["VOL_UP"] += 1
                                    cur_dir = +1
                                elif code == 114:
                                    counts["VOL_DOWN"] += 1
                                    cur_dir = -1
                                else:
                                    if code == 113:
                                        counts["MUTE"] += 1
                                    cur_dir = 0
                                if cur_dir != 0:
                                    dt_vol = -1 if last_vol_press_ms is None else (now_mono_ms - last_vol_press_ms)
                                    if last_vol_dir != 0 and cur_dir != last_vol_dir:
                                        counts["REVERSALS"] += 1
                                        rev_dts.append(dt_vol)
                                        extra = f" dt_vol={dt_vol}ms [REVERSAL]"
                                    else:
                                        extra = f" dt_vol={dt_vol}ms"
                                    last_vol_press_ms = now_mono_ms
                                    last_vol_dir = cur_dir
                            elif val == 0 and code in down_since_ms:
                                pw = now_mono_ms - down_since_ms.pop(code)
                                pulse_widths.append(pw)
                                extra = f" held={pw}ms"
                            emit(f"{wall} +{now_mono_ms:7d}ms [EVDEV ] {kname:14s} {vname}{extra}")
                        elif ev_type == EV_REL:
                            emit(f"{wall} +{now_mono_ms:7d}ms [EVDEV ] EV_REL code={code} val={val}")
                        elif ev_type == EV_MSC:
                            # Skip MSC_SCAN noise unless unusual
                            pass
    finally:
        os.close(ev_fd)
        if hid_fd is not None:
            os.close(hid_fd)

        stuck = [KEY_NAMES.get(k, f"KEY_{k}") for k in down_since_ms]
        emit("# --- SUMMARY ---")
        emit(
            f"# counts: VOL_UP={counts['VOL_UP']} VOL_DOWN={counts['VOL_DOWN']} "
            f"MUTE={counts['MUTE']} HID_REPORTS={counts['HID_REPORTS']} REVERSALS={counts['REVERSALS']}"
        )
        if pulse_widths:
            emit(
                f"# pulse_width_ms: min={min(pulse_widths)} max={max(pulse_widths)} "
                f"avg={sum(pulse_widths)/len(pulse_widths):.1f}"
            )
        if rev_dts:
            emit(f"# reversal_dts_ms: {rev_dts}")
        emit(f"# stuck_keys_at_exit: {stuck or 'none'}")
        if log_fp:
            log_fp.close()


if __name__ == "__main__":
    main()
