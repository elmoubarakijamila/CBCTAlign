#!/usr/bin/env python3
"""make_ali_manifest.py -- freeze the ALI-CBCT provenance used by CBCTALIGN_INIT=auto.

Writes the ALI commit (must be a clean checkout) and the MD5 of the model file
that ALI's GetBrain actually loads for every label and scale (the LAST copy in
sorted path order, identical to ali_probe.py). Run once, commit the JSON, and
point CBCTALIGN_ALI_MANIFEST at it; every probe report is then checked against it.

usage: python3 make_ali_manifest.py \\
          --ali-root ~/ALI_CBCT_home/SlicerAutomatedDentalTools \\
          --models ~/phdFin/CBCTAlign/ALI_CBCT_models \\
          --labels A,ANS,IF,PNS,N,S,LFZyg,LNC,LOr,RInfOr \\
          --out ~/phdFin/CBCTAlign/config/ali_manifest.json
"""
import argparse, glob, hashlib, json, os, subprocess, sys, time


def md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def git(root, *a):
    r = subprocess.run(["git", "-C", root, *a], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"git {' '.join(a)} failed in {root}: {r.stderr.strip()}")
    return r.stdout.strip()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ali-root", required=True)
    ap.add_argument("--models", required=True)
    ap.add_argument("--labels", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    root = os.path.expanduser(a.ali_root)
    if git(root, "status", "--porcelain", "--untracked-files=no"):
        sys.exit("ALI checkout has modified tracked files: commit or stash them first")
    inv = {}
    for fn in sorted(glob.iglob(os.path.normpath("/".join([os.path.expanduser(a.models), "**", ""])),
                                recursive=True)):
        if os.path.isfile(fn) and ".pth" in fn:
            key = (os.path.basename(os.path.dirname(os.path.dirname(fn))),
                   os.path.basename(os.path.dirname(fn)))
            inv.setdefault(key, []).append(fn)
    models, missing = {}, []
    for lab in [x.strip() for x in a.labels.split(",") if x.strip()]:
        scales = {sc: files for (l, sc), files in inv.items() if l == lab}
        if not scales:
            missing.append(lab)
            continue
        models[lab] = {}
        for sc, files in sorted(scales.items()):
            sums = {md5(f) for f in files}
            models[lab][sc] = {"md5": md5(files[-1]), "path": files[-1],
                               "copies": len(files), "copies_identical": len(sums) == 1}
    if missing:
        sys.exit(f"no model files for: {', '.join(missing)}")
    out = {"ali_commit": git(root, "rev-parse", "HEAD"), "ali_root": root,
           "models_dir": os.path.expanduser(a.models), "created": time.strftime("%Y-%m-%d %H:%M:%S"),
           "models": models}
    os.makedirs(os.path.dirname(os.path.expanduser(a.out)) or ".", exist_ok=True)
    with open(os.path.expanduser(a.out), "w") as f:
        json.dump(out, f, indent=1)
    print(f"ALI {out['ali_commit'][:7]}, {len(models)} labels frozen -> {a.out}")
    for lab, sc in models.items():
        for s, v in sc.items():
            flag = "" if v["copies_identical"] else "  WARNING: copies differ"
            print(f"  {lab:7s} {s:4s} {v['md5']}  ({v['copies']} cop{'y' if v['copies'] == 1 else 'ies'}){flag}")


if __name__ == "__main__":
    main()
