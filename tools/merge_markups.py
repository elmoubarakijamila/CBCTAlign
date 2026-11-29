#!/usr/bin/env python3
"""Fusionne plusieurs .mrk.json Slicer en UN seul markups[0] (CBCTAlign ne lit que markups[0]).
Usage : merge_markups.py SORTIE.mrk.json ENTREE1.mrk.json ENTREE2.mrk.json ...
Doublons de label : le premier fichier gagne."""
import json, sys

if len(sys.argv) < 3:
    sys.exit(__doc__)
out, inputs = sys.argv[1], sys.argv[2:]
merged, seen, coord = [], set(), None
for path in inputs:
    with open(path) as fh:
        d = json.load(fh)
    for m in d["markups"]:
        cs = m.get("coordinateSystem", "LPS").upper()
        if coord is None:
            coord = cs
        elif cs != coord:
            sys.exit(f"coordinateSystem differe : {path} est en {cs}, attendu {coord}")
        for cp in m["controlPoints"]:
            lab = cp["label"].strip()
            if lab in seen:
                print(f"  doublon ignore : {lab} ({path})")
                continue
            cp["label"] = lab
            seen.add(lab)
            merged.append(cp)

with open(out, "w") as fh:
    json.dump({
        "@schema": "https://raw.githubusercontent.com/slicer/slicer/master/Modules/Loadable/Markups/Resources/Schema/markups-schema-v1.0.3.json",
        "markups": [{"type": "Fiducial", "coordinateSystem": coord, "controlPoints": merged}],
    }, fh, indent=2)
print(f"{out} : {len(merged)} landmarks [{coord}] -> {sorted(seen)}")
