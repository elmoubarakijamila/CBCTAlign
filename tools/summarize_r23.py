#!/usr/bin/env python3
from __future__ import annotations

import argparse
import csv
from pathlib import Path


def read_csv(path: Path) -> list[dict[str, str]]:
    if not path.exists():
        raise SystemExit(f"Fichier manquant: {path}")
    with path.open(newline="", encoding="utf-8") as handle:
        return list(csv.DictReader(handle))


parser = argparse.ArgumentParser()
parser.add_argument("--landmark-dir", required=True, type=Path)
parser.add_argument("--geometry-dir", required=True, type=Path)
args = parser.parse_args()

land_metrics = read_csv(args.landmark_dir / "pairwise_metrics_summary.csv")
land_reg = read_csv(args.landmark_dir / "registration_summary.csv")
geom_reg = read_csv(args.geometry_dir / "registration_summary.csv")

print("\nR2 - métriques landmark-init")
print("pair    orientation   n   SSIM mean±SD       NCC mean±SD        MCAGPC mean±SD    common%")
for row in land_metrics:
    print(
        f"{row['pair']:7s} {row['orientation']:11s} {int(row['n_valid']):3d} "
        f"{float(row['ssim_mean']):.4f}±{float(row['ssim_sd']):.4f}   "
        f"{float(row['ncc_mean']):.4f}±{float(row['ncc_sd']):.4f}   "
        f"{float(row['mcagpc_mean']):.4f}±{float(row['mcagpc_sd']):.4f}   "
        f"{100*float(row['common_area_fraction_mean']):5.1f}"
    )

by_key = {(r["pair"], r["init_mode"]): r for r in land_reg + geom_reg}
out_path = args.landmark_dir.parent / "r3_initialization_comparison.csv"

with out_path.open("w", newline="", encoding="utf-8") as handle:
    writer = csv.writer(handle)
    writer.writerow([
        "pair",
        "landmark_converged",
        "landmark_ans_mm",
        "landmark_final_objective",
        "landmark_iterations",
        "landmark_time_s",
        "geometry_converged",
        "geometry_ans_mm",
        "geometry_final_objective",
        "geometry_iterations",
        "geometry_time_s",
    ])

    print("\nR3 - ablation landmark vs geometry")
    print("pair   landmark ANS/mm  geometry ANS/mm  landmark -MI  geometry -MI  status")
    for pair in ("T0_T1", "T0_T2", "T0_T3"):
        landmark = by_key.get((pair, "landmark"))
        geometry = by_key.get((pair, "geometry"))
        if not landmark or not geometry:
            print(f"{pair}: données manquantes")
            continue

        writer.writerow([
            pair,
            landmark["converged"],
            landmark["aligned_ans_mm"],
            landmark["final_objective"],
            landmark["iterations"],
            landmark["time_s"],
            geometry["converged"],
            geometry["aligned_ans_mm"],
            geometry["final_objective"],
            geometry["iterations"],
            geometry["time_s"],
        ])

        status = "geometry worse" if float(geometry["aligned_ans_mm"]) > float(landmark["aligned_ans_mm"]) else "similar/better"
        print(
            f"{pair:6s} {float(landmark['aligned_ans_mm']):14.3f} "
            f"{float(geometry['aligned_ans_mm']):15.3f} "
            f"{float(landmark['final_objective']):12.5f} "
            f"{float(geometry['final_objective']):12.5f}  {status}"
        )

# Générer également deux blocs LaTeX prêts à copier.
r2_tex = args.landmark_dir.parent / "r2_pairwise_table.tex"
with r2_tex.open("w", encoding="utf-8") as handle:
    handle.write(r"""\begin{table}[H]
\caption{Pairwise image-similarity results after registration and pairwise
common-support cropping. Values are reported as mean $\pm$ standard
deviation over the valid planes of each orientation. The common-area
column reports the mean percentage of the full baseline plane retained
for comparison.\label{tab:mcagpc_all_pairs}}
\begin{adjustwidth}{-\extralength}{0cm}
\scriptsize
\begin{tabularx}{\fulllength}{llcCCCC}
\toprule
\textbf{Pair} & \textbf{Orientation} & \textbf{$N$} &
\textbf{SSIM} & \textbf{NCC} & \textbf{MCAGPC} &
\textbf{Common area (\%)} \\
\midrule
""")
    pair_tex = {"T0_T1": r"$T_0\rightarrow T_1$", "T0_T2": r"$T_0\rightarrow T_2$", "T0_T3": r"$T_0\rightarrow T_3$"}
    for row in land_metrics:
        handle.write(
            f"{pair_tex[row['pair']]} & {row['orientation']} & {int(row['n_valid'])} & "
            f"{float(row['ssim_mean']):.4f} $\\pm$ {float(row['ssim_sd']):.4f} & "
            f"{float(row['ncc_mean']):.4f} $\\pm$ {float(row['ncc_sd']):.4f} & "
            f"{float(row['mcagpc_mean']):.4f} $\\pm$ {float(row['mcagpc_sd']):.4f} & "
            f"{100*float(row['common_area_fraction_mean']):.1f} \\\\\n"
        )
    handle.write(r"""\bottomrule
\end{tabularx}
\end{adjustwidth}
\end{table}
""")

r3_tex = args.landmark_dir.parent / "r3_ablation_table.tex"
with r3_tex.open("w", encoding="utf-8") as handle:
    handle.write(r"""\begin{table}[H]
\caption{Initialization ablation comparing ANS-based landmark
initialization with geometric center initialization. All remaining
registration parameters were unchanged.\label{tab:init_ablation}}
\begin{adjustwidth}{-\extralength}{0cm}
\small
\begin{tabularx}{\fulllength}{llCCCCC}
\toprule
\textbf{Pair} & \textbf{Initialization} & \textbf{Converged} &
\textbf{ANS residual (mm)} & \textbf{Final objective ($-\mathrm{MI}$)} &
\textbf{Iterations} & \textbf{Time (s)} \\
\midrule
""")
    pair_tex = {"T0_T1": r"$T_0\rightarrow T_1$", "T0_T2": r"$T_0\rightarrow T_2$", "T0_T3": r"$T_0\rightarrow T_3$"}
    for pair in ("T0_T1", "T0_T2", "T0_T3"):
        for mode, label in (("landmark", "ANS landmark"), ("geometry", "Geometry")):
            row = by_key.get((pair, mode))
            if not row:
                continue
            converged = "Yes" if row["converged"] == "1" else "No"
            handle.write(
                f"{pair_tex[pair]} & {label} & {converged} & "
                f"{float(row['aligned_ans_mm']):.3f} & {float(row['final_objective']):.6f} & "
                f"{row['iterations']} & {float(row['time_s']):.3f} \\\\\n"
            )
    handle.write(r"""\bottomrule
\end{tabularx}
\end{adjustwidth}
\end{table}
""")

print(f"\\nCSV comparaison R3: {out_path}")
print(f"Table LaTeX R2     : {r2_tex}")
print(f"Table LaTeX R3     : {r3_tex}")
