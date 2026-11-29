# CBCTAlign

Open-source workflow for longitudinal CBCT registration in maxillofacial imaging (technical proof of concept, release v1.1).

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://en.cppreference.com/w/cpp/17)
[![Qt 5.15](https://img.shields.io/badge/Qt-5.15-green.svg)](https://www.qt.io/)
[![ITK 5.3](https://img.shields.io/badge/ITK-5.3-orange.svg)](https://itk.org/)
[![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20Windows-lightgrey.svg)]()

**CBCTAlign** is an open-source C++/Qt desktop application for the longitudinal
alignment and analysis of cone-beam computed tomography (CBCT) examinations.

The workflow combines cephalometric landmark detection or import,
landmark-informed rigid registration, transformation into a common baseline
reference system, anatomically referenced slice extraction, common-support
normalization, and image-based quality assessment.

The resulting corresponding image series may support future quantitative
analysis of maxillofacial bone regeneration and deep-learning applications.
These uses have not been clinically validated (see [Research Scope](#research-scope)).

---

## Table of Contents

- [Software Architecture](#software-architecture)
- [Key Features](#key-features)
- [Dependencies](#dependencies)
- [Getting Started](#getting-started)
- [Usage](#usage)
- [Configuration](#configuration)
- [Output Structure](#output-structure)
- [Reproducing the Paper Results](#reproducing-the-paper-results-v11)
- [Research Scope](#research-scope)
- [Contributing](#contributing)
- [License](#license)

---

## Software Architecture

CBCTAlign adopts a modular architecture that separates the **graphical user
interface** (Qt Widgets), the **core image-processing pipeline**, the
**quality-assessment module**, and the **output generation layer**.

The processing pipeline executes five sequential stages:

1. **Loading and preprocessing** — DICOM/NIfTI loading, isotropic resampling,
   and 3D median filtering.

2. **Landmark detection / import** — cephalometric landmark detection through
   ALI_CBCT or import of existing JSON landmark annotations, with optional
   visual inspection and manual correction.

3. **Rigid registration** — landmark-based initialization, or a
   foreground-centroid seed with a 27-start rotation search when no common
   landmark passes quality control (release v1.1), followed by six-degree-of-freedom rigid registration using Mattes mutual
   information in a three-level multi-resolution framework.

4. **Common-reference slice extraction and FOV normalization** — follow-up
   examinations are transformed into the baseline coordinate system before
   corresponding axial, coronal, and sagittal image planes are extracted.

5. **Quality assessment and export** — pairwise common-support processing,
   SSIM, NCC, MCAGPC computation, visualization, and structured output
   generation.

### Key Components

1. **CBCT I/O:** DICOM and NIfTI loading via DCMTK and ITK.
2. **Registration Engine:** ITK-based landmark-informed multi-resolution rigid
   registration using Mattes mutual information.
3. **Quality-Assessment Module:** pairwise SSIM, NCC, and the descriptive
   MCAGPC quality indicator.
4. **Interactive GUI:** Qt-based five-step interface with a synchronized
   longitudinal viewer.

---

## Key Features

- **Landmark-informed rigid registration** — uses cephalometric landmarks such
  as ANS, Sella, Nasion, and PNS to provide an anatomical initialization before
  intensity-based registration.

- **Image-based initialization (v1.1)** — when no common landmark passes
  quality control, a foreground-centroid seed and a 27-start rotation search
  are used, followed by refinement on stable bone and split-half quality
  control.

- **Six-degree-of-freedom rigid transformation** — preserves longitudinal
  anatomical changes without introducing local deformation.

- **Multi-resolution registration** — uses Mattes mutual information with
  shrink factors `[4, 2, 1]` and smoothing sigmas `[2, 1, 0]`.

- **Common baseline reference system** — registered follow-up examinations are
  resampled into the coordinate system of the baseline CBCT.

- **Heterogeneous-FOV support** — supports craniofacial and reduced dental FOV
  acquisitions and restricts pairwise image comparisons to their available
  common spatial support.

- **Grid-conformant slice extraction** — generates corresponding axial,
  coronal, and sagittal planes from the common baseline grid.

- **Pairwise image assessment** — computes SSIM and NCC within the common image
  support available for each longitudinal pair.

- **MCAGPC quality indicator** — combines SSIM, NCC, and an anatomical landmark
  term as a descriptive engineering indicator.

- **Synchronized longitudinal viewer** — displays corresponding image planes
  across multiple registered timepoints.

- **Structured export** — produces aligned volumes and corresponding image
  series suitable for quantitative analysis and downstream deep-learning
  applications.

---

## Dependencies

### Configuration Used for the Reported Experiment

| Library | Version | Role |
|---|---:|---|
| ITK | 5.3.0 | Image registration, resampling, filtering, and multi-resolution processing |
| Qt | 5.15.13 | Graphical user interface |
| Eigen | 3.4 | Linear algebra and transformation operations |
| DCMTK | 3.6 | DICOM input/output |
| VTK | 9.1.0 | Optional three-dimensional visualization |
| 3D Slicer + ALI_CBCT | 5.x | Automatic cephalometric landmark localization |
| CMake | 3.28.3 | Cross-platform build configuration |

The reported experiment was performed under **Linux Mint 22.1** using
**GCC 13.3.0** and **CMake 3.28.3**.

Core CBCTAlign processing was CPU-based; no GPU acceleration was used.

---

## Getting Started

### Prerequisites

1. **Git**
2. **C++17-compatible compiler**
3. **CMake**
4. **Qt 5.15**
5. **ITK 5.3**
6. **VTK 9.1**
7. **DCMTK 3.6**
8. **Eigen 3.4**
9. **3D Slicer + ALI_CBCT**, when automatic cephalometric landmark detection
   is required

CBCTAlign can also import previously generated ALI_CBCT JSON landmark
annotations.

### Linux

```bash
# 1. Clone the repository
git clone https://github.com/elmoubarakijamila/CBCTAlign.git
cd CBCTAlign

# 2. Install the available system dependencies
chmod +x install_dependencies.sh
./install_dependencies.sh

# 3. Configure and build
mkdir -p build
cd build
cmake ..
make -j$(nproc)

# 4. Run
./CBCTAlign
```

### Windows

A Windows build requires a C++17-compatible compiler together with equivalent
Qt, ITK, VTK, DCMTK, Eigen, and CMake installations.

Example CMake workflow:

```bash
git clone https://github.com/elmoubarakijamila/CBCTAlign.git
cd CBCTAlign

mkdir build
cd build

cmake ..
cmake --build . --config Release
```

The experimental configuration reported in the associated study was executed
under Linux Mint 22.1.

---

## Usage

CBCTAlign is organized as five sequential steps shown in the application's
left-hand sidebar.

### Step 1 — Load CBCT Volumes

Import the longitudinal CBCT acquisitions through **File → Open NIfTI** or the
available DICOM-loading workflow.

Each loaded volume is displayed with its principal image information,
including:

- dimensions in voxels;
- voxel spacing;
- physical origin;
- field of view.

The acquisitions are organized according to their longitudinal timepoints,
with the baseline examination represented as `T0` and follow-up examinations
as `T1`, `T2`, and subsequent timepoints.



---

### Step 2 — Cephalometric Landmarks

CBCTAlign supports two approaches for obtaining cephalometric landmarks.

Landmarks can be detected using the ALI_CBCT workflow through a local
3D Slicer environment, or previously generated ALI_CBCT JSON markup files can
be imported directly.

Supported landmarks include:

- ANS — Anterior Nasal Spine;
- Sella;
- Nasion;
- PNS — Posterior Nasal Spine.

Landmark coordinates can be inspected and, when necessary, manually corrected
before registration.


---

### Step 3 — Rigid Registration

Select the reference anatomical anchor and click **Run Registration**.

In release v1.1, `CBCTALIGN_INIT` selects the initialization: `ans` (single
ANS anchor), `auto` (landmark quality control, then a foreground-centroid seed
and a 27-start rotation search if no common landmark is accepted), `geometry`
(geometric centre) or `multilandmark` (default).

The baseline examination `T0` is used as the fixed reference, while each
follow-up examination is independently registered to `T0`.

The selected anatomical landmark provides the initial translation. A
subsequent six-degree-of-freedom rigid transformation is optimized from the
volumetric image information using Mattes mutual information.

The registration uses a three-level multi-resolution framework with:

```text
Shrink factors:    [4, 2, 1]
Smoothing sigmas:  [2, 1, 0]
```

The current experimental configuration uses:

```text
Mattes MI histogram bins: 50
Metric sampling:          25%
Transformation:           rigid, 6 DOF
```

The registration output reports information such as:

- post-registration anatomical anchor discrepancy;
- optimizer objective;
- final-resolution iteration count;
- execution time.

In the ITK implementation used by CBCTAlign, the optimizer objective follows
the minimization convention and corresponds to **negative mutual information
(-MI)**. Negative objective values are therefore expected and do not indicate
registration failure.

These optimizer values are intended for convergence information and should not
be interpreted directly as spatial-registration errors.


---

### Step 4 — Corresponding Slice Extraction

After registration, all follow-up volumes are represented in the baseline
coordinate system.

Axial, coronal, and sagittal slices are extracted around the selected
anatomical reference defined in the baseline CBCT.

For the configuration used in the reported experiment:

```text
Processing-grid spacing:  0.3 mm isotropic
Nominal half-range:       25 mm
Planes per orientation:   167
Orientations:             3
Slices per CBCT:          501
```

The 167 planes are consecutive native planes of the common baseline processing
grid.

When a requested sampling window approaches a volume boundary, the complete
sampling window is shifted inward rather than compressed. This preserves both
the number of planes and the 0.3 mm inter-plane spacing.

No additional through-plane interpolation is performed during slice
extraction. Interpolation is applied earlier during volume resampling and
transformation into the common baseline coordinate system.


---

### Step 5 — Quality Assessment and Visualization

The synchronized longitudinal viewer displays corresponding axial, coronal,
and sagittal image planes across the registered timepoints.

For quantitative comparison, CBCTAlign determines the **pairwise common image
support** between the baseline and each follow-up examination.

SSIM and NCC are computed within this common spatial support so that
non-overlapping background regions are not interpreted as longitudinal image
differences.

CBCTAlign also computes the **Multi-Criteria Anatomically Guided Pixel
Comparison (MCAGPC)** indicator, combining:

- Structural Similarity Index Measure (SSIM);
- normalized cross-correlation (NCC);
- an anatomical landmark-based spatial term.

In the current experimental configuration:

```text
SSIM weight:       0.5
NCC weight:        0.3
Anatomical weight: 0.2
ΔPmax:             2 mm
```

MCAGPC is used as a **descriptive engineering quality indicator**. It should
not be interpreted as an independently clinically validated registration
accuracy metric.


---

## Configuration

CBCTAlign supports optional environment variables to avoid hard-coded
machine-specific paths.

| Variable | Purpose | Default if unset |
|---|---|---|
| `CBCTALIGN_DATA_DIR` | Default directory for CBCT data and generated results | `~/CBCTAlign_data` |
| `ALI_CBCT_HOME` | Local ALI_CBCT installation used for landmark detection | `~/ALI_CBCT_home` |
| `CBCTALIGN_INIT` | Initialization: `multilandmark`, `ans`, `auto` or `geometry` | `multilandmark` |
| `CBCTALIGN_LMQC_DIR` | Folder of the landmark quality-control reports (`auto` mode) | none |
| `CBCTALIGN_ALI_MANIFEST` | ALI_CBCT manifest used by landmark quality control | none |
| `CBCTALIGN_STABLE_CONFIG` | Stable-region configuration (JSON) for regional refinement | none |
| `CBCTALIGN_MULTISTART` | 27-start rotation search (`0` disables it) | `1` |
| `CBCTALIGN_QC_SPLITHALF` | Split-half registration QC (`0` disables it) | `1` |
| `CBCTALIGN_QC_OUT` | Output folder of the QC reports | value of `CBCTALIGN_LMQC_DIR` |
| `CBCTALIGN_SAVE_ALIGNED` | Folder where the registered volumes are saved after registration | not saved |

Example:

```bash
export CBCTALIGN_DATA_DIR="$HOME/path/to/your/data"
export ALI_CBCT_HOME="$HOME/path/to/your/ALI_CBCT"
```

If these variables are not defined, CBCTAlign uses its default locations or
allows the corresponding files and folders to be selected through the
graphical interface.

---

## Output Structure

After registration and slice extraction, results are written under the selected
output directory using a structured organization.

Example:

```text
results/
├── T0_aligned.nii.gz
├── T1_aligned.nii.gz
├── T0/
│   ├── Axial/
│   │   ├── slice_000.png
│   │   ├── slice_001.png
│   │   └── ...
│   ├── Coronal/
│   │   ├── slice_000.png
│   │   └── ...
│   └── Sagittal/
│       ├── slice_000.png
│       └── ...
├── T1/
│   ├── Axial/
│   ├── Coronal/
│   └── Sagittal/
└── ...
```

Registered volumes are saved in NIfTI format, while corresponding
two-dimensional planes are exported as consistently named PNG series.

These outputs can be used for longitudinal quantitative analysis and as
preprocessed input for downstream deep-learning pipelines.

---

## Reproducing the Paper Results (v1.1)

The repository contains the scripts used for the revised article:

- `tools/registration_eval.py` — known-transformation experiment, comparison
  with elastix, bone-surface distance, MCAGPC sensitivity and common-support
  coverage;
- `tools/make_figure.py` — colour-fusion figures of registered pairs;
- `tools/export_dataset.py` — anonymized copy of a case;
- `reproduce/` — commands and settings used to recompute the Case 1 tables.

The anonymized Case 1 dataset will be deposited at Zenodo upon acceptance of
the article. Patient data are never stored in this repository.

---

## Research Scope

CBCTAlign is intended as a preprocessing and analysis framework for
longitudinal CBCT data.

The current evaluation is a technical proof of concept on two patients, with
no clinical validation. The software
establishes a common reference system, generates corresponding image regions,
and provides engineering quality indicators for longitudinal analysis.

MCAGPC and the post-registration anchor discrepancy should not be interpreted
as independent clinical validation of whole-volume registration accuracy.

---

## Contributing

Contributions are welcome. Please fork the repository and submit a pull
request.

### Contributors

- Jamila El Moubaraki
- Omar Boutkhoum ([ORCID](https://orcid.org/0000-0002-0945-7520))
- Hamid El Byad

Developed at the **LAROSERI Laboratory**, Department of Computer Science,
Faculty of Sciences, Chouaib Doukkali University, El Jadida, Morocco, in
collaboration with a dental clinic in Casablanca, Morocco.

---

## License

This project is licensed under the **MIT License**. See the [LICENSE](LICENSE)
file for details.

For questions, contact **elmoubaraki.jamila@ucd.ac.ma** or open an issue on the
[GitHub repository](https://github.com/elmoubarakijamila/CBCTAlign/issues).
