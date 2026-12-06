r"""make_pair.py -- compose before/after screenshots into one side-by-side PNG for review.

Usage:
  python make_pair.py --before <dir> --after <dir> --label A2 --out <file.png>
                       [--width 975] [--crop x,y,w,h] [--zoom x,y,w,h]

Picks the first *.png in each dir (sorted). Each frame is downscaled to --width for the
side-by-side view; --crop takes a region of the ORIGINAL frames before downscaling
(coordinates in the 1950x1098 surface space); --zoom additionally writes a 2x crop pair.
"""
import argparse
import glob
import os

from PIL import Image, ImageDraw


def first_png(d):
    files = sorted(glob.glob(os.path.join(d, "*.png")))
    files = [f for f in files if not f.endswith("_top.png")]
    if not files:
        raise SystemExit("no png in %s" % d)
    return files[0]


def fit(img, width):
    w, h = img.size
    return img.resize((width, max(1, int(round(h * width / w)))), Image.LANCZOS)


def label(img, text):
    out = Image.new("RGB", (img.width, img.height + 22), (8, 8, 8))
    out.paste(img, (0, 22))
    ImageDraw.Draw(out).text((6, 5), text, fill=(255, 255, 255))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--before", required=True)
    ap.add_argument("--after", required=True)
    ap.add_argument("--label", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--width", type=int, default=975)
    ap.add_argument("--crop", default="")
    ap.add_argument("--zoom", default="")
    args = ap.parse_args()

    b = Image.open(first_png(args.before)).convert("RGB")
    a = Image.open(first_png(args.after)).convert("RGB")
    if args.crop:
        x, y, w, h = [int(v) for v in args.crop.split(",")]
        b = b.crop((x, y, x + w, y + h))
        a = a.crop((x, y, x + w, y + h))
    b, a = fit(b, args.width), fit(a, args.width)
    gap = 8
    pair = Image.new("RGB", (b.width + a.width + gap, max(b.height, a.height)), (8, 8, 8))
    pair.paste(label(b, "BEFORE"), (0, 0))
    pair.paste(label(a, "AFTER"), (b.width + gap, 0))
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    pair.save(args.out)
    print("PAIR=%s %dx%d" % (args.out, pair.width, pair.height))

    if args.zoom:
        x, y, w, h = [int(v) for v in args.zoom.split(",")]
        bz = Image.open(first_png(args.before)).convert("RGB").crop((x, y, x + w, y + h))
        az = Image.open(first_png(args.after)).convert("RGB").crop((x, y, x + w, y + h))
        zoom = Image.new("RGB", (bz.width * 2 + gap, bz.height), (8, 8, 8))
        zoom.paste(bz, (0, 0))
        zoom.paste(az, (bz.width + gap, 0))
        zpath = args.out.replace(".png", "_zoom.png")
        zoom.save(zpath)
        print("ZOOM=%s %dx%d" % (zpath, zoom.width, zoom.height))


if __name__ == "__main__":
    main()
