/**
 * test_autoinit -- tests for CBCTALIGN_INIT=auto.
 *
 *   ./test_autoinit                 all tests (~5 min)
 *   ./test_autoinit --quick         skip the slow registration sweeps
 *   ./test_autoinit --decide DIR    C++ landmark QC on real ali_probe reports in
 *                                   DIR (<PATIENT>_T<i>_ali_qc.json); prints the
 *                                   decision per pair as JSON (parity with
 *                                   tools/probe_gates.py --json)
 */
#include "CBCTVolume.h"
#include "LandmarkQualityEvaluator.h"
#include "RegistrationInitializerSelector.h"
#include "RegistrationQC.h"
#include "RigidRegistration.h"
#include "StableRegionBuilder.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTemporaryDir>

#include <itkAffineTransform.h>
#include <itkMultiThreaderBase.h>
#include <itkImageRegionConstIteratorWithIndex.h>
#include <itkImageRegionIteratorWithIndex.h>
#include <itkLinearInterpolateImageFunction.h>
#include <itkResampleImageFilter.h>

#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <random>

using namespace CBCTAlign;
using LQE = LandmarkQualityEvaluator;
using Sel = RegistrationInitializerSelector;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond, msg)                                                         \
    do {                                                                         \
        if (cond) { ++g_pass; std::printf("  ok    %s\n", msg); }                \
        else { ++g_fail; std::printf("  FAIL  %s  (line %d)\n", msg, __LINE__); } \
    } while (0)

// ------------------------------------------------------------------ reports
struct Lm {
    bool found = true;
    Eigen::Vector3d p = Eigen::Vector3d::Zero();
    double dFace = 20.0;
    double spread = 0.0;
    int nOk = 5;
};
using LmMap = std::map<QString, Lm>;

static QString writeReport(const QString& path, const LmMap& lms)
{
    QJsonObject landmarks;
    for (const auto& [label, l] : lms) {
        QJsonObject r0{{"k", 0}};
        if (l.found) {
            r0["lps_mm"] = QJsonArray{l.p.x(), l.p.y(), l.p.z()};
            r0["d_face_mm"] = l.dFace;
            r0["nearest_face"] = "S";
        }
        const QJsonObject summary{{"n_ok", l.nOk}, {"n_starts", 5}, {"dispersion_mm", l.spread}};
        landmarks[label] = QJsonObject{{"status", "probed"}, {"summary", summary},
                                       {"runs", QJsonArray{r0}}};
    }
    const QJsonObject root{
        {"ali_commit", "2e959ee"}, {"landmarks", landmarks},
        {"params", QJsonObject{{"spacing", QJsonArray{1, 0.3}}}},
        {"fine_grid", QJsonObject{{"size_zyx", QJsonArray{267, 410, 410}},
                                  {"origin_lps_xyz", QJsonArray{-61.5, -61.35, -40.05}}}}};
    QFile f(path);
    f.open(QIODevice::WriteOnly);
    f.write(QJsonDocument(root).toJson());
    return path;
}

static Eigen::Matrix4d rigid(const Eigen::Vector3d& anglesDeg, const Eigen::Vector3d& t)
{
    Eigen::Matrix4d A = Sel::rotationAbout(anglesDeg, Eigen::Vector3d::Zero());
    A.block<3, 1>(0, 3) += t;
    return A;
}

static Eigen::Vector3d xf(const Eigen::Matrix4d& A, const Eigen::Vector3d& p)
{
    return A.block<3, 3>(0, 0) * p + A.block<3, 1>(0, 3);
}

// Non-coplanar cranio-maxillary-like configuration (LPS mm)
static const std::map<QString, Eigen::Vector3d> kPts = {
    {"A", {2, -40, 10}}, {"ANS", {1, -45, 18}}, {"PNS", {1, 8, 16}},
    {"LOr", {32, -28, 45}}, {"ROr", {-31, -27, 44}}};

static void testLandmarkQc(const QString& dir)
{
    std::printf("\n[landmark QC]\n");
    const LQE::Thresholds th;
    const Eigen::Matrix4d truth = rigid({4, -7, 3}, {1.5, -9.0, -23.0});

    LmMap t0, t1;
    for (const auto& [k, p] : kPts) {
        t0[k] = Lm{true, p, 20.0, 0.5};
        t1[k] = Lm{true, xf(truth, p), 20.0, 0.5};
    }
    t0["C2"] = Lm{true, {0, 30, -30}, 20.0, 0.0};   t1["C2"] = t0["C2"];
    t0["N"] = Lm{true, {0, -40, 39}, 0.7, 28.0};   t1["N"] = Lm{true, {0, -41, 36}, 3.3, 2.8};
    t0["S"] = Lm{true, {44, 36, 31}, 8.3, 0.0};    t1["S"] = t0["S"];
    t0["IF"] = Lm{false};                          t1["IF"] = Lm{true, {0, -30, 5}, 20.0, 0.6};
    LmMap t0b = t0;
    t0b["PNS"].spread = 3.0;                       // fails G3 in T0 only

    const auto r0 = LQE::evaluateScan(writeReport(dir + "/P_T0_ali_qc.json", t0), {}, th);
    const auto r1 = LQE::evaluateScan(writeReport(dir + "/P_T1_ali_qc.json", t1), {}, th);
    const auto r0b = LQE::evaluateScan(writeReport(dir + "/Q_T0_ali_qc.json", t0b), {}, th);
    CHECK(r0.loaded && r1.loaded && r0b.loaded, "probe reports parsed");
    CHECK(r0.hasGrid && std::abs(r0.gridMaxLps.z() - (-40.05 + 266 * 0.3)) < 1e-9,
          "probe grid extent read (frame check input)");
    CHECK(r0.find("C2")->verdict == LQE::Verdict::Exclude, "C2 excluded: not in rigid body (G1)");
    CHECK(r0.find("S")->verdict == LQE::Verdict::Reject &&
          r0.find("S")->reason.startsWith("incomplete_observation"),
          "S rejected by G2 although perfectly repeatable (0.0 mm spread)");
    CHECK(r0.find("N")->verdict == LQE::Verdict::Reject, "N rejected (0.7 mm from face)");
    CHECK(r0b.find("PNS")->verdict == LQE::Verdict::Reject &&
          r0b.find("PNS")->reason.startsWith("unstable"), "PNS rejected by G3 (3.0 mm spread)");
    CHECK(r0.find("IF")->verdict == LQE::Verdict::Reject &&
          r0.find("IF")->reason == "not_detected", "undetected IF reported, not dropped silently");

    // Patient-1-like: enough good landmarks -> landmark seed, exact recovery
    const auto d = LQE::decidePair(r0, r1, th);
    CHECK(d.useLandmarks && d.status == "VALID_LANDMARK_SET", "valid set -> landmark seed");
    CHECK(d.used == QStringList({"A", "ANS", "LOr", "PNS", "ROr"}), "used = 5 accepted common landmarks");
    CHECK((d.fixedToMoving - truth).cwiseAbs().maxCoeff() < 1e-9 && d.freMm < 1e-9,
          "weighted Kabsch recovers the known rigid transform exactly");
    CHECK(d.seedTranslation95Mm > 0 && d.seedRotation95Deg > 0, "seed uncertainty computed");
    const auto d2 = LQE::decidePair(r0, r1, th);
    CHECK(d2.fixedToMoving == d.fixedToMoving && d2.seedTranslation95Mm == d.seedTranslation95Mm &&
          d2.seedRotation95Deg == d.seedRotation95Deg, "decision bit-identical on repeat (deterministic)");

    // Declared exclusion (graft site)
    const auto r0x = LQE::evaluateScan(dir + "/P_T0_ali_qc.json", {"A", "ANS"}, th);
    CHECK(r0x.find("A")->reason == "declared_exclusion", "declared exclusion applied (G1)");
    CHECK(LQE::decidePair(r0x, r1, th).used == QStringList({"LOr", "PNS", "ROr"}),
          "excluded labels never reach Kabsch");

    // G5: one landmark moved 10 mm in Ti only
    LmMap t1o = t1;
    t1o["ROr"].p += Eigen::Vector3d(10, 0, 0);
    const auto r1o = LQE::evaluateScan(writeReport(dir + "/P_T1o.json", t1o), {}, th);
    const auto dO = LQE::decidePair(r0, r1o, th);
    CHECK(dO.g5Rejected == QStringList({"ROr"}) && dO.used.size() == 4,
          "G5 removes the outlier (ROr +10 mm), keeps 4");
    CHECK((dO.fixedToMoving - truth).cwiseAbs().maxCoeff() < 1e-9, "transform unaffected by the outlier");

    // Insufficient: only 2 common accepted
    LmMap s0, s1;
    for (const QString k : {"A", "PNS"}) { s0[k] = t0[k]; s1[k] = t1[k]; }
    const auto dI = LQE::decidePair(LQE::evaluateScan(writeReport(dir + "/I_T0.json", s0), {}, th),
                                    LQE::evaluateScan(writeReport(dir + "/I_T1.json", s1), {}, th), th);
    CHECK(!dI.useLandmarks && dI.status == "INSUFFICIENT_VALID_LANDMARKS",
          "2 landmarks -> INSUFFICIENT_VALID_LANDMARKS (fallback)");

    // Collinear: 3 accepted points on one line
    LmMap c0, c1;
    const std::vector<Eigen::Vector3d> line = {{0, -40, 10}, {0, -20, 10}, {0, 15, 10}};
    const QStringList cl = {"A", "ANS", "PNS"};
    for (int i = 0; i < 3; ++i) {
        c0[cl[i]] = Lm{true, line[i], 20.0, 0.2};
        c1[cl[i]] = Lm{true, xf(truth, line[i]), 20.0, 0.2};
    }
    const auto dC = LQE::decidePair(LQE::evaluateScan(writeReport(dir + "/C_T0.json", c0), {}, th),
                                    LQE::evaluateScan(writeReport(dir + "/C_T1.json", c1), {}, th), th);
    CHECK(!dC.useLandmarks && dC.status == "GEOMETRY_INSUFFICIENT", "collinear set -> GEOMETRY_INSUFFICIENT");

    // G6 gate with a capture range
    LQE::Thresholds tight = th;
    tight.tauTreMm = 0.01;
    CHECK(!LQE::decidePair(r0, r1, tight).useLandmarks, "seed uncertainty > capture range -> fallback");

    // CASE2-like: every candidate within 9.6 mm of the superior face
    LmMap b0, b1;
    for (const auto& [k, p] : kPts) {
        b0[k] = Lm{true, p, 5.5, 0.0};
        b1[k] = Lm{true, p, 4.0, 0.3};
    }
    const auto dB = LQE::decidePair(LQE::evaluateScan(writeReport(dir + "/B_T0.json", b0), {}, th),
                                    LQE::evaluateScan(writeReport(dir + "/B_T1.json", b1), {}, th), th);
    CHECK(!dB.useLandmarks && dB.commonAccepted.isEmpty(),
          "limited FOV: all border-pinned -> 0 accepted -> fallback");
}

// ------------------------------------------------------------------ phantom
static ImageType::Pointer makePhantom(unsigned seed)
{
    const unsigned nx = 112, ny = 112, nz = 88;
    const double sp = 0.8;
    auto img = ImageType::New();
    ImageType::RegionType region;
    region.SetSize({{nx, ny, nz}});
    img->SetRegions(region);
    ImageType::SpacingType spacing;
    spacing.Fill(sp);
    img->SetSpacing(spacing);
    ImageType::PointType origin;
    origin[0] = -(nx - 1.0) * sp / 2; origin[1] = -(ny - 1.0) * sp / 2; origin[2] = -(nz - 1.0) * sp / 2;
    img->SetOrigin(origin);
    img->Allocate();

    std::mt19937 rng(seed);
    std::normal_distribution<float> noise(0.0f, 40.0f);
    auto inEll = [](const Eigen::Vector3d& p, const Eigen::Vector3d& c, const Eigen::Vector3d& r) {
        return ((p - c).cwiseQuotient(r)).squaredNorm() <= 1.0;
    };
    itk::ImageRegionIteratorWithIndex<ImageType> it(img, region);
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        ImageType::PointType q;
        img->TransformIndexToPhysicalPoint(it.GetIndex(), q);
        const Eigen::Vector3d p(q[0], q[1], q[2]);
        float v = -1000.0f;                                            // air
        if (inEll(p, {0, 0, 0}, {40, 42, 30})) v = 0.0f;               // soft tissue
        if (inEll(p, {0, 0, 0}, {36, 38, 27}) && !inEll(p, {0, 0, 0}, {33, 35, 24}))
            v = 1200.0f;                                               // shell
        if ((p - Eigen::Vector3d(14, -22, -8)).norm() < 6.0) v = 1200.0f;
        if ((p - Eigen::Vector3d(-18, 10, 12)).norm() < 4.5) v = 1200.0f;
        if (std::abs(p.x()) < 20 && std::hypot(p.y() + 5, p.z() + 14) < 3.0) v = 1200.0f;  // "palate"
        if (std::abs(p.x() - 5) < 4 && std::abs(p.y() - 20) < 2 && std::abs(p.z() - 5) < 5) v = 900.0f;
        it.Set(v + noise(rng));
    }
    return img;
}

// moving(y) = fixed(T^-1 y)  =>  the registration must return T (fixed -> moving)
static ImageType::Pointer warp(ImageType::Pointer fixed, const Eigen::Matrix4d& T, unsigned seed)
{
    const Eigen::Matrix4d inv = T.inverse();
    auto affine = itk::AffineTransform<double, 3>::New();
    itk::AffineTransform<double, 3>::MatrixType M;
    itk::AffineTransform<double, 3>::OutputVectorType off;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) M(r, c) = inv(r, c);
        off[r] = inv(r, 3);
    }
    affine->SetMatrix(M);
    affine->SetOffset(off);
    auto rs = itk::ResampleImageFilter<ImageType, ImageType>::New();
    rs->SetInput(fixed);
    rs->SetTransform(affine);
    rs->SetInterpolator(itk::LinearInterpolateImageFunction<ImageType, double>::New());
    rs->SetReferenceImage(fixed);
    rs->UseReferenceImageOn();
    rs->SetDefaultPixelValue(-1000);
    rs->Update();
    ImageType::Pointer out = rs->GetOutput();
    std::mt19937 rng(seed);
    std::normal_distribution<float> noise(0.0f, 40.0f);
    itk::ImageRegionIteratorWithIndex<ImageType> it(out, out->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) it.Set(it.Get() + noise(rng));
    return out;
}

struct PipelineOut { Sel::Result sel; RegistrationResult fin; };

// The initializer's job is to land in the basin of the correct optimum. To
// test that independently of where the coarse optimizer happens to stop, the
// final run uses minStepLength 1e-4 (with the pipeline's 1e-3, even a start AT
// the truth stops ~0.7 mm away on this phantom: step-halving, not convergence).
static PipelineOut runAuto(const CBCTVolume& f, const CBCTVolume& m, const Eigen::Matrix4d* lmSeed)
{
    RigidRegistration reg;
    const RigidRegistration::Parameters base;          // pipeline defaults
    PipelineOut o;
    o.sel = Sel::run(reg, f, m, lmSeed, base, Sel::Parameters{});
    auto p = base;
    p.initMethod = RigidRegistration::InitMethod::ExplicitTransform;
    p.initialTransform = o.sel.best;
    p.minStepLength = 1e-4;
    p.maxIterations = 500;
    reg.setParameters(p);
    o.fin = reg.align(f, m);
    return o;
}

static void testPhantom()
{
    std::printf("\n[multi-start initializer on a synthetic phantom]\n");
    const Eigen::Matrix4d truth = rigid({12, -8, 6}, {6, -5, 7});   // 15.6 deg, 10.5 mm
    CBCTVolume fixed, moving;
    fixed.setITKImage(makePhantom(1));
    moving.setITKImage(warp(makePhantom(1), truth, 2));

    auto fg = RigidRegistration::computeForegroundMask(fixed);
    Eigen::Vector3d c, bmin, bmax;
    Sel::maskCentroidAndBounds(fg, c, bmin, bmax);
    const double voxel = 0.8;

    const auto a = runAuto(fixed, moving, nullptr);
    CHECK(a.sel.success && a.sel.seedSource == "FOREGROUND_CENTROID" && a.sel.candidates.size() == 27,
          "fallback: centroid seed + 27-start grid ran");
    const double eSeed = Sel::maxCornerDisplacementMm(a.sel.seed, truth, bmin, bmax);
    const double eBest = Sel::maxCornerDisplacementMm(a.sel.best, truth, bmin, bmax);
    const double eFin = Sel::maxCornerDisplacementMm(a.fin.transform, truth, bmin, bmax);
    std::printf("        max corner error: seed %.2f mm -> best start %.2f mm -> after coarse MI %.3f mm\n",
                eSeed, eBest, eFin);
    CHECK(eFin < voxel, "15.6 deg / 10.5 mm misalignment recovered within 1 voxel (0.8 mm)");

    // Reproducibility. ITK's thread pool sums partial results in a run-dependent
    // order (~1e-11 differences); with one thread the whole chain is bit-identical.
    itk::MultiThreaderBase::SetGlobalDefaultNumberOfThreads(1);
    const auto s1 = runAuto(fixed, moving, nullptr);
    const auto s2 = runAuto(fixed, moving, nullptr);
    itk::MultiThreaderBase::SetGlobalDefaultNumberOfThreads(itk::MultiThreaderBase::GetGlobalMaximumNumberOfThreads());
    CHECK(s1.sel.bestIndex == s2.sel.bestIndex && s1.sel.best == s2.sel.best &&
          s1.fin.transform == s2.fin.transform,
          "single-thread: two full runs bit-identical (ITK_GLOBAL_DEFAULT_NUMBER_OF_THREADS=1)");
    const auto b = runAuto(fixed, moving, nullptr);
    const double mt = Sel::maxCornerDisplacementMm(a.fin.transform, b.fin.transform, bmin, bmax);
    std::printf("        multi-thread run-to-run difference: %.2e mm (same start chosen: %s)\n",
                mt, a.sel.bestIndex == b.sel.bestIndex ? "yes" : "no");
    CHECK(a.sel.bestIndex == b.sel.bestIndex && mt < 0.01,
          "multi-thread: same start chosen, run-to-run difference < 0.01 mm");

    // Landmark seed that is right in translation but 12 deg off in rotation
    // (the CASE1 situation: midline landmarks, weak roll constraint)
    const Eigen::Matrix4d lmSeed = truth * Sel::rotationAbout({0, 12, 0}, c);
    const auto l = runAuto(fixed, moving, &lmSeed);
    const double eL = Sel::maxCornerDisplacementMm(l.fin.transform, truth, bmin, bmax);
    std::printf("        landmark seed error %.2f mm -> final %.3f mm\n",
                Sel::maxCornerDisplacementMm(lmSeed, truth, bmin, bmax), eL);
    CHECK(l.sel.seedSource == "LANDMARK" && eL < voxel, "landmark seed with 12 deg roll error recovered");

    // Grid justification: 25 deg about an oblique axis is outside the
    // single-start capture range on this phantom, inside the grid's.
    {
        const Eigen::Matrix4d t25 = rigid(Eigen::Vector3d(12, -8, 6).normalized() * 25.0, {6, -5, 7});
        CBCTVolume m25;
        m25.setITKImage(warp(makePhantom(1), t25, 2));
        Sel::Parameters off;
        off.multiStart = false;
        double err[2];
        for (int k = 0; k < 2; ++k) {
            RigidRegistration reg;
            const RigidRegistration::Parameters base;
            const auto sel = Sel::run(reg, fixed, m25, nullptr, base, k ? Sel::Parameters{} : off);
            auto p = base;
            p.initMethod = RigidRegistration::InitMethod::ExplicitTransform;
            p.initialTransform = sel.best;
            p.minStepLength = 1e-4;
            p.maxIterations = 500;
            reg.setParameters(p);
            err[k] = Sel::maxCornerDisplacementMm(reg.align(fixed, m25).transform, t25, bmin, bmax);
        }
        std::printf("        25 deg: seed only %.2f mm, with grid %.3f mm\n", err[0], err[1]);
        CHECK(err[0] > 4 * voxel && err[1] < voxel, "25 deg: single start fails, 27-start grid recovers");
    }

    const auto ev = RigidRegistration::evaluateMetric(fixed, moving, fg, truth, 4, 50);
    const auto evI = RigidRegistration::evaluateMetric(fixed, moving, fg, Eigen::Matrix4d::Identity(), 4, 50);
    CHECK(ev.ok && evI.ok && ev.value < evI.value, "re-scoring metric prefers the true transform");
}


// ------------------------------------------------------------------ provenance
static QString writeProvReport(const QString& path, const QJsonValue& commitFull,
                               const QJsonValue& dirty, const QMap<QString, QString>& md5A)
{
    writeReport(path, LmMap{{"A", Lm{true, {0, -40, 10}, 20.0, 0.0}}});
    QFile f(path);
    f.open(QIODevice::ReadOnly);
    QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    f.close();
    if (!commitFull.isUndefined()) root["ali_commit_full"] = commitFull;
    if (!dirty.isUndefined()) root["ali_dirty"] = dirty;
    QJsonObject lms = root["landmarks"].toObject();
    QJsonObject a = lms["A"].toObject();
    if (!md5A.isEmpty()) {
        QJsonObject mf;
        for (auto it = md5A.constBegin(); it != md5A.constEnd(); ++it)
            mf[it.key()] = QJsonObject{{"md5", it.value()}};
        a["model_files"] = mf;
    }
    lms["A"] = a;
    root["landmarks"] = lms;
    f.open(QIODevice::WriteOnly);
    f.write(QJsonDocument(root).toJson());
    return path;
}

static void testProvenance(const QString& dir)
{
    std::printf("\n[ALI provenance]\n");
    const QString full = "2e959ee26e00aaaabbbbccccddddeeeeffff0000";
    QFile mf(dir + "/manifest.json");
    mf.open(QIODevice::WriteOnly);
    mf.write(QJsonDocument(QJsonObject{{"ali_commit", full},
        {"models", QJsonObject{{"A", QJsonObject{{"1", QJsonObject{{"md5", "aaa1"}}},
                                                 {"0-3", QJsonObject{{"md5", "aaa3"}}}}}}}}).toJson());
    mf.close();
    LQE::Manifest m;
    QString err;
    CHECK(LQE::loadManifest(dir + "/manifest.json", m, err) && m.sha256.size() == 64, "manifest loaded, sha256 recorded");
    const LQE::Thresholds th;
    const QMap<QString, QString> good{{"1", "aaa1"}, {"0-3", "aaa3"}};
    auto prov = [&](const QString& name, const QJsonValue& c, const QJsonValue& d, const QMap<QString, QString>& md5) {
        return LQE::verifyProvenance(LQE::evaluateScan(writeProvReport(dir + "/" + name, c, d, md5), {}, th), m);
    };
    CHECK(prov("ok.json", full, false, good).isEmpty(), "frozen commit + clean tree + frozen md5 -> accepted");
    CHECK(!prov("md5.json", full, false, {{"1", "aaa1"}, {"0-3", "zzz9"}}).isEmpty(), "different model weights -> rejected");
    CHECK(!prov("dirty.json", full, true, good).isEmpty(), "modified ALI checkout -> rejected");
    CHECK(!prov("commit.json", QString("38070e3aaaa"), false, good).isEmpty(), "other ALI commit (38070e3) -> rejected");
    CHECK(prov("old.json", QJsonValue::Undefined, QJsonValue::Undefined, {}).size() >= 2,
          "report from the old probe (no md5, no tree state) -> rejected, asks for a re-run");
}

// ------------------------------------------------------------------ two-jaw phantom
// Maxilla (carrying the surgical site), mandible and a cervical vertebra, each a
// separate rigid body; soft-tissue envelope moves with the maxilla.
static const Eigen::Vector3d kGraft(14, -20, 4);

static float jawDensity(const Eigen::Vector3d& pu, const Eigen::Vector3d& pl,
                        const Eigen::Vector3d& pv, bool regenerated)
{
    auto ell = [](double x, double y, double a, double b) { return (x / a) * (x / a) + (y / b) * (y / b) <= 1.0; };
    float v = -1000.0f;
    if (pu.cwiseQuotient(Eigen::Vector3d(40, 44, 34)).squaredNorm() <= 1.0) v = 0.0f;
    bool bone = false;
    if (std::abs(pu.z() - 6) < 1.5 && ell(pu.x(), pu.y() + 4, 22, 26)) bone = true;                 // palate
    if (pu.z() >= 0 && pu.z() <= 10 && ell(pu.x(), pu.y() + 4, 24, 30) && !ell(pu.x(), pu.y() + 4, 18, 24))
        bone = true;                                                                              // alveolar ridge
    if ((pu - Eigen::Vector3d(17, -2, 14)).norm() < 5) bone = true;                                // buttress
    if (std::abs(pu.x()) < 4 && pu.y() > -28 && pu.y() < -18 && pu.z() > 10 && pu.z() < 14) bone = true;
    if (pl.z() >= -14 && pl.z() <= -3 && ell(pl.x(), pl.y() + 3, 25, 31) && !ell(pl.x(), pl.y() + 3, 19, 25))
        bone = true;                                                                              // mandible
    if ((pl - Eigen::Vector3d(0, -28, -12)).norm() < 6) bone = true;
    if (std::abs(std::abs(pl.x()) - 26) < 2.5 && pl.y() > 0 && pl.y() < 12 && pl.z() > -14 && pl.z() < -4) bone = true;
    if ((pl - Eigen::Vector3d(-16, 4, -10)).norm() < 4) bone = true;
    if (std::hypot(pv.x(), pv.y() - 34) < 7 && pv.z() > -30 && pv.z() < 10) v = std::max(v, 1100.0f);  // vertebra
    if (bone) v = 1200.0f;
    if ((pu - kGraft).norm() < 5) v = regenerated ? 1350.0f : 150.0f;   // defect at T0, new bone at Ti
    return v;
}

static ImageType::Pointer makeJaw(const Eigen::Matrix4d& U, const Eigen::Matrix4d& L, const Eigen::Matrix4d& V,
                                  bool regenerated, unsigned seed, unsigned nz = 88,
                                  const Eigen::Vector3d* metalAt = nullptr)
{
    const unsigned nx = 112, ny = 112;
    const double sp = 0.8;
    auto img = ImageType::New();
    ImageType::RegionType region;
    region.SetSize({{nx, ny, nz}});
    img->SetRegions(region);
    ImageType::SpacingType spacing;
    spacing.Fill(sp);
    img->SetSpacing(spacing);
    ImageType::PointType origin;
    origin[0] = -(nx - 1.0) * sp / 2; origin[1] = -(ny - 1.0) * sp / 2; origin[2] = -(88 - 1.0) * sp / 2;
    img->SetOrigin(origin);
    img->Allocate();
    const Eigen::Matrix4d Ui = U.inverse(), Li = L.inverse(), Vi = V.inverse();
    std::mt19937 rng(seed);
    std::normal_distribution<float> noise(0.0f, 40.0f);
    itk::ImageRegionIteratorWithIndex<ImageType> it(img, region);
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        ImageType::PointType q;
        img->TransformIndexToPhysicalPoint(it.GetIndex(), q);
        const Eigen::Vector3d y(q[0], q[1], q[2]);
        float v = jawDensity(xf(Ui, y), xf(Li, y), xf(Vi, y), regenerated);
        if (metalAt && (y - *metalAt).norm() < 2.0) v = 4000.0f;
        it.Set(v + noise(rng));
    }
    return img;
}

static StableRegionBuilder::Config jawConfig()
{
    StableRegionBuilder::Config c;
    c.referenceBody = "maxilla";
    StableRegionBuilder::Primitive above{"halfspace", {0, 0, 0}, {0, 0, 1}, 0};   // occlusal plane z = 0
    StableRegionBuilder::Primitive front{"halfspace", {0, 22, 0}, {0, -1, 0}, 0}; // anterior to the spine
    c.referencePrimitives = {above, front};
    c.exclusionPrimitives = {StableRegionBuilder::Primitive{"sphere", kGraft, {0, 0, 0}, 5.0}};
    return c;
}

static bool maskAt(StableRegionBuilder::MaskPointer m, const Eigen::Vector3d& p)
{
    StableRegionBuilder::MaskImageType::PointType q;
    q[0] = p.x(); q[1] = p.y(); q[2] = p.z();
    StableRegionBuilder::MaskImageType::IndexType idx;
    return m->TransformPhysicalPointToIndex(q, idx) && m->GetPixel(idx);
}

static void testStableRegion(const QString& dir)
{
    std::printf("\n[image-based stable region]\n");
    const Eigen::Matrix4d I = Eigen::Matrix4d::Identity();
    const Eigen::Vector3d metal(-14, -20, 5);
    CBCTVolume fixed;
    fixed.setITKImage(makeJaw(I, I, I, false, 11, 88, &metal));
    const auto cfg = jawConfig();
    const auto r = StableRegionBuilder::build(fixed, cfg);
    CHECK(r.success && r.stats.volumeCm3 > cfg.minVolumeCm3, "stable region built without any landmark");
    double minZ = 1e9, maxY = -1e9, minGraft = 1e9, minMetal = 1e9;
    itk::ImageRegionConstIteratorWithIndex<StableRegionBuilder::MaskImageType> it(r.mask, r.mask->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        if (!it.Get()) continue;
        StableRegionBuilder::MaskImageType::PointType q;
        r.mask->TransformIndexToPhysicalPoint(it.GetIndex(), q);
        const Eigen::Vector3d p(q[0], q[1], q[2]);
        minZ = std::min(minZ, p.z());
        maxY = std::max(maxY, p.y());
        minGraft = std::min(minGraft, (p - kGraft).norm());
        minMetal = std::min(minMetal, (p - metal).norm());
    }
    std::printf("        %.2f cm3, lowest z %.1f mm, most posterior y %.1f mm, closest to site %.1f mm, to metal %.1f mm\n",
                r.stats.volumeCm3, minZ, maxY, minGraft, minMetal);
    CHECK(minGraft >= 5.0 + cfg.exclusionMarginMm - 0.5, "nothing within site radius + 5 mm margin");
    CHECK(minZ >= -cfg.shellMm - 0.5, "mandible side excluded (only the 2 mm shell crosses the occlusal plane)");
    CHECK(maxY <= 22 + cfg.shellMm + 0.5, "cervical vertebra excluded by the declared reference body");
    CHECK(r.stats.metalComponents >= 1 && minMetal >= 2.0 + cfg.metalMarginMm - 0.5,
          "metal component found in T0 and removed with its margin");
    CHECK(maskAt(r.mask, {0, -4, 6}) && maskAt(r.mask, {17, -2, 14}), "palate and buttress kept");

    auto wrong = cfg;
    wrong.referencePrimitives = {StableRegionBuilder::Primitive{"halfspace", {0, 0, 0}, {0, 0, -1}, 0}};
    const auto rw = StableRegionBuilder::build(fixed, wrong);
    CHECK(!rw.success && rw.errorMessage.contains("not on the declared reference bone"),
          "site declared on the maxilla but reference declared as mandible -> refused");

    // Declaration file: RAS input converted to LPS; mandatory fields enforced
    const QString good = dir + "/stable.json";
    QFile f(good);
    f.open(QIODevice::WriteOnly);
    f.write(R"({"patient":"P","coordinate_system":"RAS",
      "reference":{"body":"maxilla","primitives":[{"type":"halfspace","point":[0,0,0],"normal":[0,0,1]},
                                                  {"type":"box","min":[-10,-20,0],"max":[30,40,20]}]},
      "surgical_site":{"primitives":[{"type":"sphere","center":[-14,20,4],"radius_mm":5}]},
      "parameters":{"exclusion_margin_mm":4,"metal":{"mode":"off"}}})");
    f.close();
    StableRegionBuilder::Config c;
    QString err;
    const bool ok = StableRegionBuilder::loadConfig(good, c, err);
    CHECK(ok && (c.exclusionPrimitives[0].a - kGraft).norm() < 1e-12 && c.exclusionMarginMm == 4.0 &&
          c.metalMode == "off" && c.sha256.size() == 64, "declaration parsed: RAS -> LPS, parameters, sha256");
    CHECK(ok && (c.referencePrimitives[1].a - Eigen::Vector3d(-30, -40, 0)).norm() < 1e-12 &&
          (c.referencePrimitives[1].b - Eigen::Vector3d(10, 20, 20)).norm() < 1e-12, "RAS box corners re-ordered in LPS");
    f.open(QIODevice::WriteOnly | QIODevice::Truncate);
    f.write(R"({"patient":"P","surgical_site":{"primitives":[]}})");
    f.close();
    CHECK(!StableRegionBuilder::loadConfig(good, c, err) && err.contains("reference"),
          "a declaration without a reference bone is refused");

    // Halves partition the mask
    const auto h = StableRegionBuilder::splitHalves(r.mask);
    long long na = 0, nb = 0, both = 0, n = 0;
    itk::ImageRegionConstIterator<StableRegionBuilder::MaskImageType> a(h.first, h.first->GetLargestPossibleRegion()),
        b(h.second, h.second->GetLargestPossibleRegion()), o(r.mask, r.mask->GetLargestPossibleRegion());
    for (a.GoToBegin(), b.GoToBegin(), o.GoToBegin(); !o.IsAtEnd(); ++a, ++b, ++o) {
        na += a.Get() != 0; nb += b.Get() != 0; both += a.Get() && b.Get(); n += o.Get() != 0;
    }
    CHECK(both == 0 && na + nb == n && na > n / 5 && nb > n / 5, "split halves are disjoint and cover the region");

    // Pair support: metal only in Ti, and a shorter Ti field of view
    const Eigen::Vector3d metalTi(-6, -30, 8);
    CBCTVolume movMetal, movShort;
    movMetal.setITKImage(makeJaw(I, I, I, true, 12, 88, &metalTi));
    movShort.setITKImage(makeJaw(I, I, I, true, 12, 60));
    long long kFull = 0, kMetal = 0, kShort = 0;
    StableRegionBuilder::pairSupport(fixed, movMetal, r.mask, I, nullptr, &kFull);
    auto excl = StableRegionBuilder::movingExclusion(movMetal, cfg);
    auto sm = StableRegionBuilder::pairSupport(fixed, movMetal, r.mask, I, excl, &kMetal);
    StableRegionBuilder::pairSupport(fixed, movShort, r.mask, I, nullptr, &kShort);
    CHECK(kMetal < kFull && !maskAt(sm, metalTi + Eigen::Vector3d(0, 0, 2.5)), "metal present only in Ti is excluded");
    CHECK(kShort < kFull && kShort > 0, "common-support intersection with a shorter Ti FOV");
}

// The failure mode: regeneration at the site, mouth opening (mandible) and head
// posture (vertebra) between visits. Truth = the maxilla's motion.
static void testJawGraftRegistration(bool quick)
{
    std::printf("\n[final refinement: whole FOV vs stable region, two-jaw phantom]\n");
    const Eigen::Matrix4d I = Eigen::Matrix4d::Identity();
    const Eigen::Matrix4d U = rigid({3, -2, 4}, {2, -3, 1.5});
    const Eigen::Matrix4d HL = Sel::rotationAbout({5, 0, 0}, {0, 14, -2});     // mouth opening
    const Eigen::Matrix4d HV = Sel::rotationAbout({4, 0, 0}, {0, 34, -10});    // head posture
    CBCTVolume fixed, moving;
    fixed.setITKImage(makeJaw(I, I, I, false, 11));
    moving.setITKImage(makeJaw(U, U * HL, U * HV, true, 12));

    RigidRegistration reg;
    const RigidRegistration::Parameters base;                 // coarse stage as in the pipeline
    reg.setParameters(base);
    const auto coarse = reg.align(fixed, moving);
    RigidRegistration::Parameters fine = base;                // fine stage as described
    fine.numberOfHistogramBins = 64;
    fine.samplingPercentage = 0.5;
    fine.maxIterations = 150;
    fine.maxStepLength = 0.5;
    fine.minStepLength = 0.0005;
    fine.shrinkFactors = {2, 1};
    fine.smoothingSigmas = {1.0, 0.0};
    fine.useFixedImageMask = false;
    fine.initMethod = RigidRegistration::InitMethod::ExplicitTransform;
    fine.initialTransform = coarse.transform;

    const double voxel = 0.8;
    auto runFine = [&](RegistrationMaskType::Pointer mask) {
        reg.setParameters(fine);
        return reg.align(fixed, moving, mask);
    };
    auto cfg = jawConfig();
    const auto omega = StableRegionBuilder::build(fixed, cfg);
    const auto roi = StableRegionBuilder::roiPoints(omega.stats);
    auto support = [&](StableRegionBuilder::MaskPointer om, const StableRegionBuilder::Config& c) {
        return StableRegionBuilder::pairSupport(fixed, moving, om, coarse.transform,
                                                StableRegionBuilder::movingExclusion(moving, c), nullptr);
    };
    const auto rWhole = runFine(RigidRegistration::computeForegroundMask(fixed));
    const auto rStable = runFine(support(omega.mask, cfg));
    auto noSite = cfg;
    noSite.exclusionPrimitives.clear();
    const auto omNoSite = StableRegionBuilder::build(fixed, noSite);
    const auto rNoSite = runFine(support(omNoSite.mask, noSite));
    auto bothJaws = cfg;
    bothJaws.referencePrimitives = {bothJaws.referencePrimitives[1]};   // drop the occlusal plane
    const auto omBoth = StableRegionBuilder::build(fixed, bothJaws);
    const auto rBoth = runFine(support(omBoth.mask, bothJaws));

    const double eCoarse = RegistrationQC::maxDisplacementMm(coarse.transform, U, roi);
    const double eWhole = RegistrationQC::maxDisplacementMm(rWhole.transform, U, roi);
    const double eStable = RegistrationQC::maxDisplacementMm(rStable.transform, U, roi);
    const double eNoSite = RegistrationQC::maxDisplacementMm(rNoSite.transform, U, roi);
    const double eBoth = RegistrationQC::maxDisplacementMm(rBoth.transform, U, roi);
    std::printf("        error at the surgical ROI vs the maxilla's true motion:\n"
                "          coarse (whole FOV)                         %6.3f mm\n"
                "          fine, whole FOV                            %6.3f mm\n"
                "          fine, maxilla + mandible, site excluded     %6.3f mm\n"
                "          fine, maxilla only, site NOT excluded       %6.3f mm\n"
                "          fine, maxilla only, site excluded (Omega)   %6.3f mm\n",
                eCoarse, eWhole, eBoth, eNoSite, eStable);
    CHECK(rStable.converged && eStable < voxel, "stable-region refinement within 1 voxel of the maxilla's motion");
    CHECK(eWhole > 3 * eStable, "whole-FOV refinement is pulled away by the other jaw and the spine (> 3x)");
    CHECK(eBoth > eStable, "mixing both jaws is worse than the declared host bone");

    // Registration QC on the stable-region result
    RegistrationQC::Thresholds th;
    th.voxelMm = voxel;
    const auto pairMask = support(omega.mask, cfg);
    const auto sh = RegistrationQC::splitHalf(reg, fixed, moving, pairMask, fine, rStable.transform, roi);
    const double volCm3 = [&] {
        long long n = 0;
        itk::ImageRegionConstIterator<RegistrationMaskType> it(pairMask, pairMask->GetLargestPossibleRegion());
        for (it.GoToBegin(); !it.IsAtEnd(); ++it) n += it.Get() != 0;
        return n * voxel * voxel * voxel / 1000.0;
    }();
    const auto v = RegistrationQC::verdict(rStable.converged, volCm3, sh, {}, true, th);
    std::printf("        split-half disagreement %.3f mm (halves %.1f / %.1f cm3) -> %s\n",
                sh.disagreementMm, sh.volumeCm3A, sh.volumeCm3B, v.status.toStdString().c_str());
    CHECK(sh.ran && sh.disagreementMm < voxel && v.status == "PASS", "split-half QC: halves agree, verdict PASS");
    RigidRegistration::Parameters fineWhole = fine;
    const auto shW = RegistrationQC::splitHalf(reg, fixed, moving, RigidRegistration::computeForegroundMask(fixed),
                                               fineWhole, rWhole.transform, roi);
    std::printf("        same check on the whole-FOV mask: disagreement %.3f mm\n", shW.disagreementMm);
    CHECK(shW.disagreementMm > sh.disagreementMm, "split-half flags the whole-FOV mask as less consistent");

    if (quick) return;
    // Capture-range machinery (miniature: 5 deg, 5 mm)
    Eigen::Vector3d c, bmin, bmax;
    Sel::maskCentroidAndBounds(RigidRegistration::computeForegroundMask(fixed), c, bmin, bmax);
    auto supportFn = [&](const Eigen::Matrix4d& T) -> RegistrationMaskType::Pointer {
        long long n = 0;
        auto m = StableRegionBuilder::pairSupport(fixed, moving, omega.mask, T,
                                                  StableRegionBuilder::movingExclusion(moving, cfg), &n);
        return n > 0 ? m : nullptr;
    };
    const auto pts = RegistrationQC::captureRange(reg, fixed, moving, rStable.transform, c, base, fine,
                                                  supportFn, roi, voxel, {5}, {5});
    const auto sum = RegistrationQC::summarize(pts);
    std::printf("        capture: translation %.0f mm, rotation x/y/z %.0f/%.0f/%.0f deg (%zu runs)\n",
                sum.translationMm, sum.rotationDeg.x(), sum.rotationDeg.y(), sum.rotationDeg.z(), pts.size());
    CHECK(pts.size() == 12 && sum.translationMm == 5 && sum.rotationDeg.minCoeff() == 5,
          "capture-range experiment runs and summarizes (5 deg / 5 mm recovered)");
}

static void testVerdict()
{
    std::printf("\n[registration QC verdict]\n");
    RegistrationQC::Thresholds th;                    // 0.3 mm voxel, PASS <= 1, FAIL > 2 voxels
    RegistrationQC::SplitHalf sh;
    sh.ran = sh.convergedA = sh.convergedB = true;
    sh.disagreementMm = 0.2;
    CHECK(RegistrationQC::verdict(true, 5.0, sh, {}, true, th).status == "PASS", "0.2 mm split-half -> PASS");
    sh.disagreementMm = 0.45;
    CHECK(RegistrationQC::verdict(true, 5.0, sh, {}, true, th).status == "WARNING", "0.45 mm -> WARNING");
    sh.disagreementMm = 0.9;
    CHECK(RegistrationQC::verdict(true, 5.0, sh, {}, true, th).status == "FAIL", "0.9 mm -> FAIL");
    sh.disagreementMm = 0.2;
    CHECK(RegistrationQC::verdict(false, 5.0, sh, {}, true, th).status == "FAIL", "fine not converged -> FAIL");
    CHECK(RegistrationQC::verdict(true, 1.0, sh, {}, true, th).status == "FAIL", "support 1 cm3 < 2 cm3 -> FAIL");
    RegistrationQC::Variant var;
    var.name = "margin_8mm"; var.ok = true; var.displacementMm = 0.5;
    CHECK(RegistrationQC::verdict(true, 5.0, sh, {var}, true, th).status == "WARNING", "sensitive to a parameter -> WARNING");
    CHECK(RegistrationQC::verdict(true, 5.0, sh, {}, false, th).status == "WARNING", "no surgical site declared -> WARNING");
}

// ------------------------------------------------------------------ --decide
static int decide(const QString& dirPath)
{
    const QDir dir(dirPath);
    const QRegularExpression re("^(.+)_T(\\d+)_ali_qc\\.json$");
    std::map<QString, std::map<int, QString>> byPatient;
    for (const QString& f : dir.entryList({"*_ali_qc.json"}, QDir::Files, QDir::Name)) {
        const auto m = re.match(f);
        if (m.hasMatch()) byPatient[m.captured(1)][m.captured(2).toInt()] = dir.filePath(f);
    }
    const LQE::Thresholds th;
    QJsonObject out;
    for (const auto& [patient, tps] : byPatient) {
        if (!tps.count(0)) continue;
        const auto r0 = LQE::evaluateScan(tps.at(0), {}, th);
        for (const auto& [t, path] : tps) {
            if (t == 0) continue;
            const auto ri = LQE::evaluateScan(path, {}, th);
            const auto d = LQE::decidePair(r0, ri, th);
            out[QString("%1_T0-T%2").arg(patient).arg(t)] = QJsonObject{
                {"T0", LQE::toJson(r0)}, {QString("T%1").arg(t), LQE::toJson(ri)},
                {"decision", LQE::toJson(d)}};
        }
    }
    std::printf("%s\n", QJsonDocument(out).toJson(QJsonDocument::Indented).constData());
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 3 && QString(argv[1]) == "--decide")
        return decide(argv[2]);
    const bool quick = argc == 2 && QString(argv[1]) == "--quick";
    QTemporaryDir tmp;
    testLandmarkQc(tmp.path());
    testProvenance(tmp.path());
    testVerdict();
    testStableRegion(tmp.path());
    testJawGraftRegistration(quick);
    if (!quick) testPhantom();
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
