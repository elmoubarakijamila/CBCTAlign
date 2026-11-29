#!/usr/bin/env python3
"""CBCTAlign registration evaluation tools (revision, Reviewer 1 points 3-4).

Subcommands
  synth    Known-transformation experiment: builds follow-ups from the baseline
           with known rigid transforms (+ dental-FOV crop, + noise) and writes
           exact landmark files (ANS, PNS and 8 virtual points V1..V8).
  elastix  Comparison method: elastix default rigid registration (itk-elastix)
           after the same 0.3 mm preprocessing as CBCTAlign; reports the
           residual at every landmark present in both files.
  surface  Symmetric bone-surface distance between the baseline and a
           registered follow-up on the baseline grid, optionally inside a mask.
  mcagpc   MCAGPC recomputed per plane with other weights and dPmax values
           (sensitivity analysis, Reviewer 1 point 5).
  coverage FOV of every timepoint mapped onto the baseline grid: volume kept in
           the common support, extraction-window and surgical-ROI coverage
           (Reviewer 1 points 8-10).

Coordinates are LPS (mm). A transform maps baseline (fixed) points to
follow-up (moving) points, as in ITK/elastix. Residual at a landmark:
|| T(p_fixed) - p_moving ||. For synthetic data p_moving = T_true(p_fixed),
so this residual is the exact registration error at that point.

Requirements: pip install SimpleITK itk-elastix numpy
"""
import argparse
import csv
import json
import os
import time

import numpy as np
import SimpleITK as sitk

DEFAULT_PIXEL = -1000.0


# ---------------------------------------------------------------- landmarks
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


# ------------------------------------------------------------ preprocessing
def preprocess(img, spacing):
    """Same as CBCTAlign: cubic B-spline resampling to an isotropic grid
    (same origin and direction, size floored) then a 3x3x3 median filter."""
    img = sitk.Cast(img, sitk.sitkFloat32)
    sp = img.GetSpacing()
    size = [int(img.GetSize()[i] * sp[i] / spacing) for i in range(3)]
    out = sitk.Resample(img, size, sitk.Transform(), sitk.sitkBSpline,
                        img.GetOrigin(), [spacing] * 3, img.GetDirection(),
                        DEFAULT_PIXEL, sitk.sitkFloat32)
    return sitk.Median(out, [1, 1, 1])


def euler(center, angles_deg, translation):
    t = sitk.Euler3DTransform()
    t.SetCenter([float(c) for c in center])
    t.SetRotation(*[float(np.deg2rad(a)) for a in angles_deg])
    t.SetTranslation([float(v) for v in translation])
    return t


def residuals(transform, fixed_pts, moving_pts, offset=None):
    off = np.zeros(3) if offset is None else np.asarray(offset, dtype=float)
    rows = {}
    for k in fixed_pts:
        if k in moving_pts:
            q = np.array(transform.TransformPoint([float(v) for v in fixed_pts[k]])) + off
            rows[k] = float(np.linalg.norm(q - moving_pts[k]))
    return rows


# -------------------------------------------------------------------- synth
SYNTH_CASES = [  # angles (deg) about x, y, z; translation (mm); field of view
    ("T1", (3.0, -2.0, 4.0), (5.0, -8.0, 12.0), "dental"),
    ("T2", (-6.0, 5.0, -3.0), (-10.0, 15.0, 20.0), "dental"),
    ("T3", (8.0, -7.0, 6.0), (15.0, -20.0, 40.0), "full"),
]


def cmd_synth(a):
    os.makedirs(a.out, exist_ok=True)
    fixed = sitk.ReadImage(a.t0, sitk.sitkFloat32)
    lm = read_landmarks(a.t0_landmarks)
    if "ANS" not in lm or "PNS" not in lm:
        raise SystemExit("baseline landmark file must contain ANS and PNS")
    c = (lm["ANS"] + lm["PNS"]) / 2.0                  # rotation centre
    view = c + np.array([0.0, 0.0, -10.0])             # dental FOV centre (inferior)
    pts = {"ANS": lm["ANS"], "PNS": lm["PNS"]}
    k = 1
    for dx in (-20.0, 20.0):
        for dy in (-25.0, 25.0):
            for dz in (-15.0, 15.0):
                pts[f"V{k}"] = view + np.array([dx, dy, dz])
                k += 1
    write_landmarks(os.path.join(a.out, "synth_T0_lm.mrk.json"), pts)
    link = os.path.join(a.out, "synth_T0.nii.gz")     # baseline, same folder for the GUI
    if not os.path.lexists(link):
        os.symlink(os.path.abspath(a.t0), link)

    sp = fixed.GetSpacing()
    fsize = np.array(fixed.GetSize())
    fcenter = np.array(fixed.TransformContinuousIndexToPhysicalPoint(
        [(s - 1) / 2.0 for s in fsize]))
    direction = np.array(fixed.GetDirection()).reshape(3, 3)
    truth = []
    for name, ang, tr, fov in SYNTH_CASES:
        T = euler(c, ang, tr)                          # fixed -> moving
        if fov == "dental":
            size = np.array([int(round(83.0 / sp[0])), int(round(83.0 / sp[1])),
                             int(round(50.0 / sp[2]))])
            centre = np.array(T.TransformPoint(view.tolist()))
        else:
            size = fsize
            centre = np.array(T.TransformPoint(fcenter.tolist()))
        origin = centre - direction @ ((size - 1) / 2.0 * np.array(sp))
        moving = sitk.Resample(fixed, [int(s) for s in size], T.GetInverse(),
                               sitk.sitkLinear, origin.tolist(), sp,
                               fixed.GetDirection(), DEFAULT_PIXEL, sitk.sitkFloat32)
        moving = sitk.AdditiveGaussianNoise(moving, a.noise, 0.0, a.seed)
        vol = os.path.join(a.out, f"synth_{name}.nii.gz")
        sitk.WriteImage(sitk.Cast(moving, sitk.sitkFloat32), vol)
        write_landmarks(os.path.join(a.out, f"synth_{name}_lm.mrk.json"),
                        {kk: np.array(T.TransformPoint(p.tolist())) for kk, p in pts.items()})
        rot = float(np.rad2deg(np.linalg.norm(np.deg2rad(ang))))
        truth.append({"name": name, "angles_deg": ang, "translation_mm": tr,
                      "rotation_magnitude_deg": rot, "fov": fov,
                      "centre_lps_mm": c.tolist(), "noise_sd": a.noise})
        print(f"[SYNTH] {name}: rotation {ang} deg ({rot:.1f} deg), translation {tr} mm, "
              f"FOV {fov}, size {size.tolist()} -> {vol}")
    with open(os.path.join(a.out, "synth_truth.json"), "w") as f:
        json.dump(truth, f, indent=2)


# ------------------------------------------------------------------ elastix
def sitk_to_itk(img):
    import itk
    out = itk.image_view_from_array(sitk.GetArrayFromImage(img).astype(np.float32))
    out.SetSpacing(img.GetSpacing())
    out.SetOrigin(img.GetOrigin())
    out.SetDirection(itk.matrix_from_array(np.array(img.GetDirection()).reshape(3, 3)))
    return out


def elastix_rigid(fixed, moving, threads, init, logdir):
    import itk
    po = itk.ParameterObject.New()
    pm = po.GetDefaultParameterMap("rigid")
    if init == "ANS":                      # moving image already shifted by the ANS offset
        pm["AutomaticTransformInitialization"] = ["false"]
    else:
        pm["AutomaticTransformInitialization"] = ["true"]
        pm["AutomaticTransformInitializationMethod"] = [init]
    pm["DefaultPixelValue"] = [str(DEFAULT_PIXEL)]
    pm["WriteResultImage"] = ["false"]
    po.AddParameterMap(pm)
    os.makedirs(logdir, exist_ok=True)
    kw = {"parameter_object": po, "log_to_console": False, "log_to_file": True,
          "output_directory": logdir}
    if threads:
        kw["number_of_threads"] = threads
    _, tp = itk.elastix_registration_method(sitk_to_itk(fixed), sitk_to_itk(moving), **kw)
    n = tp.GetNumberOfParameterMaps() - 1
    p = [float(v) for v in tp.GetParameter(n, "TransformParameters")]
    c = [float(v) for v in tp.GetParameter(n, "CenterOfRotationPoint")]
    zyx = tp.GetParameter(n, "ComputeZYX") if "ComputeZYX" in tp.GetParameterMap(n) else ("false",)
    t = sitk.Euler3DTransform()
    t.SetCenter(c)
    t.SetComputeZYX(str(zyx[0]).lower() == "true")
    t.SetParameters(p)
    return t


def cmd_elastix(a):
    if len(a.moving) != len(a.moving_landmarks):
        raise SystemExit("give one landmark file per moving volume")
    os.makedirs(a.out, exist_ok=True)
    t0 = time.time()
    fixed = preprocess(sitk.ReadImage(a.fixed, sitk.sitkFloat32), a.spacing)
    print(f"[ELASTIX] fixed preprocessed in {time.time() - t0:.1f} s")
    fpts = read_landmarks(a.fixed_landmarks)
    rows = []
    names = a.names or [f"T{i}" for i in range(1, len(a.moving) + 1)]
    for name, mv, ml in zip(names, a.moving, a.moving_landmarks):
        moving = preprocess(sitk.ReadImage(mv, sitk.sitkFloat32), a.spacing)
        mpts = read_landmarks(ml)
        for init in a.init:
            t1 = time.time()
            offset = np.zeros(3)
            mov = moving
            if init == "ANS":                  # same ANS translation as CBCTAlign
                if "ANS" not in fpts or "ANS" not in mpts:
                    print(f"[ELASTIX] init=ANS pair=T0_{name}: ANS missing, skipped")
                    continue
                offset = mpts["ANS"] - fpts["ANS"]
                mov = sitk.Image(moving)
                mov.SetOrigin((np.array(moving.GetOrigin()) - offset).tolist())
            try:
                logdir = os.path.join(a.out, f"log_{init}_{name}")
                T = elastix_rigid(fixed, mov, a.threads, init, logdir)
            except RuntimeError:
                msg = "failed"
                logf = os.path.join(logdir, "elastix.log")
                if os.path.exists(logf):
                    for line in open(logf, errors="replace"):
                        if "Too many samples" in line:
                            msg = "failed: too many samples map outside the moving image"
                            break
                        if "Description:" in line:
                            msg = "failed: " + line.split("ERROR:")[-1].strip()[:90]
                            break
                rows.append({"init": init, "pair": f"T0_{name}", "landmark": "", "residual_mm": "",
                             "registration_s": f"{time.time() - t1:.1f}", "status": msg})
                print(f"[ELASTIX] init={init} pair=T0_{name} {msg}")
                continue
            dt = time.time() - t1
            for k, r in residuals(T, fpts, mpts, offset).items():
                rows.append({"init": init, "pair": f"T0_{name}", "landmark": k,
                             "residual_mm": f"{r:.6f}", "registration_s": f"{dt:.1f}",
                             "status": "ok"})
                print(f"[ELASTIX] init={init} pair=T0_{name} landmark={k} residual_mm={r:.6f}")
            print(f"[ELASTIX] init={init} pair=T0_{name} time={dt:.1f} s angles_deg="
                  f"{[round(float(np.rad2deg(x)), 3) for x in T.GetParameters()[:3]]} "
                  f"translation_mm={[round(x, 3) for x in T.GetParameters()[3:]]}")
            if a.save_aligned:
                al = sitk.Resample(mov, fixed, T, sitk.sitkLinear, DEFAULT_PIXEL,
                                   sitk.sitkFloat32)
                sitk.WriteImage(al, os.path.join(a.out, f"elastix_{init}_{name}_aligned.nii.gz"))
    with open(os.path.join(a.out, "elastix_residuals.csv"), "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["init", "pair", "landmark", "residual_mm",
                                          "registration_s", "status"])
        w.writeheader()
        w.writerows(rows)


# ------------------------------------------------------------------ surface
def valid_support(img, erode_vox=2):
    return sitk.BinaryErode(img > (DEFAULT_PIXEL + 0.5), [erode_vox] * 3)


def otsu_threshold(img, mask):
    f = sitk.OtsuThresholdImageFilter()
    f.SetInsideValue(0)
    f.SetOutsideValue(1)
    f.SetMaskValue(1)
    f.Execute(img, mask)
    return f.GetThreshold()


def bone_surface(img, valid, bone_thr):
    bone = sitk.And(img > bone_thr, valid)
    bone = sitk.BinaryMorphologicalOpening(bone, [1, 1, 1])
    return sitk.Xor(bone, sitk.BinaryErode(bone, [1, 1, 1]))


def cmd_surface(a):
    """Bone = voxels above one threshold for both images: the Otsu threshold of
    the baseline tissue (inside the common region) between soft tissue and bone.
    Surface points within `margin` voxels of the common-region border are ignored,
    so that FOV cut planes do not create artificial surfaces."""
    fixed = sitk.ReadImage(a.fixed, sitk.sitkFloat32)
    vF = valid_support(fixed)
    tissue_thr = otsu_threshold(fixed, vF)                     # air | tissue
    bone_thr = otsu_threshold(fixed, sitk.And(fixed > tissue_thr, vF))   # soft tissue | bone
    print(f"[SURFACE] baseline bone threshold = {bone_thr:.1f} (same for every pair and method)")
    mask = None
    if a.mask:
        mask = sitk.ReadImage(a.mask, sitk.sitkUInt8)
        if mask.GetSize() != fixed.GetSize() or mask.GetOrigin() != fixed.GetOrigin():
            mask = sitk.Resample(mask, fixed, sitk.Transform(), sitk.sitkNearestNeighbor, 0)
        mask = mask > 0
    rows = []
    names = a.names or [f"T{i}" for i in range(1, len(a.moving) + 1)]
    for name, mv in zip(names, a.moving):
        moving = sitk.ReadImage(mv, sitk.sitkFloat32)
        if moving.GetSize() != fixed.GetSize():
            raise SystemExit(f"{mv}: not on the baseline grid")
        vM = valid_support(moving)
        common = sitk.And(vF, vM)
        sF = bone_surface(fixed, common, bone_thr)
        sM = bone_surface(moving, common, bone_thr)
        region = sitk.BinaryErode(common, [a.margin] * 3)
        if mask is not None:
            region = sitk.And(region, mask)
        dF = sitk.Abs(sitk.SignedMaurerDistanceMap(sF, insideIsPositive=False,
                                                   squaredDistance=False, useImageSpacing=True))
        dM = sitk.Abs(sitk.SignedMaurerDistanceMap(sM, insideIsPositive=False,
                                                   squaredDistance=False, useImageSpacing=True))
        r = sitk.GetArrayViewFromImage(region) > 0
        d1 = sitk.GetArrayViewFromImage(dF)[(sitk.GetArrayViewFromImage(sM) > 0) & r]
        d2 = sitk.GetArrayViewFromImage(dM)[(sitk.GetArrayViewFromImage(sF) > 0) & r]
        d = np.concatenate([d1, d2])
        if d.size == 0:
            print(f"[SURFACE] method={a.label} pair=T0_{name}: no surface point in the region")
            continue
        row = {"method": a.label, "pair": f"T0_{name}", "n_points": int(d.size),
               "bone_threshold": f"{bone_thr:.1f}", "mean_mm": f"{d.mean():.3f}",
               "median_mm": f"{np.median(d):.3f}", "p95_mm": f"{np.percentile(d, 95):.3f}",
               "max_mm": f"{d.max():.3f}"}
        rows.append(row)
        print(f"[SURFACE] method={a.label} pair=T0_{name} n={d.size} bone_thr={bone_thr:.1f} "
              f"mean={d.mean():.3f} median={np.median(d):.3f} "
              f"p95={np.percentile(d, 95):.3f} mm")
    out = a.csv or f"surface_{a.label}.csv"
    with open(out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=["method", "pair", "n_points", "bone_threshold",
                                          "mean_mm", "median_mm", "p95_mm", "max_mm"])
        w.writeheader()
        w.writerows(rows)


# ------------------------------------------------------------------- mcagpc
MCAGPC_SETTINGS = [  # name, alpha (SSIM), beta (NCC), gamma (anatomical term), dPmax (mm)
    ("reference", 0.5, 0.3, 0.2, 2.0),
    ("equal_weights", 1.0 / 3, 1.0 / 3, 1.0 / 3, 2.0),
    ("ncc_weighted", 0.3, 0.5, 0.2, 2.0),
    ("ssim_weighted", 0.7, 0.1, 0.2, 2.0),
    ("anatomy_weighted", 0.4, 0.2, 0.4, 2.0),
    ("image_only", 0.5, 0.5, 0.0, 2.0),
    ("dPmax_1mm", 0.5, 0.3, 0.2, 1.0),
    ("dPmax_4mm", 0.5, 0.3, 0.2, 4.0),
]
ORIENTATIONS = ["Axial", "Coronal", "Sagittal"]


def cmd_mcagpc(a):
    """Recompute MCAGPC for every plane of pairwise_metrics_per_slice.csv with
    other weights and dPmax values, and check whether the pair ranking changes."""
    groups = {}
    with open(a.per_slice, encoding="utf-8") as f:
        for r in csv.DictReader(f):
            g = groups.setdefault((r["pair"], r["orientation"]),
                                  {"ssim": [], "ncc": [], "mcagpc": [],
                                   "dp": float(r["delta_p_mm"])})
            g["ssim"].append(float(r["ssim_common"]))
            g["ncc"].append(float(r["ncc_common"]))
            g["mcagpc"].append(float(r["mcagpc"]))

    def score(g, al, be, ga, dmax):
        anat = 0.0 if g["dp"] < 0 else 1.0 - min(1.0, g["dp"] / dmax)
        return float(np.mean(al * np.array(g["ssim"]) + be * np.array(g["ncc"]) + ga * anat))

    check = max(abs(score(g, 0.5, 0.3, 0.2, 2.0) - float(np.mean(g["mcagpc"])))
                for g in groups.values())
    print(f"[MCAGPC] reference recomputed from SSIM, NCC and dP: max difference {check:.1e}")
    pairs = sorted({k[0] for k in groups})
    orients = sorted({k[1] for k in groups},
                     key=lambda o: ORIENTATIONS.index(o) if o in ORIENTATIONS else 9)
    table = {k: {} for k in groups}
    rows = []
    for name, al, be, ga, dmax in MCAGPC_SETTINGS:
        for k in sorted(groups):
            v = score(groups[k], al, be, ga, dmax)
            table[k][name] = v
            rows.append({"setting": name, "alpha": f"{al:.4f}", "beta": f"{be:.4f}",
                         "gamma": f"{ga:.4f}", "dpmax_mm": dmax, "pair": k[0],
                         "orientation": k[1], "n_planes": len(groups[k]["ssim"]),
                         "mcagpc_mean": f"{v:.4f}"})
    result = {"settings": [list(x) for x in MCAGPC_SETTINGS], "values": {}, "ranking": {}}
    for o in orients:
        present = [p for p in pairs if (p, o) in groups]
        orders = [sorted(present, key=lambda p: -table[(p, o)][s[0]]) for s in MCAGPC_SETTINGS]
        same = all(x == orders[0] for x in orders)
        result["ranking"][o] = {"reference_order": orders[0], "same_in_all_settings": same}
        print(f"[MCAGPC] {o}: order {' > '.join(orders[0])}; same in all settings: "
              f"{'yes' if same else 'NO'}")
    for k in sorted(groups, key=lambda k: (k[0], orients.index(k[1]))):
        v = table[k]
        lo, hi = min(v.values()), max(v.values())
        result["values"][f"{k[0]}|{k[1]}"] = {"reference": v["reference"], "min": lo, "max": hi}
        print(f"[MCAGPC] {k[0]} {k[1]}: reference={v['reference']:.3f} "
              f"range={lo:.3f}-{hi:.3f} spread={hi - lo:.3f}")
    with open(a.csv, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(result, f, indent=2)


# ----------------------------------------------------------------- coverage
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


def box_mask(ref, pmin, pmax):
    """1 on the voxels of `ref` whose centre lies in the physical box [pmin, pmax]."""
    corners = [[x, y, z] for x in (pmin[0], pmax[0]) for y in (pmin[1], pmax[1])
               for z in (pmin[2], pmax[2])]
    idx = np.array([ref.TransformPhysicalPointToContinuousIndex([float(c) for c in p])
                    for p in corners])
    lo = np.maximum(np.ceil(idx.min(0) - 1e-6).astype(int), 0)
    hi = np.minimum(np.floor(idx.max(0) + 1e-6).astype(int), np.array(ref.GetSize()) - 1)
    arr = np.zeros(ref.GetSize()[::-1], np.uint8)
    if np.all(hi >= lo):
        arr[lo[2]:hi[2] + 1, lo[1]:hi[1] + 1, lo[0]:hi[0] + 1] = 1
    m = sitk.GetImageFromArray(arr)
    m.CopyInformation(ref)
    return m


def fov_on_grid(path, ref, transform, spacing):
    """Field of view of an acquisition (its image box on the processing grid, as
    after CBCTAlign preprocessing) mapped onto the baseline grid of `ref`."""
    rd = sitk.ImageFileReader()
    rd.SetFileName(path)
    rd.ReadImageInformation()
    sp = rd.GetSpacing()
    size = [int(rd.GetSize()[i] * sp[i] / spacing) for i in range(3)]
    ones = sitk.Image(size, sitk.sitkUInt8) + 1
    ones.SetOrigin(rd.GetOrigin())
    ones.SetSpacing([spacing] * 3)
    ones.SetDirection(rd.GetDirection())
    vol_cm3 = float(np.prod(size)) * spacing ** 3 / 1000.0
    sup = sitk.Resample(ones, ref, transform, sitk.sitkNearestNeighbor, 0, sitk.sitkUInt8)
    return sitk.GetArrayFromImage(sup) > 0, vol_cm3


def cmd_coverage(a):
    ref = sitk.ReadImage(a.fixed, sitk.sitkFloat32)          # baseline on the processing grid
    vox_cm3 = float(np.prod(ref.GetSpacing())) / 1000.0
    n_grid = int(np.prod(ref.GetSize()))
    names = a.names or [f"T{i}" for i in range(1, len(a.originals) + 1)]
    if not (len(names) == len(a.originals) == len(a.transforms)):
        raise SystemExit("give one original volume and one transform per follow-up")
    centre = [float(v) for v in a.center]
    transforms = []
    for txt in a.transforms:
        v = [float(x) for x in txt.replace(",", " ").split()]
        if len(v) != 6:
            raise SystemExit(f"transform '{txt}': expected angles_x,y,z (deg),t_x,y,z (mm)")
        transforms.append(euler(centre, v[:3], v[3:]))

    checks = {"landmark_residual_mm": {}, "data_outside_fov_pct": {}}
    if a.landmarks:                                          # check the transforms
        fpts = read_landmarks(a.landmarks[0])
        for name, T, lf in zip(names, transforms, a.landmarks[1:]):
            res = residuals(T, fpts, read_landmarks(lf))
            checks["landmark_residual_mm"][name] = res
            print(f"[COVERAGE] check T0_{name}: " +
                  " ".join(f"{k}={v:.3f} mm" for k, v in sorted(res.items())))

    sup = {"T0": np.ones(ref.GetSize()[::-1], bool)}
    fov = {"T0": n_grid * vox_cm3}
    for name, T, path in zip(names, transforms, a.originals):
        sup[name], fov[name] = fov_on_grid(path, ref, T, a.spacing)
    order = ["T0"] + names
    common = np.logical_and.reduce([sup[t] for t in order])

    if a.aligned:                                            # consistency with the saved volumes
        for name, path in zip(names, a.aligned):
            img = sitk.GetArrayFromImage(sitk.ReadImage(path, sitk.sitkFloat32))
            data = img > DEFAULT_PIXEL + 0.5
            outside = np.count_nonzero(data & ~sup[name]) / max(1, np.count_nonzero(data))
            checks["data_outside_fov_pct"][name] = 100.0 * outside
            print(f"[COVERAGE] {name}_aligned: {100 * outside:.2f}% of voxels with data fall "
                  f"outside the mapped FOV (should be close to 0)")

    regions = {}
    if a.landmarks and a.anchor:
        p = read_landmarks(a.landmarks[0]).get(a.anchor)
        if p is None:
            raise SystemExit(f"{a.anchor} not in {a.landmarks[0]}")
        k = np.rint(ref.TransformPhysicalPointToContinuousIndex([float(x) for x in p])).astype(int)
        n = 2 * a.half_planes + 1
        lo = np.clip(k - a.half_planes, 0, np.array(ref.GetSize()) - n)
        w = np.zeros(ref.GetSize()[::-1], bool)
        w[lo[2]:lo[2] + n, lo[1]:lo[1] + n, lo[0]:lo[0] + n] = True
        regions["window"] = w
    if a.roi_json or a.roi:
        if a.roi_json:
            with open(a.roi_json, encoding="utf-8") as f:
                d = json.load(f)
            pmin, pmax = find_key(d, "roi_min_lps_mm"), find_key(d, "roi_max_lps_mm")
            if pmin is None or pmax is None:
                raise SystemExit(f"{a.roi_json}: no roi_min_lps_mm / roi_max_lps_mm")
            if find_key(d, "has_surgical_region") is False:
                raise SystemExit(f"{a.roi_json}: no surgical site declared, the box is not a ROI")
        else:
            pmin, pmax = a.roi[:3], a.roi[3:]
        roi = box_mask(ref, pmin, pmax)
        regions["roi"] = sitk.GetArrayFromImage(roi) > 0
        print(f"[COVERAGE] ROI box (LPS mm): min={[round(float(x), 1) for x in pmin]} "
              f"max={[round(float(x), 1) for x in pmax]}")
        if a.write_roi_mask:
            sitk.WriteImage(roi, a.write_roi_mask)

    out = {"grid_cm3": n_grid * vox_cm3, "timepoints": {}, "common": {}, "checks": checks}
    for t in order:
        e = {"fov_cm3": fov[t],
             "grid_covered_pct": 100.0 * np.count_nonzero(sup[t]) / n_grid,
             "fov_in_common_pct": 100.0 * np.count_nonzero(common) * vox_cm3 / fov[t]}
        for r, m in regions.items():
            e[f"{r}_covered_pct"] = 100.0 * np.count_nonzero(sup[t] & m) / max(1, np.count_nonzero(m))
        out["timepoints"][t] = e
        print(f"[COVERAGE] {t}: FOV={e['fov_cm3']:.1f} cm3, baseline grid covered="
              f"{e['grid_covered_pct']:.1f}%, own FOV kept in common support="
              f"{e['fov_in_common_pct']:.1f}%" +
              "".join(f", {r} covered={e[r + '_covered_pct']:.1f}%" for r in regions))
    c = {"cm3": np.count_nonzero(common) * vox_cm3,
         "grid_covered_pct": 100.0 * np.count_nonzero(common) / n_grid}
    for r, m in regions.items():
        nm = np.count_nonzero(m)
        c[f"{r}_cm3"] = nm * vox_cm3
        c[f"{r}_covered_pct"] = 100.0 * np.count_nonzero(common & m) / max(1, nm)
        c[f"{r}_in_common_cm3"] = np.count_nonzero(common & m) * vox_cm3
    out["common"] = c
    print(f"[COVERAGE] common support: {c['cm3']:.1f} cm3 ({c['grid_covered_pct']:.1f}% of the "
          f"baseline grid)" + "".join(
              f", {r}: {c[r + '_covered_pct']:.1f}% of {c[r + '_cm3']:.1f} cm3" for r in regions))
    if a.foreground_threshold is not None and "roi" in regions:
        fg = sitk.GetArrayFromImage(ref) > a.foreground_threshold
        out["roi_share_of_foreground_pct"] = (100.0 * np.count_nonzero(fg & regions["roi"])
                                             / max(1, np.count_nonzero(fg)))
        print(f"[COVERAGE] baseline foreground (> {a.foreground_threshold}): "
              f"{100.0 * np.count_nonzero(fg) / n_grid:.1f}% of the grid; ROI share: "
              f"{out['roi_share_of_foreground_pct']:.1f}%")
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(out, f, indent=2)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("synth")
    s.add_argument("--t0", required=True)
    s.add_argument("--t0-landmarks", required=True)
    s.add_argument("--out", required=True)
    s.add_argument("--noise", type=float, default=25.0)
    s.add_argument("--seed", type=int, default=20261126)
    e = sub.add_parser("elastix")
    e.add_argument("--fixed", required=True)
    e.add_argument("--fixed-landmarks", required=True)
    e.add_argument("--moving", nargs="+", required=True)
    e.add_argument("--moving-landmarks", nargs="+", required=True)
    e.add_argument("--out", required=True)
    e.add_argument("--spacing", type=float, default=0.3)
    e.add_argument("--threads", type=int, default=0)
    e.add_argument("--save-aligned", action="store_true")
    e.add_argument("--names", nargs="+", help="pair names, default T1..Tn")
    e.add_argument("--init", nargs="+", default=["GeometricalCenter", "CenterOfGravity", "ANS"],
                   help="GeometricalCenter, CenterOfGravity (elastix automatic "
                        "initialization) or ANS (same ANS translation as CBCTAlign)")
    f = sub.add_parser("surface")
    f.add_argument("--fixed", required=True)
    f.add_argument("--moving", nargs="+", required=True)
    f.add_argument("--mask")
    f.add_argument("--label", default="cbctalign")
    f.add_argument("--names", nargs="+", help="pair names, default T1..Tn")
    f.add_argument("--margin", type=int, default=3,
                   help="voxels ignored at the border of the common region")
    f.add_argument("--csv")
    m = sub.add_parser("mcagpc")
    m.add_argument("--per-slice", required=True, help="pairwise_metrics_per_slice.csv")
    m.add_argument("--csv", default="mcagpc_sensitivity.csv")
    m.add_argument("--json")
    c = sub.add_parser("coverage")
    c.add_argument("--fixed", required=True, help="baseline on the processing grid (T0_aligned)")
    c.add_argument("--originals", nargs="+", required=True,
                   help="original follow-up volumes (only their geometry is read)")
    c.add_argument("--transforms", nargs="+", required=True,
                   help="one 'ax,ay,az,tx,ty,tz' per follow-up: final CBCTAlign Euler "
                        "angles (deg) and translation (mm), as written in the log")
    c.add_argument("--center", nargs=3, type=float, required=True,
                   help="rotation centre written in the log (Center: [...])")
    c.add_argument("--names", nargs="+")
    c.add_argument("--spacing", type=float, default=0.3)
    c.add_argument("--landmarks", nargs="+",
                   help="T0 landmark file, then one per follow-up (transform check)")
    c.add_argument("--anchor", default="ANS", help="anchor of the extraction window")
    c.add_argument("--half-planes", type=int, default=83)
    c.add_argument("--roi-json", help="stable-region report with roi_min/max_lps_mm")
    c.add_argument("--roi", nargs=6, type=float, help="xmin ymin zmin xmax ymax zmax (LPS mm)")
    c.add_argument("--write-roi-mask")
    c.add_argument("--aligned", nargs="+", help="saved T*_aligned volumes (consistency check)")
    c.add_argument("--foreground-threshold", type=float)
    c.add_argument("--json")
    a = ap.parse_args()
    {"synth": cmd_synth, "elastix": cmd_elastix, "surface": cmd_surface,
     "mcagpc": cmd_mcagpc, "coverage": cmd_coverage}[a.cmd](a)


if __name__ == "__main__":
    main()
