r"""dlss_hotkey.py -- global hotkey daemon: F8 toggles the DLSS5_Feed effect chain on/off.

Writes the add-on TECHNIQUES marker (the same mechanism quality_ctl.ps1 uses), so the change
applies within ~64 frames. Audible beep = feedback (high = DLSS5 on, low = DLSS5 off).

Run in background (from the workspace root, or set DLSS5_WORKSPACE / DLSS5_SHIM_DIR /
DLSS5_TMP_DIR):
  python tools\dlss_hotkey.py
Stop: kill the process / job.
"""
import ctypes
import os
import time
import winsound

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
u32 = ctypes.WinDLL("user32", use_last_error=True)

ROOT = os.environ.get("DLSS5_WORKSPACE") or os.getcwd()
SHIM = os.environ.get("DLSS5_SHIM_DIR") or os.path.join(ROOT, "_stage", "shim")
TMP = os.environ.get("DLSS5_TMP_DIR") or os.path.join(ROOT, "_stage", "tmp")
STATE = os.path.join(TMP, "dlss_hotkey_state.txt")
SEQ = os.path.join(TMP, "dlss_hotkey_seq.txt")
LOG = os.path.join(TMP, "dlss_hotkey.log")
MARKER = os.path.join(SHIM, "TECHNIQUES")
VK_F8 = 0x77


def log(msg):
    line = "%s  %s\n" % (time.strftime("%Y-%m-%d %H:%M:%S"), msg)
    with open(LOG, "a", encoding="utf-8") as f:
        f.write(line)


def read_state():
    try:
        with open(STATE) as f:
            return int(f.read().strip())
    except Exception:
        return 1


def write_state(v):
    with open(STATE, "w") as f:
        f.write(str(v))


def next_seq():
    try:
        with open(SEQ) as f:
            v = int(f.read().strip())
    except Exception:
        v = 500
    v += 1
    with open(SEQ, "w") as f:
        f.write(str(v))
    return v


def write_marker(text):
    tmp = MARKER + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="") as f:
        f.write(text)
    os.replace(tmp, MARKER)


def set_dlss(on):
    seq = next_seq()
    write_marker("# seq=%d\r\nDLSS5_Feed=%d\r\n" % (seq, 1 if on else 0))
    write_state(1 if on else 0)
    log("DLSS5_Feed=%d seq=%d" % (1 if on else 0, seq))
    try:
        winsound.Beep(1320 if on else 880, 70)
    except Exception:
        pass


def pressed(vk):
    return (u32.GetAsyncKeyState(vk) & 0x8000) != 0


def main():
    log("=== daemon start, state=%d (F8 toggles) ===" % read_state())
    prev = pressed(VK_F8)
    while True:
        cur = pressed(VK_F8)
        if cur and not prev:
            set_dlss(read_state() == 0)  # toggle
        prev = cur
        time.sleep(0.03)


if __name__ == "__main__":
    main()
