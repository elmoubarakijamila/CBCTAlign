#!/usr/bin/env bash
# Reproduces the Case 1 evaluation tables of the manuscript (Tables 6, 7 and 8)
# from the anonymized dataset and a CBCTAlign run (see reproduce/README.md).
#
# Usage: reproduce/case1_eval.sh <dataset folder> <CBCTAlign results folder> [output folder]
set -euo pipefail
DATA=${1:?dataset folder (contains CASE1/)}
RES=${2:?CBCTAlign results folder (T0..T3_aligned.nii.gz, pairwise_metrics_per_slice.csv)}
OUT=${3:-results_eval_case1}
HERE=$(cd "$(dirname "$0")" && pwd)
EVAL="python3 $HERE/../tools/registration_eval.py"
C=$DATA/CASE1
D=$C/nifti
mkdir -p "$OUT"

# Final CBCTAlign transforms (ANS mode, v1.1), as written in cbctalign.log:
#   "Center: [...]", "Rotation = [...] deg", "Translation = [...] mm".
# Replace them with the values of your own run if they differ.
CENTER=${CENTER:-"-0.15 -0.15 -0.15"}
TF1=${TF1:-"2.053,3.174,-0.782,-0.012,8.375,23.204"}
TF2=${TF2:-"4.777,7.286,-0.163,5.155,1.815,23.766"}
TF3=${TF3:-"0.527,3.839,1.605,2.815,-11.523,44.020"}

LM="$D/CASE1_T1_lm_Pred_U.mrk.json $D/CASE1_T2_lm_Pred_U.mrk.json $D/CASE1_T3_lm_Pred_U.mrk.json"
MOV="$D/CASE1_T1.nii.gz $D/CASE1_T2.nii.gz $D/CASE1_T3.nii.gz"

echo "== Table 6: elastix with ANS, geometric-centre and centre-of-gravity initialization"
$EVAL elastix --init ANS GeometricalCenter CenterOfGravity \
  --fixed $D/CASE1_T0.nii.gz --fixed-landmarks $D/CASE1_T0_lm_Pred_U.mrk.json \
  --moving $MOV --moving-landmarks $LM --out "$OUT/elastix" --save-aligned

echo "== Table 6: bone-surface distance in stable bone"
M=$C/CASE1_T0_stable_region.nii.gz
$EVAL surface --fixed "$RES/T0_aligned.nii.gz" \
  --moving "$RES/T1_aligned.nii.gz" "$RES/T2_aligned.nii.gz" "$RES/T3_aligned.nii.gz" \
  --mask "$M" --label cbctalign --csv "$OUT/surface_cbctalign.csv"
for init in ANS GeometricalCenter; do
  $EVAL surface --fixed "$RES/T0_aligned.nii.gz" \
    --moving "$OUT/elastix/elastix_${init}_T1_aligned.nii.gz" \
             "$OUT/elastix/elastix_${init}_T2_aligned.nii.gz" \
             "$OUT/elastix/elastix_${init}_T3_aligned.nii.gz" \
    --mask "$M" --label "elastix_${init}" --csv "$OUT/surface_elastix_${init}.csv"
done

echo "== Table 7: MCAGPC sensitivity"
$EVAL mcagpc --per-slice "$RES/pairwise_metrics_per_slice.csv" \
  --csv "$OUT/mcagpc_sensitivity.csv" --json "$OUT/mcagpc_sensitivity.json"

echo "== Table 8: common-support coverage, then surface distance in the surgical ROI"
$EVAL coverage --fixed "$RES/T0_aligned.nii.gz" --originals $MOV \
  --center $CENTER --transforms "$TF1" "$TF2" "$TF3" \
  --landmarks $D/CASE1_T0_lm_Pred_U.mrk.json $LM \
  --roi-json $C/CASE1_surgical_roi.json --write-roi-mask "$OUT/roi_mask.nii.gz" \
  --aligned "$RES/T1_aligned.nii.gz" "$RES/T2_aligned.nii.gz" "$RES/T3_aligned.nii.gz" \
  --foreground-threshold -335.9 --json "$OUT/coverage.json"
$EVAL surface --fixed "$RES/T0_aligned.nii.gz" \
  --moving "$RES/T1_aligned.nii.gz" "$RES/T2_aligned.nii.gz" "$RES/T3_aligned.nii.gz" \
  --mask "$OUT/roi_mask.nii.gz" --label cbctalign_roi --csv "$OUT/surface_roi.csv"
echo "== done: $OUT"
