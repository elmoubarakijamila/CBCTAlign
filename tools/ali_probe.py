#!/usr/bin/env python3
"""ali_probe.py -- run ALI-CBCT's own agents on one scan and record what ALI
computes but throws away.

Per landmark and per start point it records: the six network outputs at every
step, respawns and their cause, the six Focus probe endpoints, the coarse ->
fine displacement, the distance to each FOV face, the share of the final
fine-scale view that lies outside the scan, and the physical LPS position
(computed correctly, without ALI's abs(origin) export). Across K seeded start
points it reports the dispersion of the results.

ALI is NOT modified: Agent and Brain are imported from your ALI checkout and
subclassed. Run k=0 starts where ALI starts (volume centre), so it reproduces
the CLI search; k=1..K-1 start r mm away along evenly spread directions.

usage:
  env -u PYTHONPATH ~/ALI_CBCT_home/Slicer-5.6.2-linux-amd64/bin/PythonSlicer \\
      ali_probe.py SCAN.nii.gz \\
      --models ~/phdFin/CBCTAlign/ALI_CBCT_models \\
      --landmarks N,S,LFZyg,A,IF,LNC,LOr,RInfOr,PNS \\
      --out SCAN_ali_qc.json
"""
import argparse
import json
import math
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np

# ALI defaults, as every ADT module passes them to the ALI CLI
# (e.g. ASO/ASO_Method/CBCT.py L511-515, TMJ_Crop.py L210-213).
SPACING = [1, 0.3]
SPEED_PER_SCALE = [1, 1]
AGENT_FOV = [64, 64, 64]
SPAWN_RADIUS = 10
FOCUS_RADIUS_VOX = 4          # agent.py Focus(): radius = 4 (finest scale)
LAST_STEPS = 20               # window for "final-state" output statistics
FACES = (("I", "S"), ("A", "P"), ("R", "L"))   # array axes (z, y, x) in LPS
CORNERS = np.array([[1, 1, 1], [1, -1, -1], [-1, 1, -1], [-1, -1, 1],
                    [-1, -1, -1], [-1, 1, 1], [1, -1, 1], [1, 1, -1]], float)


# ---------------------------------------------------------------------------
# Probe classes (built from ALI's own classes; no ALI code is copied)
# ---------------------------------------------------------------------------
def make_probe_classes(Agent, Brain, torch):

    class RecordingBrain(Brain):
        """Brain.Predict, unchanged, plus a copy of the six outputs."""
        sink = None

        def Predict(self, dim, state):
            network = self.networks[dim]
            network.eval()
            with torch.no_grad():
                inp = torch.unsqueeze(state, 0).type(torch.float32).to(self.device)
                x = network(inp)
            if self.sink is not None:
                self.sink(np.asarray(x.detach().cpu().numpy(), float).reshape(-1))
            return torch.argmax(x)

    class ProbeAgent(Agent):
        def __init__(self, *a, start_offset_vox=None, **k):
            super().__init__(*a, **k)
            self.start_offset_vox = (np.zeros(3) if start_offset_vox is None
                                     else np.asarray(start_offset_vox, float))
            self.reset_probe()

        def reset_probe(self):
            self.phase, self.step = "search", 0
            self.trace = []          # (phase, scale, action, outputs[6])
            self.events = []         # respawns
            self.found_at = []       # (scale, position) when a scale converged
            self.focus_ends = []     # settled Focus probe endpoints
            self.start_pos = None    # coarse-scale start, voxels (z, y, x)

        def SetPosAtCenter(self):
            size = self.environement.GetSize(self.scale_keys[self.scale_state])
            p = size / 2 + self.start_offset_vox          # offset 0 == ALI
            if self.start_offset_vox.any():
                p = np.clip(p, 0, size - 1)
            self.position = p
            self.start_pos = np.array(p, float)

        def PredictAction(self):
            self.step += 1
            box = {}
            self.brain.sink = lambda v: box.setdefault("out", v)
            try:
                action = self.brain.Predict(self.scale_state, self.GetState())
            finally:
                self.brain.sink = None
            self.trace.append((self.phase, int(self.scale_state), int(action),
                               box.get("out")))
            return action

        def Move(self, movement_idx):
            before = self.search_atempt
            super().Move(movement_idx)
            if self.search_atempt > before:
                self.events.append({"cause": "border", "phase": self.phase,
                                    "scale": int(self.scale_state), "step": self.step})

        def Cycling(self):
            cyc = super().Cycling()
            if cyc:
                self.events.append({"cause": "cycling", "phase": self.phase,
                                    "scale": int(self.scale_state), "step": self.step})
            return cyc

        def UpScale(self):
            self.found_at.append((int(self.scale_state), np.array(self.position, float)))
            return super().UpScale()

        def Visited(self):
            v = super().Visited()
            if v and self.phase == "focus":
                self.focus_ends.append(np.array(self.position, float))
            return v

        def Focus(self, start_pos):
            self.phase = "focus"
            try:
                return super().Focus(start_pos)
            finally:
                self.phase = "search"

    return RecordingBrain, ProbeAgent


# ---------------------------------------------------------------------------
# Metrics
# ---------------------------------------------------------------------------
def output_stats(trace, phase="search", scale=None, last=None):
    rows = [t for t in trace if t[0] == phase and (scale is None or t[1] == scale)
            and t[3] is not None]
    if last:
        rows = rows[-last:]
    if not rows:
        return None
    outs = np.array([r[3] for r in rows], float)
    acts = np.array([r[2] for r in rows])
    z = outs - outs.max(axis=1, keepdims=True)
    p = np.exp(z) / np.exp(z).sum(axis=1, keepdims=True)
    ent = -(p * np.log(np.clip(p, 1e-12, 1))).sum(axis=1) / math.log(outs.shape[1])
    srt = np.sort(outs, axis=1)
    return {"n": int(len(rows)),
            "dead_frac": float(np.mean(np.all(outs <= 0, axis=1))),
            "entropy_mean": float(ent.mean()),
            "margin_mean": float(np.mean(srt[:, -1] - srt[:, -2])),
            "up_frac": float(np.mean(acts == 0))}


def view_outside_fraction(idx_zyx, size_zyx, fov):
    inside = 1.0
    for c, n, f in zip(idx_zyx, size_zyx, fov):
        lo, hi = c - f / 2.0, c + f / 2.0
        inside *= max(0.0, min(hi, n - 0.5) - max(lo, -0.5)) / f
    return 1.0 - inside


def summarize_run(agent, env, scale_keys, steps, final_idx):
    fine, coarse = scale_keys[-1], scale_keys[0]
    sp_f = float(env.GetSpacing(fine)[0])
    sp_c = float(env.GetSpacing(coarse)[0])
    size_f = np.asarray(env.GetSize(fine), float)
    origin_zyx = np.asarray(env.data[fine]["origin"], float)   # environment.py L81
    run = {"steps": int(steps),
           "failure_reason": agent.failure_reason,
           "respawns": agent.events,
           "outputs": {"coarse": output_stats(agent.trace, scale=0),
                       "fine": output_stats(agent.trace, scale=len(scale_keys) - 1),
                       "fine_last": output_stats(agent.trace, scale=len(scale_keys) - 1,
                                                 last=LAST_STEPS)}}
    start_f = agent.start_pos * (sp_c / sp_f)
    run["start_lps_mm"] = (origin_zyx[::-1] + start_f[::-1] * sp_f).round(2).tolist()
    if final_idx is None:
        return run
    p = np.asarray(final_idx, float)
    phys = origin_zyx[::-1] + p[::-1] * sp_f
    ali_export = ((p - np.abs(origin_zyx / sp_f)) * sp_f)[::-1]   # environment.py L115/L135
    lo, hi = p * sp_f, (size_f - 1 - p) * sp_f
    dmin = np.minimum(lo, hi)
    ax = int(np.argmin(dmin))
    run.update({
        "final_idx_zyx": p.round(3).tolist(),
        "lps_mm": phys.round(2).tolist(),
        "ali_export_error_mm": float(np.linalg.norm(ali_export - phys)),
        "d_face_mm": float(dmin.min()),
        "nearest_face": FACES[ax][0] if lo[ax] < hi[ax] else FACES[ax][1],
        "d_face_xyz_mm": dmin[::-1].round(2).tolist(),
        "view_outside_frac": view_outside_fraction(p, size_f, AGENT_FOV),
        "disp_from_start_lps_mm": ((p - start_f)[::-1] * sp_f).round(2).tolist(),
    })
    coarse_found = [pos for sc, pos in agent.found_at if sc == 0]
    if coarse_found:
        cf = coarse_found[-1] * (sp_c / sp_f)
        run["coarse_to_fine_mm"] = float(np.linalg.norm(p - cf) * sp_f)
    ends = np.array(agent.focus_ends, float)
    run["focus_settled"] = int(len(ends))
    if len(ends):
        run["focus_spread_mm"] = float(np.linalg.norm(ends - ends.mean(0), axis=1).max() * sp_f)
    return run


def model_inventory(models_dir):
    """Every .pth per (label, scale), in GetBrain's own order (io.py L76-89):
    GetBrain keeps the LAST one silently, so duplicates must be made visible."""
    import glob
    inv = {}
    for fn in sorted(glob.iglob(os.path.normpath("/".join([models_dir, "**", ""])), recursive=True)):
        if os.path.isfile(fn) and ".pth" in fn:
            key = (os.path.basename(os.path.dirname(os.path.dirname(fn))),
                   os.path.basename(os.path.dirname(fn)))
            inv.setdefault(key, []).append(fn)
    return inv


def md5sum(path, chunk=1 << 20):
    import hashlib
    h = hashlib.md5()
    with open(path, "rb") as fh:
        for b in iter(lambda: fh.read(chunk), b""):
            h.update(b)
    return h.hexdigest()


def max_pairwise(points):
    pts = np.asarray(points, float)
    if len(pts) < 2:
        return 0.0
    d = np.linalg.norm(pts[:, None, :] - pts[None, :, :], axis=2)
    return float(d.max())


# ---------------------------------------------------------------------------
# Driver
# ---------------------------------------------------------------------------
def probe_landmark(lm, env, brain_weights, scale_keys, args, RecordingBrain,
                   ProbeAgent, torch, MOVEMENTS, DEVICE, DNet):
    if lm not in brain_weights:
        return {"status": "no_model", "runs": []}
    brain = RecordingBrain(network_type=DNet, network_scales=scale_keys,
                           device=DEVICE, in_channels=1024,
                           out_channels=len(MOVEMENTS["id"]), batch_size=1,
                           generate_tensorboard=False, verbose=False)
    brain.LoadModels(brain_weights[lm])
    r_vox = args.start_radius_mm / SPACING[0]
    runs = []
    try:
        for k in range(args.starts):
            offset = np.zeros(3) if k == 0 else CORNERS[(k - 1) % 8] / math.sqrt(3) * r_vox
            np.random.seed(args.seed + k)
            torch.manual_seed(args.seed + k)
            agent = ProbeAgent(targeted_landmark=lm, movements=MOVEMENTS,
                               scale_keys=scale_keys, FOV=AGENT_FOV,
                               start_pos_radius=SPAWN_RADIUS,
                               speed_per_scale=SPEED_PER_SCALE, verbose=False,
                               start_offset_vox=offset)
            agent.SetBrain(brain)
            agent.SetEnvironment(env)
            env.predicted_landmarks.pop(lm, None)
            t0 = time.time()
            steps = agent.Search()
            final = env.predicted_landmarks.pop(lm, None) if steps != -1 else None
            run = summarize_run(agent, env, scale_keys, steps, final)
            run.update({"k": k, "seed": args.seed + k, "seconds": round(time.time() - t0, 2),
                        "start_offset_mm": (offset * SPACING[0]).round(2).tolist()})
            if args.dump_steps:
                run["trace"] = [[ph, sc, a, None if o is None else np.round(o, 4).tolist()]
                                for ph, sc, a, o in agent.trace]
            runs.append(run)
            agent.SetBrain(None)
    finally:
        del brain
        if torch.cuda.is_available():
            torch.cuda.empty_cache()

    ok = [r for r in runs if "lps_mm" in r]
    ref = runs[0] if runs and "lps_mm" in runs[0] else None
    summary = {
        "n_ok": len(ok), "n_starts": len(runs),
        "ref_lps_mm": ref["lps_mm"] if ref else None,
        "ref_d_face_mm": ref["d_face_mm"] if ref else None,
        "ref_nearest_face": ref["nearest_face"] if ref else None,
        "dispersion_mm": max_pairwise([r["lps_mm"] for r in ok]) if ok else None,
        "respawns_total": int(sum(len(r["respawns"]) for r in runs)),
    }
    r_obs = AGENT_FOV[0] * SPACING[-1] / 2.0
    tau_s = 2 * FOCUS_RADIUS_VOX * SPACING[-1]   # max pairwise vs Focus neighbourhood DIAMETER
    summary["flag_G2_border"] = (ref is None) or (ref["d_face_mm"] < r_obs)
    summary["flag_G3_unstable"] = (len(ok) < len(runs)) or (
        summary["dispersion_mm"] is not None and summary["dispersion_mm"] > tau_s)
    return {"status": "probed", "summary": summary, "runs": runs}


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("scan")
    ap.add_argument("--models", required=True, help="folder holding <label>/<scale>/*.pth")
    ap.add_argument("--landmarks", required=True, help="comma-separated labels")
    ap.add_argument("--out", required=True, help="output JSON")
    ap.add_argument("--ali-root", default="~/ALI_CBCT_home/SlicerAutomatedDentalTools")
    ap.add_argument("--starts", type=int, default=5, help="K start points (1..9)")
    ap.add_argument("--start-radius-mm", type=float, default=16.0)
    ap.add_argument("--seed", type=int, default=20261122)
    ap.add_argument("--temp", default=None, help="temp folder (default: a fresh one)")
    ap.add_argument("--dump-steps", action="store_true", help="store every step's outputs")
    args = ap.parse_args()
    if not 1 <= args.starts <= 9:
        sys.exit("--starts must be in 1..9")

    ali_root = Path(args.ali_root).expanduser().resolve()
    for p in (ali_root / "ALI_CBCT", ali_root / "ADT"):
        if str(p) not in sys.path:
            sys.path.insert(0, str(p))
    import torch
    from ALI_CBCT_utils import (Agent, Brain, DNet, Environment, GenEnvironmentLst,
                                GetBrain, CorrectHisto, SetSpacing, MOVEMENTS, DEVICE)
    torch.backends.cudnn.deterministic = True
    torch.backends.cudnn.benchmark = False
    RecordingBrain, ProbeAgent = make_probe_classes(Agent, Brain, torch)

    scan = Path(args.scan).expanduser().resolve()
    temp = Path(args.temp).expanduser() if args.temp else Path(tempfile.mkdtemp(prefix="ali_probe_"))
    temp.mkdir(parents=True, exist_ok=True)

    # Same preprocessing as ALI_CBCT.py _prepare_one_patient (L193-225)
    tpp = temp / scan.name
    if not tpp.exists():
        CorrectHisto(str(scan), str(tpp), 0.01, 0.99)
    scans = {}
    for sp in SPACING:
        key = str(sp).replace(".", "-")
        out = temp / f"{tpp.stem}_sp{key}{''.join(tpp.suffixes)}"
        if not out.exists():
            SetSpacing(str(tpp), [sp, sp, sp], str(out))
        scans[key] = str(out)
    scale_keys = [str(s).replace(".", "-") for s in SPACING]
    env = GenEnvironmentLst(patient_dic={scan.name: {"scan": str(scan), "scans": scans}},
                            env_type=Environment, padding=np.array(AGENT_FOV) / 2 + 1,
                            device=DEVICE, scale_keys=scale_keys)[0]
    brain_weights = GetBrain(str(Path(args.models).expanduser()))
    model_copies = model_inventory(str(Path(args.models).expanduser()))
    for (lab, sc), files in sorted(model_copies.items()):
        if len(files) > 1:
            print(f"[probe] WARNING {lab}/{sc}: {len(files)} copies, GetBrain uses the last: {files[-1]}")

    def git(*a):
        try:
            r = subprocess.run(["git", "-C", str(ali_root), *a], capture_output=True, text=True)
            return r.stdout.strip() if r.returncode == 0 else None
        except Exception:
            return None
    commit = git("rev-parse", "--short", "HEAD")
    commit_full = git("rev-parse", "HEAD")
    status = git("status", "--porcelain", "--untracked-files=no")
    dirty = None if status is None else bool(status)      # tracked files modified?
    report = {"scan": str(scan), "ali_root": str(ali_root), "ali_commit": commit,
              "ali_commit_full": commit_full, "ali_dirty": dirty, "probe_version": 3,
              "models": str(Path(args.models).expanduser()), "device": str(DEVICE),
              "params": {"spacing": SPACING, "speed_per_scale": SPEED_PER_SCALE,
                         "agent_fov": AGENT_FOV, "spawn_radius": SPAWN_RADIUS,
                         "starts": args.starts, "start_radius_mm": args.start_radius_mm,
                         "seed": args.seed,
                         "r_obs_mm": AGENT_FOV[0] * SPACING[-1] / 2.0,
                         "tau_dispersion_mm": 2 * FOCUS_RADIUS_VOX * SPACING[-1]},
              "fine_grid": {"size_zyx": np.asarray(env.GetSize(scale_keys[-1])).tolist(),
                            "origin_lps_xyz": np.asarray(env.data[scale_keys[-1]]["origin"])[::-1].tolist()},
              "landmarks": {}}

    for lm in [s.strip() for s in args.landmarks.split(",") if s.strip()]:
        print(f"[probe] {lm} ...", flush=True)
        report["landmarks"][lm] = probe_landmark(lm, env, brain_weights, scale_keys, args,
                                                 RecordingBrain, ProbeAgent, torch,
                                                 MOVEMENTS, DEVICE, DNet)
        report["landmarks"][lm]["model_files"] = {
            sc: {"path": f, "md5": md5sum(f),
                 "copies": model_copies.get((lm, sc), [f])}
            for sc, f in brain_weights.get(lm, {}).items()}
    Path(args.out).expanduser().parent.mkdir(parents=True, exist_ok=True)
    with open(Path(args.out).expanduser(), "w") as fh:
        json.dump(report, fh, indent=1, default=lambda o: o.tolist() if hasattr(o, "tolist") else str(o))

    print(f"\n{'lm':7s} {'ok':>4s} {'LPS mm (k=0)':>24s} {'d_face':>7s} f {'out%':>5s} "
          f"{'disp':>6s} {'resp':>4s} {'dead%':>6s} {'up%':>5s}  flags")
    for lm, rec in report["landmarks"].items():
        if rec["status"] != "probed":
            print(f"{lm:7s} {rec['status']}")
            continue
        s, r0 = rec["summary"], rec["runs"][0]
        fl = " ".join(n for n, v in (("G2_border", s["flag_G2_border"]),
                                     ("G3_unstable", s["flag_G3_unstable"])) if v)
        last = (r0.get("outputs") or {}).get("fine_last") or {}
        pos = np.array2string(np.array(s["ref_lps_mm"]), precision=1, separator=",") \
            if s["ref_lps_mm"] else "-"
        print(f"{lm:7s} {s['n_ok']}/{s['n_starts']} {pos:>24s} "
              f"{(s['ref_d_face_mm'] if s['ref_d_face_mm'] is not None else float('nan')):7.1f} "
              f"{s['ref_nearest_face'] or '-'} "
              f"{100 * r0.get('view_outside_frac', float('nan')):5.1f} "
              f"{(s['dispersion_mm'] if s['dispersion_mm'] is not None else float('nan')):6.1f} "
              f"{s['respawns_total']:4d} {100 * last.get('dead_frac', float('nan')):6.1f} "
              f"{100 * last.get('up_frac', float('nan')):5.1f}  {fl}")
    print(f"\nreport: {args.out}   temp: {temp}")


if __name__ == "__main__":
    main()
