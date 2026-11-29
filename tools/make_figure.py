#!/usr/bin/env python3
"""Colour-fusion figure of registered CBCT pairs (revision, Reviewer 1).

Baseline in magenta, registered follow-up in green: structures present in both
images appear grey to white. One row per follow-up, three columns (axial,
coronal, sagittal) through one point, by default the centre of the surgical
ROI. Optional overlays: outline of the stable-region mask (yellow) and the ROI
box (cyan). No file or patient name is written on the figure.

Requirements: pip install SimpleITK numpy matplotlib
"""
import argparse
import json

import numpy as np
import SimpleITK as sitk

DEFAULT_PIXEL = -1000.0


def find_key(obj, key):
    if isinstance(obj, dict):
        if key in obj:
            return obj[key]
        obj = list(obj.values())
    if isinstance(obj, list):
        for v in obj:
            r = find_key(v, key)
            if r is not None:
                return r
    return None


def lps(img):
    return sitk.DICOMOrient(img, "LPS")


def on_grid(img, ref, nearest=False):
    return sitk.Resample(img, ref, sitk.Transform(),
                         sitk.sitkNearestNeighbor if nearest else sitk.sitkLinear,
                         0 if nearest else DEFAULT_PIXEL, img.GetPixelID())


def planes(arr, k, h, fill):
    """Axial, coronal, sagittal planes of arr[z, y, x] through index k (x, y, z),
    (2h+1) x (2h+1) pixels, filled with `fill` outside the volume; superior is
    displayed at the top. Only the three planes are copied (low memory)."""
    n = 2 * h + 1

    def win(length, c):
        a = c - h
        s0, s1 = max(a, 0), min(c + h + 1, length)
        return slice(s0, s1), slice(s0 - a, s1 - a)

    (xs, xd), (ys, yd), (zs, zd) = (win(arr.shape[2], k[0]), win(arr.shape[1], k[1]),
                                    win(arr.shape[0], k[2]))
    ax, co, sa = (np.full((n, n), fill, arr.dtype) for _ in range(3))
    ax[yd, xd] = arr[k[2], ys, xs]
    co[zd, xd] = arr[zs, k[1], xs]
    sa[zd, yd] = arr[zs, ys, k[0]]
    return [ax, np.flipud(co), np.flipud(sa)]


def outline(m):
    m = m.astype(bool)
    inner = m.copy()
    inner[1:-1, 1:-1] = (m[1:-1, 1:-1] & m[:-2, 1:-1] & m[2:, 1:-1]
                         & m[1:-1, :-2] & m[1:-1, 2:])
    inner[0, :] = inner[-1, :] = inner[:, 0] = inner[:, -1] = False
    return m & ~inner


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--fixed", required=True, help="baseline on the processing grid")
    ap.add_argument("--moving", nargs="+", required=True, help="registered follow-ups (same grid)")
    ap.add_argument("--labels", nargs="+", help="row labels, default T0->T1, T0->T2, ...")
    ap.add_argument("--roi-json", help="json with roi_min_lps_mm / roi_max_lps_mm")
    ap.add_argument("--center", nargs=3, type=float, help="point (LPS mm); default ROI centre")
    ap.add_argument("--mask", help="stable-region mask to outline")
    ap.add_argument("--half-mm", type=float, default=40.0, help="half width of the view")
    ap.add_argument("--out", required=True)
    ap.add_argument("--dpi", type=int, default=300)
    a = ap.parse_args()

    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fixed = lps(sitk.ReadImage(a.fixed, sitk.sitkFloat32))
    roi = None
    if a.roi_json:
        d = json.load(open(a.roi_json, encoding="utf-8"))
        pmin, pmax = find_key(d, "roi_min_lps_mm"), find_key(d, "roi_max_lps_mm")
        if pmin is not None and pmax is not None:
            roi = (np.array(pmin, float), np.array(pmax, float))
    if a.center:
        c = np.array(a.center, float)
    elif roi is not None:
        c = (roi[0] + roi[1]) / 2.0
    else:
        raise SystemExit("give --center or --roi-json")

    size = np.array(fixed.GetSize())
    sp = float(fixed.GetSpacing()[0])
    k = np.clip(np.rint(fixed.TransformPhysicalPointToContinuousIndex(c.tolist())).astype(int),
                0, size - 1)
    h = int(round(a.half_mm / sp))
    lo = k - h                                               # crop origin (index)
    kc = np.array([h, h, h])                                 # index inside the crop

    f = sitk.GetArrayFromImage(fixed)
    valid = f > DEFAULT_PIXEL + 0.5
    vmin, vmax = np.percentile(f[valid], [1.0, 99.5])
    norm = lambda x: np.clip((x - vmin) / (vmax - vmin), 0.0, 1.0)

    fp = planes(f, k, h, DEFAULT_PIXEL)
    mask_planes = None
    if a.mask:
        m = sitk.GetArrayFromImage(on_grid(lps(sitk.ReadImage(a.mask)), fixed, nearest=True)) > 0
        mask_planes = [outline(p) for p in planes(m, k, h, False)]
        del m

    def roi_rect(col):
        """ROI box in display coordinates (x0, y0, w, h) for column col, or None."""
        if roi is None:
            return None
        i0 = np.array(fixed.TransformPhysicalPointToContinuousIndex(roi[0].tolist()))
        i1 = np.array(fixed.TransformPhysicalPointToContinuousIndex(roi[1].tolist()))
        a0, a1 = np.minimum(i0, i1) - lo, np.maximum(i0, i1) - lo
        nz = 2 * h + 1
        if col == 0:
            if not (a0[2] <= kc[2] <= a1[2]):
                return None
            return a0[0], a0[1], a1[0] - a0[0], a1[1] - a0[1]
        if col == 1:
            if not (a0[1] <= kc[1] <= a1[1]):
                return None
            return a0[0], nz - 1 - a1[2], a1[0] - a0[0], a1[2] - a0[2]
        if not (a0[0] <= kc[0] <= a1[0]):
            return None
        return a0[1], nz - 1 - a1[2], a1[1] - a0[1], a1[2] - a0[2]

    labels = a.labels or [f"T0\u2192T{i + 1}" for i in range(len(a.moving))]
    cols = ["Axial", "Coronal", "Sagittal"]
    fig, axes = plt.subplots(len(a.moving), 3, figsize=(7.2, 2.5 * len(a.moving)),
                             squeeze=False)
    for r, path in enumerate(a.moving):
        mv = sitk.GetArrayFromImage(on_grid(lps(sitk.ReadImage(path, sitk.sitkFloat32)), fixed))
        mp = planes(mv, k, h, DEFAULT_PIXEL)
        del mv
        for col in range(3):
            F, M = norm(fp[col]), norm(mp[col])
            F[fp[col] <= DEFAULT_PIXEL + 0.5] = 0.0
            M[mp[col] <= DEFAULT_PIXEL + 0.5] = 0.0          # outside the follow-up FOV
            rgb = np.stack([F, M, F], axis=-1)
            if mask_planes is not None:
                rgb[mask_planes[col]] = [1.0, 0.85, 0.0]
            ax = axes[r][col]
            ax.imshow(rgb, interpolation="nearest")
            rect = roi_rect(col)
            if rect is not None:
                ax.add_patch(plt.Rectangle((rect[0], rect[1]), rect[2], rect[3],
                                           fill=False, edgecolor="cyan", linewidth=0.8))
            ax.set_xticks([])
            ax.set_yticks([])
            if r == 0:
                ax.set_title(cols[col], fontsize=9)
            if col == 0:
                ax.set_ylabel(labels[r], fontsize=9)
    fig.tight_layout(pad=0.3)
    fig.savefig(a.out, dpi=a.dpi)
    print(f"[FIGURE] {a.out}: centre (LPS mm) = {np.round(c, 1).tolist()}, "
          f"view = {2 * a.half_mm:.0f} mm, window = [{vmin:.0f}, {vmax:.0f}]")


if __name__ == "__main__":
    main()
