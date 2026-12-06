r"""quality_capture.py -- window-guarded host/guest capture for the M5 quality stage.

Why this exists (and why shot.py is not enough):
  * shot.py picks the *largest* window whose title contains "MuMu" -- that is the MuMu
    manager window when it is open (observed 2026-12-05 14:27), not the game.
  * This script resolves the real render surface through MuMuManager's JSON
    (`render_wnd` / `main_wnd`) and/or the `MuMuNxDevice` / `nemuwin` child windows,
    asserts the surface is exactly 1950x1098 (the resolution contract), captures the
    *post-ReShade* frame with PrintWindow(PW_RENDERFULLCONTENT), and also saves the
    guest frame through `adb exec-out screencap -p` (binary through a pipe; never
    through PowerShell redirection, which UTF-16-mangles it).

Usage (needs numpy + Pillow; run from the workspace root, or set DLSS5_WORKSPACE /
MUMU_ROOT / MUMU_MANAGER / MUMU_ADB / DLSS5_ADB_SERIAL / DLSS5_TMP_DIR):
  python tools\\quality_capture.py --check
  python tools\\quality_capture.py -Label A2_before_still -Scenario still `
      -OutDir evidence\\m5_quality\\trials\\A2\\before -Burst 2 -Interval 0.5
  python tools\\quality_capture.py -Label A1_debug -Scenario debug -NoGuest

Output: PNG (default) or JPEG per frame, `<label>_<n>.png` for the render surface,
`<label>_top.png` for the top-level window (first frame), `guest_<label>.png`,
`<label>_meta.json` with geometry/statistics. Exit 0 ok, 2 window guard failed, 3 capture failed.
"""

import argparse
import ctypes as C
import json
import os
import struct
import subprocess
import sys
import time
from ctypes import wintypes as W

import numpy as np
from PIL import Image

# MuMu install layout: MuMuManager.exe / adb.exe live in <MuMu root>\nx_main.
# Override with MUMU_ROOT (install root) or the explicit MUMU_MANAGER / MUMU_ADB paths.
_PROGRAM_FILES = os.environ.get("ProgramFiles", "")
MUMU_ROOT = os.environ.get("MUMU_ROOT") or (
    os.path.join(_PROGRAM_FILES, "MuMuVMMVbox") if _PROGRAM_FILES else "MuMuVMMVbox")
DEFAULT_MUMU = os.environ.get("MUMU_MANAGER") or os.path.join(MUMU_ROOT, "nx_main", "MuMuManager.exe")
DEFAULT_ADB = os.environ.get("MUMU_ADB") or os.path.join(MUMU_ROOT, "nx_main", "adb.exe")
DEFAULT_EXPECTED = "1950x1098"
DEFAULT_OUTDIR = os.environ.get("DLSS5_TMP_DIR") or os.path.join(
    os.environ.get("DLSS5_WORKSPACE") or os.getcwd(), "_stage", "tmp")
DEFAULT_ADB_SERIAL = os.environ.get("DLSS5_ADB_SERIAL", "127.0.0.1:16416")

user32 = C.WinDLL("user32", use_last_error=True)
gdi32 = C.WinDLL("gdi32", use_last_error=True)

try:
    user32.SetProcessDpiAwarenessContext(C.c_void_p(-4))
except Exception:
    try:
        user32.SetProcessDPIAware()
    except Exception:
        pass

user32.GetWindowDC.restype = C.c_void_p
user32.GetWindowDC.argtypes = [W.HWND]
user32.ReleaseDC.argtypes = [W.HWND, C.c_void_p]
user32.ReleaseDC.restype = C.c_int
user32.GetClientRect.argtypes = [W.HWND, C.POINTER(W.RECT)]
gdi32.CreateCompatibleDC.restype = C.c_void_p
gdi32.CreateCompatibleDC.argtypes = [C.c_void_p]
gdi32.CreateCompatibleBitmap.restype = C.c_void_p
gdi32.CreateCompatibleBitmap.argtypes = [C.c_void_p, C.c_int, C.c_int]
gdi32.SelectObject.restype = C.c_void_p
gdi32.SelectObject.argtypes = [C.c_void_p, C.c_void_p]
gdi32.DeleteObject.argtypes = [C.c_void_p]
gdi32.DeleteDC.argtypes = [C.c_void_p]
user32.PrintWindow.argtypes = [W.HWND, C.c_void_p, C.c_uint]
gdi32.BitBlt.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_int, C.c_int, C.c_void_p, C.c_int, C.c_int, C.c_uint]
gdi32.GetDIBits.argtypes = [C.c_void_p, C.c_void_p, C.c_uint, C.c_uint, C.c_void_p, C.c_void_p, C.c_uint]


class BITMAPINFOHEADER(C.Structure):
    _fields_ = [("biSize", C.c_uint32), ("biWidth", C.c_int32), ("biHeight", C.c_int32),
                ("biPlanes", C.c_uint16), ("biBitCount", C.c_uint16), ("biCompression", C.c_uint32),
                ("biSizeImage", C.c_uint32), ("biXPelsPerMeter", C.c_int32), ("biYPelsPerMeter", C.c_int32),
                ("biClrUsed", C.c_uint32), ("biClrImportant", C.c_uint32)]


class BITMAPINFO(C.Structure):
    _fields_ = [("bmiHeader", BITMAPINFOHEADER), ("bmiColors", C.c_uint32 * 3)]


def win_rect(hwnd):
    r = W.RECT()
    user32.GetWindowRect(hwnd, C.byref(r))
    return r.left, r.top, r.right - r.left, r.bottom - r.top


def win_class(hwnd):
    b = C.create_unicode_buffer(256)
    user32.GetClassNameW(hwnd, b, 256)
    return b.value


def win_title(hwnd):
    n = user32.GetWindowTextLengthW(hwnd)
    b = C.create_unicode_buffer(n + 1)
    user32.GetWindowTextW(hwnd, b, n + 1)
    return b.value


def iter_windows(parent=None):
    out = []

    @C.WINFUNCTYPE(C.c_bool, W.HWND, W.LPARAM)
    def cb(hwnd, lparam):
        out.append(hwnd)
        return True

    if parent is None:
        user32.EnumWindows(cb, 0)
    else:
        user32.EnumChildWindows(parent, cb, 0)
    return out


def mumu_info(manager, index):
    try:
        r = subprocess.run([manager, "info", "-v", str(index)], capture_output=True, timeout=30)
    except Exception as e:
        return {"error": "spawn: %s" % e}
    if r.returncode != 0:
        return {"error": "exit %d: %s" % (r.returncode, r.stderr.decode("utf-8", "replace")[:200])}
    try:
        txt = r.stdout.decode("utf-8-sig", "replace")
        return json.loads(txt)
    except Exception as e:
        return {"error": "json: %s" % e}


def hex_int(s):
    if not s:
        return 0
    try:
        return int(str(s), 16)
    except Exception:
        return 0


def resolve_windows(mgr, index):
    """Return (info, main_hwnd, render_hwnd, surface_rect, top_rect, notes)."""
    notes = []
    info = mumu_info(mgr, index) if mgr else {"error": "no manager"}
    main_hwnd = hex_int(info.get("main_wnd"))
    render_hwnd = hex_int(info.get("render_wnd"))
    if not main_hwnd or not render_hwnd:
        notes.append("MuMuManager info lacks handles; falling back to enumeration")
        for top in iter_windows():
            if not user32.IsWindowVisible(top):
                continue
            kids = [k for k in iter_windows(top)
                    if win_class(k) in ("nemuwin", "MuMuNxDevice") or win_title(k) == "MuMuNxDevice"]
            if kids:
                main_hwnd = top
                render_hwnd = kids[0]
                break
    if not main_hwnd:
        return info, 0, 0, None, None, notes + ["no MuMu window found"]
    if not render_hwnd:
        kids = [k for k in iter_windows(main_hwnd)
                if win_class(k) in ("nemuwin", "MuMuNxDevice") or win_title(k) == "MuMuNxDevice"]
        render_hwnd = kids[0] if kids else main_hwnd
        notes.append("render window from child enumeration")
    surface = win_rect(render_hwnd)
    top = win_rect(main_hwnd)
    iconic = bool(user32.IsIconic(main_hwnd))
    notes.append("surface class=%s title=%r" % (win_class(render_hwnd), win_title(render_hwnd)))
    notes.append("main class=%s title=%r" % (win_class(main_hwnd), win_title(main_hwnd)))
    return info, main_hwnd, render_hwnd, surface, top, notes


def capture(hwnd):
    """PrintWindow(PW_RENDERFULLCONTENT) with a BitBlt fallback; returns (w,h,used,arr)."""
    _, _, w, h = win_rect(hwnd)
    if w <= 0 or h <= 0:
        raise RuntimeError("bad window rect %dx%d" % (w, h))
    hdc = user32.GetWindowDC(hwnd)
    mdc = gdi32.CreateCompatibleDC(hdc)
    bmp = gdi32.CreateCompatibleBitmap(hdc, w, h)
    gdi32.SelectObject(mdc, bmp)
    ok = user32.PrintWindow(hwnd, mdc, 2)  # PW_RENDERFULLCONTENT
    used = "printwindow"
    if not ok:
        gdi32.BitBlt(mdc, 0, 0, w, h, hdc, 0, 0, 0x00CC0020)
        used = "bitblt"
    bi = BITMAPINFO()
    bi.bmiHeader.biSize = C.sizeof(BITMAPINFOHEADER)
    bi.bmiHeader.biWidth = w
    bi.bmiHeader.biHeight = -h
    bi.bmiHeader.biPlanes = 1
    bi.bmiHeader.biBitCount = 32
    bi.bmiHeader.biCompression = 0
    buf = C.create_string_buffer(w * h * 4)
    gdi32.GetDIBits(mdc, bmp, 0, h, buf, C.byref(bi), 0)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(mdc)
    user32.ReleaseDC(hwnd, hdc)
    arr = np.frombuffer(buf.raw, dtype=np.uint8).reshape(h, w, 4)[:, :, :3][:, :, ::-1]  # BGRA -> RGB
    return w, h, used, arr.copy()


def basic_stats(arr):
    return {
        "mean": round(float(arr.mean()), 2),
        "std": round(float(arr.std()), 2),
        "max": int(arr.max()),
        "min": int(arr.min()),
    }


def laplacian_var(arr, mask_rect=None):
    g = arr.astype(np.float32).mean(axis=2)
    if mask_rect:
        x, y, w, h = mask_rect
        g[y:y + h, x:x + w] = g.mean()
    lap = (-4.0 * g[1:-1, 1:-1] + g[:-2, 1:-1] + g[2:, 1:-1] + g[1:-1, :-2] + g[1:-1, 2:])
    return round(float(lap.var()), 2)


def diff_stats(a, b, mask_rect=None):
    d = np.abs(a.astype(np.int16) - b.astype(np.int16)).mean(axis=2)
    if mask_rect:
        x, y, w, h = mask_rect
        d[y:y + h, x:x + w] = 0.0
    return {
        "mean_abs": round(float(d.mean()), 3),
        "p95": round(float(np.percentile(d, 95)), 3),
        "changed_pct": round(float(100.0 * np.count_nonzero(d > 4) / d.size), 3),
    }


def adb_devices(adb):
    try:
        r = subprocess.run([adb, "devices"], capture_output=True, timeout=20)
        out = r.stdout.decode("utf-8", "replace")
    except Exception:
        return []
    devs = []
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            devs.append(parts[0])
    return devs


def guest_capture(adb, serial, path, timeout=40):
    serials = [serial] if serial else []
    serials += [d for d in adb_devices(adb) if d not in serials]
    last = ""
    for s in serials:
        try:
            r = subprocess.run([adb, "-s", s, "exec-out", "screencap", "-p"],
                               capture_output=True, timeout=timeout)
        except Exception as e:
            last = "spawn: %s" % e
            continue
        data = r.stdout
        if r.returncode == 0 and data[:8] == b"\x89PNG\r\n\x1a\n":
            with open(path, "wb") as f:
                f.write(data)
            try:
                with Image.open(path) as im:
                    size = im.size
            except Exception:
                size = (0, 0)
            return {"ok": True, "serial": s, "bytes": len(data), "size": "%dx%d" % size}
        last = "rc=%d bytes=%d err=%s" % (r.returncode, len(data), r.stderr.decode("utf-8", "replace")[:160])
    return {"ok": False, "error": last, "tried": serials}


def top_activity(adb, serial):
    serials = [serial] if serial else adb_devices(adb)
    for s in serials:
        try:
            r = subprocess.run([adb, "-s", s, "shell", "dumpsys", "activity", "activities"],
                               capture_output=True, timeout=40)
            txt = r.stdout.decode("utf-8", "replace")
            for line in txt.splitlines():
                if "topResumedActivity" in line:
                    return line.strip()[:200]
        except Exception:
            continue
    return ""


def parse_expected(s):
    try:
        w, h = s.lower().split("x")
        return int(w), int(h)
    except Exception:
        return 1950, 1098


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="only validate window/surface, no capture")
    ap.add_argument("-Label", default="shot")
    ap.add_argument("-Scenario", default="still")
    ap.add_argument("-OutDir", default=DEFAULT_OUTDIR)
    ap.add_argument("-Expected", default=DEFAULT_EXPECTED)
    ap.add_argument("-Burst", type=int, default=1)
    ap.add_argument("-Interval", type=float, default=0.6)
    ap.add_argument("-Format", choices=["png", "jpg"], default="png")
    ap.add_argument("-Quality", type=int, default=95)
    ap.add_argument("-NoGuest", action="store_true")
    ap.add_argument("-NoTop", action="store_true")
    ap.add_argument("-AllowResize", action="store_true", help="accept a surface other than -Expected")
    ap.add_argument("-NoMetrics", action="store_true")
    ap.add_argument("-MumuManager", default=DEFAULT_MUMU)
    ap.add_argument("-Index", default="1")
    ap.add_argument("-Adb", default=DEFAULT_ADB)
    ap.add_argument("-AdbSerial", default=DEFAULT_ADB_SERIAL)
    args = ap.parse_args(argv)

    expected = parse_expected(args.Expected)
    info, main_hwnd, render_hwnd, surface, top, notes = resolve_windows(args.MumuManager, args.Index)
    if not render_hwnd:
        print("FAIL: MuMu render window not found")
        return 2
    sw, sh = surface[2], surface[3]
    iconic = bool(user32.IsIconic(main_hwnd)) if main_hwnd else False
    print("MUMU_PID=%s STATE=%s" % (info.get("pid"), info.get("player_state")))
    print("TOP=%dx%d SURFACE=%dx%d ICONIC=%d RENDER_HWND=0x%X MAIN_HWND=0x%X"
          % (top[2], top[3], sw, sh, int(iconic), render_hwnd, main_hwnd))
    for n in notes:
        print("NOTE:", n)

    if args.check:
        if iconic:
            print("SURFACE_OK=0 REASON=minimized")
            return 2
        if not args.AllowResize and (sw, sh) != expected:
            print("SURFACE_OK=0 REASON=expected %dx%d got %dx%d" % (expected[0], expected[1], sw, sh))
            return 2
        print("SURFACE_OK=1")
        return 0

    if iconic:
        print("FAIL: window is minimized; restore it before capturing")
        return 2
    if not args.AllowResize and (sw, sh) != expected:
        print("FAIL: surface %dx%d != contract %dx%d (do not maximize; restore the window)"
              % (sw, sh, expected[0], expected[1]))
        return 2

    outdir = args.OutDir
    os.makedirs(outdir, exist_ok=True)
    osd_mask = (max(0, sw - 400), 0, min(400, sw), min(100, sh)) if sw > 400 else None
    ext = "png" if args.Format == "png" else "jpg"
    save_kw = {"quality": args.Quality} if ext == "jpg" else {}

    frames = []
    stats = []
    used_modes = []
    top_saved = ""
    for i in range(max(1, args.Burst)):
        w, h, used, arr = capture(render_hwnd)
        used_modes.append(used)
        stats.append(basic_stats(arr))
        if not args.NoMetrics:
            stats[-1]["lap_var"] = laplacian_var(arr, osd_mask)
        p = os.path.join(outdir, "%s_%d.%s" % (args.Label, i + 1, ext))
        Image.fromarray(arr).save(p, **save_kw)
        frames.append((p, arr))
        if i == 0 and not args.NoTop and main_hwnd:
            try:
                tw, th, tused, tarr = capture(main_hwnd)
                tp = os.path.join(outdir, "%s_top.%s" % (args.Label, ext))
                Image.fromarray(tarr).save(tp, **save_kw)
                top_saved = tp
            except Exception as e:
                print("WARN: top capture failed:", e)
        if i + 1 < max(1, args.Burst):
            time.sleep(args.Interval)

    metrics = {"frames": [s for s in stats], "used": used_modes}
    if len(frames) > 1 and not args.NoMetrics:
        diffs = []
        for a, b in zip(frames, frames[1:]):
            diffs.append(diff_stats(a[1], b[1], osd_mask))
        metrics["static_diff"] = diffs

    guest = {}
    if not args.NoGuest:
        gp = os.path.join(outdir, "guest_%s.png" % args.Label)
        guest = guest_capture(args.Adb, args.AdbSerial, gp)
        guest["path"] = gp
        if guest.get("ok"):
            print("GUEST_OK=%s SIZE=%s PATH=%s" % (guest.get("serial"), guest.get("size"), gp))
        else:
            print("GUEST_FAIL=%s" % guest.get("error"))

    meta = {
        "ts": time.strftime("%Y-%m-%dT%H:%M:%S"),
        "label": args.Label,
        "scenario": args.Scenario,
        "expected": args.Expected,
        "top": {"rect": top, "hwnd": "0x%X" % main_hwnd},
        "surface": {"rect": surface, "hwnd": "0x%X" % render_hwnd},
        "iconic": iconic,
        "mumu": info,
        "frames": frames[0][0] if frames else "",
        "top_shot": top_saved,
        "guest": guest,
        "metrics": metrics,
    }
    mp = os.path.join(outdir, "%s_meta.json" % args.Label)
    with open(mp, "w", encoding="utf-8") as f:
        json.dump(meta, f, ensure_ascii=False, indent=2)

    print("SAVED=%d FORMAT=%s DIR=%s" % (len(frames), ext, outdir))
    for s in stats:
        print("STATS mean=%(mean)s std=%(std)s max=%(max)s lap_var=%(lap_var)s" % {
            "mean": s["mean"], "std": s["std"], "max": s["max"], "lap_var": s.get("lap_var", -1)})
    if "static_diff" in metrics:
        m = metrics["static_diff"][-1]
        print("STATIC_DIFF mean_abs=%(mean_abs)s p95=%(p95)s changed_pct=%(changed_pct)s" % m)
    print("META=%s" % mp)
    if stats and stats[0]["std"] < 3.0 and stats[0]["mean"] < 8.0:
        print("WARN: frame looks black (std<3, mean<8)")
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
