#!/usr/bin/env python3
"""Audit ALI-CBCT predictions: (1) undo the abs(origin) export error of
Environment.SavePredictedLandmarks, (2) distance of each landmark to the FOV faces.

usage: python ali_export_audit.py SCAN_GIVEN_TO_ALI.nii.gz PRED.mrk.json [PRED2.mrk.json ...]
SCAN must be the exact file ALI was run on (same origin). Reads the header only.
"""
import sys, json
import numpy as np
import SimpleITK as sitk

FINE_SP = 0.3            # ALI finest scale (spacing "[1,0.3]")
R_OBS = 64 * FINE_SP / 2 # half of the agent's 64^3 fine-scale view = 9.6 mm

def ali_fine_grid(scan):
    r = sitk.ImageFileReader(); r.SetFileName(scan); r.ReadImageInformation()
    size, sp = np.array(r.GetSize()), np.array(r.GetSpacing())
    out = (size * (sp / FINE_SP)).astype(int)                         # preprocess.py L136-137
    org = np.array(r.GetOrigin()) - (out * FINE_SP - size * sp) / 2.0  # preprocess.py L141-143
    img = sitk.Image([int(s) for s in out], sitk.sitkUInt8)
    img.SetSpacing([FINE_SP] * 3); img.SetOrigin(org.tolist()); img.SetDirection(r.GetDirection())
    img = sitk.DICOMOrient(img, "LPS")                                 # environment.py L72
    return np.array(img.GetOrigin()), np.array(img.GetSize()), r.GetDirection()

def main(scan, preds):
    o, n, d0 = ali_fine_grid(scan)
    print(f"scan            : {scan}")
    print(f"input direction : {np.round(np.array(d0).reshape(3,3),3).tolist()}")
    print(f"ALI fine grid   : size {n.tolist()} (x,y,z), LPS origin {np.round(o,3).tolist()}")
    bad = o > 0
    print("export          : " + ("EXACT (all origin components <= 0)" if not bad.any() else
          "SHIFTED by " + ", ".join(f"{-2*o[i]:+.2f} mm on {'xyz'[i]}" for i in range(3) if bad[i])))
    faces = (("R", "L"), ("A", "P"), ("I", "S"))
    for p in preds:
        cps = json.load(open(p))["markups"][0]["controlPoints"]
        print(f"\n{p}\n{'label':7s} {'ALI x,y,z':>24s} {'corrected x,y,z':>24s} {'err':>6s} {'d_face':>7s} face  flag")
        for cp in cps:
            ali = np.array(cp["position"], float)
            idx = (ali + np.abs(o)) / FINE_SP        # invert environment.py L135
            cor = o + idx * FINE_SP                  # identity direction after DICOMOrient
            lo, hi = idx * FINE_SP, (n - 1 - idx) * FINE_SP
            dm = np.minimum(lo, hi); ax = int(np.argmin(dm))
            face = faces[ax][0] if lo[ax] < hi[ax] else faces[ax][1]
            flag = "BORDER<9.6mm" if dm.min() < R_OBS else ""
            print(f"{cp['label']:7s} {np.array2string(ali,precision=1,separator=','):>24s} "
                  f"{np.array2string(cor,precision=1,separator=','):>24s} "
                  f"{np.linalg.norm(cor-ali):6.1f} {dm.min():7.1f}   {face}   {flag}")

if __name__ == "__main__":
    if len(sys.argv) < 3: sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2:])
