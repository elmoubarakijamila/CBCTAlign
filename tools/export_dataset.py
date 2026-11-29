#!/usr/bin/env python3
"""Write an anonymized copy of one CBCTAlign case (revision, Reviewer 1 point 12).

Volumes and masks are rebuilt from their voxel data and geometry only (origin,
spacing, direction), so no header text of the source files is copied. Landmark
files keep only labels and positions (LPS). The surgical ROI keeps only its box.
Every output name uses the case label (e.g. CASE1_T0.nii.gz). The script stops
if a --forbid string (e.g. the patient name) appears in any output name or text.

Layout (matches the CBCTAlign default folders when CBCTALIGN_DATA_DIR=<out>):
  <out>/<CASE>/nifti/<CASE>_T<i>.nii.gz
  <out>/<CASE>/nifti/<CASE>_T<i>_lm_Pred_U.mrk.json
  <out>/<CASE>/<CASE>_T0_stable_region.nii.gz        (--stable-mask)
  <out>/<CASE>/<CASE>_surgical_roi.json               (--roi-json)
  <out>/SHA256SUMS.txt

Requirements: pip install SimpleITK numpy
"""
import argparse
import hashlib
import json
import os

import numpy as np
import SimpleITK as sitk


def read_landmarks(path):
    with open(path, encoding="utf-8") as f:
        d = json.load(f)
    out = {}
    for m in d.get("markups", []):
        ras = str(m.get("coordinateSystem", "LPS")).upper() == "RAS"
        for cp in m.get("controlPoints", []):
            p = np.array(cp["position"], dtype=float)
            if ras:
                p[0], p[1] = -p[0], -p[1]
            out[cp["label"]] = p
    return out


def write_landmarks(path, points):
    cps = [{"id": str(i + 1), "label": k, "position": [float(v) for v in p],
            "positionStatus": "defined"} for i, (k, p) in enumerate(points.items())]
    d = {"@schema": "https://raw.githubusercontent.com/slicer/slicer/master/Modules/"
                    "Loadable/Markups/Resources/Schema/markups-schema-v1.0.3.json#",
         "markups": [{"type": "Fiducial", "coordinateSystem": "LPS", "controlPoints": cps}]}
    with open(path, "w", encoding="utf-8") as f:
        json.dump(d, f, indent=2)


def clean_copy(src, dst):
    img = sitk.ReadImage(src)
    out = sitk.GetImageFromArray(sitk.GetArrayFromImage(img))
    out.SetOrigin(img.GetOrigin())
    out.SetSpacing(img.GetSpacing())
    out.SetDirection(img.GetDirection())
    sitk.WriteImage(out, dst, useCompression=True)
    sz, sp = img.GetSize(), img.GetSpacing()
    return f"{sz[0]}x{sz[1]}x{sz[2]} voxels, spacing {sp[0]:.3f} mm"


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


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--case", required=True, help="label used in every output name, e.g. CASE1")
    ap.add_argument("--out", required=True, help="output folder (keep it outside the git repository)")
    ap.add_argument("--volumes", nargs="+", required=True, help="T0, T1, ... in order")
    ap.add_argument("--landmarks", nargs="+", help="one landmark file per volume, same order")
    ap.add_argument("--stable-mask", help="T0 stable-region mask")
    ap.add_argument("--roi-json", help="stable-region report containing roi_min/max_lps_mm")
    ap.add_argument("--forbid", nargs="+", default=[], help="strings that must not appear")
    a = ap.parse_args()
    if a.landmarks and len(a.landmarks) != len(a.volumes):
        raise SystemExit("give one landmark file per volume")

    case_dir = os.path.join(a.out, a.case)
    nifti = os.path.join(case_dir, "nifti")
    os.makedirs(nifti, exist_ok=True)
    written = []
    for i, src in enumerate(a.volumes):
        dst = os.path.join(nifti, f"{a.case}_T{i}.nii.gz")
        print(f"[EXPORT] T{i}: {clean_copy(src, dst)}")
        written.append(dst)
        if a.landmarks:
            pts = read_landmarks(a.landmarks[i])
            dl = os.path.join(nifti, f"{a.case}_T{i}_lm_Pred_U.mrk.json")
            write_landmarks(dl, pts)
            print(f"[EXPORT] T{i} landmarks: {', '.join(sorted(pts))}")
            written.append(dl)
    if a.stable_mask:
        dst = os.path.join(case_dir, f"{a.case}_T0_stable_region.nii.gz")
        clean_copy(a.stable_mask, dst)
        written.append(dst)
    if a.roi_json:
        with open(a.roi_json, encoding="utf-8") as f:
            d = json.load(f)
        roi = {"roi_min_lps_mm": find_key(d, "roi_min_lps_mm"),
               "roi_max_lps_mm": find_key(d, "roi_max_lps_mm"),
               "description": "bounding box of the declared surgical site on the T0 grid"}
        if roi["roi_min_lps_mm"] is None:
            raise SystemExit(f"{a.roi_json}: no roi_min_lps_mm")
        dst = os.path.join(case_dir, f"{a.case}_surgical_roi.json")
        with open(dst, "w", encoding="utf-8") as f:
            json.dump(roi, f, indent=2)
        written.append(dst)

    bad = []
    for p in written:
        low = os.path.relpath(p, a.out).lower()
        text = ""
        if p.endswith(".json"):
            text = open(p, encoding="utf-8").read().lower()
        for s in a.forbid:
            if s.lower() in low or s.lower() in text:
                bad.append(f"{p}: contains '{s}'")
    if bad:
        print("\n".join(bad))
        raise SystemExit("[EXPORT] forbidden string found: do not publish this folder")

    with open(os.path.join(a.out, "SHA256SUMS.txt"), "w", encoding="utf-8") as f:
        for p in written:
            f.write(f"{sha256(p)}  {os.path.relpath(p, a.out)}\n")
    print(f"[EXPORT] {len(written)} files written to {a.out} (checksums in SHA256SUMS.txt)")


if __name__ == "__main__":
    main()
