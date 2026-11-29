# Reproducing the Case 1 evaluation (CBCTAlign v1.1)

This folder recomputes the Case 1 evaluation tables of the manuscript
(Tables 6, 7 and 8) from the anonymized Case 1 dataset.

## 1. Data

Download the anonymized dataset (Zenodo DOI given in the Data Availability
Statement) and unpack it, e.g. into `~/CBCTAlign_data`:

    CASE1/nifti/CASE1_T0.nii.gz ... CASE1_T3.nii.gz
    CASE1/nifti/CASE1_T0_lm_Pred_U.mrk.json ... CASE1_T3_lm_Pred_U.mrk.json
    CASE1/CASE1_T0_stable_region.nii.gz
    CASE1/CASE1_surgical_roi.json
    SHA256SUMS.txt                      (check with: sha256sum -c SHA256SUMS.txt)

## 2. CBCTAlign run (Table 4, Table 6 CBCTAlign rows, per-plane metrics)

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j8
    CBCTALIGN_DATA_DIR=~/CBCTAlign_data CBCTALIGN_INIT=ans ./build/CBCTAlign

In the GUI: load `CASE1_T0..T3.nii.gz`, load the four landmark files, select
ANS as the initialization landmark, run registration, slice extraction and
validation, and save the results to a folder (here `results/case1`). The log
(`cbctalign.log`) gives the ANS and PNS residuals (`[TRE]` lines) and the
final transforms (`Center`, `Rotation`, `Translation`).

## 3. Evaluation scripts (Tables 6, 7, 8)

    python3 -m venv ~/venvs/cbct_eval && source ~/venvs/cbct_eval/bin/activate
    pip install SimpleITK itk-elastix numpy
    reproduce/case1_eval.sh ~/CBCTAlign_data results/case1 results_eval_case1

If your CBCTAlign transforms differ from those of the article, pass them as
`CENTER`, `TF1`, `TF2`, `TF3` (angles in degrees, then translation in mm).

## 4. Known-transformation experiment

    python3 tools/registration_eval.py synth --t0 ~/CBCTAlign_data/CASE1/nifti/CASE1_T0.nii.gz \
      --t0-landmarks ~/CBCTAlign_data/CASE1/nifti/CASE1_T0_lm_Pred_U.mrk.json --out synth_case1

Then register `synth_T1..T3` to `synth_T0` in CBCTAlign (`CBCTALIGN_INIT=ans`)
with their landmark files; the `[TRE]` lines give the error at the ten points.
