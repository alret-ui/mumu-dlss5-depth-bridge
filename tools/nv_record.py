r"""nv_record.py -- drive the NVIDIA App overlay hotkeys (recording) from scripts.

Tested usage:
  <python> nv_record.py focus 0x002208A8
  <python> nv_record.py hotkey alt f9

Also supports combos like `hotkey win alt r` (Game Bar) if needed.
"""
import ctypes
import sys
import time

user32 = ctypes.WinDLL("user32", use_last_error=True)
user32.keybd_event.argtypes = [ctypes.c_ubyte, ctypes.c_ubyte, ctypes.c_uint, ctypes.c_size_t]

VK = {
    "alt": 0x12, "ctrl": 0x11, "shift": 0x10, "win": 0x5B,
    "f5": 0x74, "f6": 0x75, "f7": 0x76, "f8": 0x77, "f9": 0x78, "f10": 0x79, "f11": 0x7A, "f12": 0x7B,
    "pause": 0x13, "scroll": 0x91,
    "r": 0x52, "z": 0x5A, "g": 0x47, "s": 0x53,
}
KEYUP = 0x0002


def press_combo(keys, hold=0.06):
    for k in keys[:-1]:
        user32.keybd_event(VK[k], 0, 0, 0)
    user32.keybd_event(VK[keys[-1]], 0, 0, 0)
    time.sleep(hold)
    user32.keybd_event(VK[keys[-1]], 0, KEYUP, 0)
    for k in reversed(keys[:-1]):
        user32.keybd_event(VK[k], 0, KEYUP, 0)
    time.sleep(0.15)


def focus(hwnd):
    user32.ShowWindow(hwnd, 9)  # SW_RESTORE
    user32.SetForegroundWindow(hwnd)
    time.sleep(0.8)


def set_title(hwnd, text):
    user32.SetWindowTextW(hwnd, text)
    print("TITLE_SET=" + text)


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    cmd = sys.argv[1].lower()
    if cmd == "focus":
        focus(int(sys.argv[2], 16) if sys.argv[2].lower().startswith("0x") else int(sys.argv[2]))
        print("FOCUS_OK")
    elif cmd == "title":
        hwnd = int(sys.argv[2], 16) if sys.argv[2].lower().startswith("0x") else int(sys.argv[2])
        set_title(hwnd, " ".join(sys.argv[3:]))
    elif cmd == "hotkey":
        keys = [k.lower() for k in sys.argv[2:]]
        for k in keys:
            if k not in VK:
                raise SystemExit("unknown key: " + k)
        press_combo(keys)
        print("HOTKEY_SENT=" + "+".join(keys))
    else:
        raise SystemExit("unknown command: " + cmd)


if __name__ == "__main__":
    main()
