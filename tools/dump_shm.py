"""Dump the live DLSS5 depth shared memory slot to PNG (proof for M2 bridge)."""
import ctypes as C
import struct
import sys
import numpy as np
from PIL import Image

SHM_NAME = "Local\\DLSS5DepthShim"
HEADER = 4096
SLOT_MAX = 1920 * 1080 * 4

k32 = C.WinDLL("kernel32", use_last_error=True)
k32.OpenFileMappingW.restype = C.c_void_p
k32.OpenFileMappingW.argtypes = [C.c_uint32, C.c_int, C.c_wchar_p]
k32.MapViewOfFile.restype = C.c_void_p
k32.MapViewOfFile.argtypes = [C.c_void_p, C.c_uint32, C.c_uint32, C.c_uint32, C.c_size_t]
k32.UnmapViewOfFile.argtypes = [C.c_void_p]
k32.CloseHandle.argtypes = [C.c_void_p]

FILE_MAP_READ = 0x0004
h = k32.OpenFileMappingW(FILE_MAP_READ, 0, SHM_NAME)
if not h:
    print("OpenFileMapping failed err=%d" % C.get_last_error())
    sys.exit(1)
base = k32.MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0)
if not base:
    print("MapViewOfFile failed err=%d" % C.get_last_error())
    sys.exit(1)

hdr = C.string_at(base, 4096)
frame, ready, slot, w, hgt, fmt, reversed_, flip_y, nbytes = struct.unpack_from("<iiiIIIIII", hdr, 0)
print("header: frame=%d ready=%d slot=%d %dx%d fmt=%d reversed=%d flip_y=%d bytes=%d"
      % (frame, ready, slot, w, hgt, fmt, reversed_, flip_y, nbytes))
if not ready or w == 0 or hgt == 0:
    print("shm not ready")
    sys.exit(2)

slot %= 2
raw = C.string_at(base + HEADER + slot * SLOT_MAX, w * hgt * 4)
arr = np.frombuffer(raw, dtype=np.float32).reshape(hgt, w)
print("depth: min=%.6f max=%.6f mean=%.6f variance=%.6e none_zero=%.1f%%"
      % (arr.min(), arr.max(), arr.mean(), arr.var(), 100.0 * np.count_nonzero(arr) / arr.size))

out = sys.argv[1] if len(sys.argv) > 1 else "shm_depth.png"
mn, mx = float(arr.min()), float(arr.max())
norm = (arr - mn) / (mx - mn) if mx > mn else np.zeros_like(arr)
img = (np.clip(norm, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)
Image.fromarray(img, mode="L").save(out)
print("wrote", out)

k32.UnmapViewOfFile(base)
k32.CloseHandle(h)
