#include "LandmarkQualityEvaluator.h"
#include "LandmarkRigidInitializer.h"

#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>

namespace CBCTAlign {
namespace {

double percentile(std::vector<double> v, double q)
{
    // numpy.percentile default (linear interpolation between order statistics)
    if (v.empty()) return -1.0;
    std::sort(v.begin(), v.end());
    const double h = (static_cast<double>(v.size()) - 1.0) * q;
    const size_t lo = static_cast<size_t>(std::floor(h));
    const size_t hi = std::min(lo + 1, v.size() - 1);
    return v[lo] + (h - static_cast<double>(lo)) * (v[hi] - v[lo]);
}

Eigen::Vector3d toVec3(const QJsonValue& value, bool* ok)
{
    const QJsonArray a = value.toArray();
    *ok = (a.size() == 3);
    if (!*ok) return Eigen::Vector3d::Zero();
    return Eigen::Vector3d(a[0].toDouble(), a[1].toDouble(), a[2].toDouble());
}

Landmark makeLandmark(const QString& label, const Eigen::Vector3d& p, double confidence)
{
    Landmark lm;
    lm.name = label;
    lm.abbreviation = label;
    lm.position = p;
    lm.confidence = confidence;
    lm.description = "ALI-CBCT k=0 (ali_probe)";
    return lm;
}

double confidenceFromSpread(double spreadMm, double fleMm)
{
    const double half = 0.5 * std::max(0.0, spreadMm);
    return (fleMm * fleMm) / (fleMm * fleMm + half * half);
}

// All k-subsets of {0..n-1} in lexicographic order (= itertools.combinations).
void combinations(int n, int k, std::vector<std::vector<int>>& out)
{
    std::vector<int> c(k);
    for (int i = 0; i < k; ++i) c[i] = i;
    while (true) {
        out.push_back(c);
        int i = k - 1;
        while (i >= 0 && c[i] == n - k + i) --i;
        if (i < 0) return;
        ++c[i];
        for (int j = i + 1; j < k; ++j) c[j] = c[j - 1] + 1;
    }
}

QJsonArray vecJson(const Eigen::Vector3d& v)
{
    return QJsonArray{v.x(), v.y(), v.z()};
}

} // namespace

const QSet<QString>& LandmarkQualityEvaluator::rigidBodyLabels()
{
    // Cranio-maxillary rigid body (ALI labels). Excluded by design: C2-C4
    // (cervical: head posture changes between visits), every mandibular label
    // (mouth opening), every tooth label (eruption, extraction, prosthesis).
    static const QSet<QString> labels = {
        "Ba", "S", "N", "RPo", "LPo", "RFZyg", "LFZyg", "RInfOr", "LInfOr",
        "LMZyg", "RMZyg", "RPF", "LPF", "PNS", "ANS", "A", "IF",
        "ROr", "LOr", "RNC", "LNC"};
    return labels;
}

QString LandmarkQualityEvaluator::verdictName(Verdict v)
{
    switch (v) {
    case Verdict::Accept:  return "ACCEPT";
    case Verdict::Exclude: return "EXCLUDE";
    default:               return "REJECT";
    }
}

double LandmarkQualityEvaluator::rotationAngleDeg(const Eigen::Matrix3d& R)
{
    const double c = std::clamp((R.trace() - 1.0) / 2.0, -1.0, 1.0);
    return std::acos(c) * 180.0 / M_PI;
}

std::vector<Landmark> LandmarkQualityEvaluator::ScanReport::accepted(double fleMm) const
{
    std::vector<Landmark> out;
    for (const auto& v : landmarks) {
        if (v.verdict == Verdict::Accept && v.hasPosition)
            out.push_back(makeLandmark(v.label, v.lpsMm,
                                       confidenceFromSpread(v.spreadMm, fleMm)));
    }
    return out;
}

const LandmarkQualityEvaluator::LandmarkVerdict*
LandmarkQualityEvaluator::ScanReport::find(const QString& label) const
{
    for (const auto& v : landmarks)
        if (v.label == label) return &v;
    return nullptr;
}

LandmarkQualityEvaluator::ScanReport LandmarkQualityEvaluator::evaluateScan(
    const QString& probeReportPath,
    const QSet<QString>& declaredExclusions,
    const Thresholds& th)
{
    ScanReport report;
    report.path = probeReportPath;

    QFile file(probeReportPath);
    if (!file.open(QIODevice::ReadOnly)) {
        report.errorMessage = QString("cannot open %1").arg(probeReportPath);
        return report;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    if (doc.isNull() || !doc.isObject()) {
        report.errorMessage = QString("JSON error in %1: %2")
                                  .arg(probeReportPath, err.errorString());
        return report;
    }
    const QJsonObject root = doc.object();
    if (!root.contains("landmarks")) {
        report.errorMessage = QString("%1 is not an ali_probe report").arg(probeReportPath);
        return report;
    }
    report.aliCommit = root.value("ali_commit").toString();
    report.aliCommitFull = root.value("ali_commit_full").toString();
    const QJsonValue dirty = root.value("ali_dirty");
    report.aliDirty = dirty.isBool() ? (dirty.toBool() ? 1 : 0) : -1;

    // Physical extent of the scan ALI saw: fine grid, LPS, identity direction.
    const QJsonObject grid = root.value("fine_grid").toObject();
    const QJsonArray sizeZyx = grid.value("size_zyx").toArray();
    bool originOk = false;
    const Eigen::Vector3d origin = toVec3(grid.value("origin_lps_xyz"), &originOk);
    const QJsonArray spacing = root.value("params").toObject().value("spacing").toArray();
    if (originOk && sizeZyx.size() == 3 && !spacing.isEmpty()) {
        const double sp = spacing.last().toDouble();
        const Eigen::Vector3d extent((sizeZyx[2].toDouble() - 1.0) * sp,
                                     (sizeZyx[1].toDouble() - 1.0) * sp,
                                     (sizeZyx[0].toDouble() - 1.0) * sp);
        report.gridMinLps = origin;
        report.gridMaxLps = origin + extent;
        report.hasGrid = true;
    }

    const QJsonObject lms = root.value("landmarks").toObject();
    for (auto it = lms.constBegin(); it != lms.constEnd(); ++it) {
        LandmarkVerdict v;
        v.label = it.key();
        const QJsonObject rec = it.value().toObject();
        const QJsonObject summary = rec.value("summary").toObject();
        const QJsonArray runs = rec.value("runs").toArray();
        const QJsonObject r0 = runs.isEmpty() ? QJsonObject{} : runs[0].toObject();
        if (rec.value("status").toString() == "probed") report.probedLabels.insert(v.label);
        const QJsonObject mf = rec.value("model_files").toObject();
        for (auto s = mf.constBegin(); s != mf.constEnd(); ++s)
            report.modelMd5[v.label][s.key()] = s.value().toObject().value("md5").toString();

        v.nOk = summary.value("n_ok").toInt(0);
        v.nStarts = summary.value("n_starts").toInt(0);
        const QJsonValue disp = summary.value("dispersion_mm");
        v.spreadMm = disp.isDouble() ? disp.toDouble()
                                     : std::numeric_limits<double>::infinity();
        bool posOk = false;
        v.lpsMm = toVec3(r0.value("lps_mm"), &posOk);
        v.hasPosition = posOk;
        v.dFaceMm = r0.value("d_face_mm").toDouble(-1.0);
        v.nearestFace = r0.value("nearest_face").toString();

        if (rec.value("status").toString() != "probed") {
            v.verdict = Verdict::Reject;
            v.reason = rec.value("status").toString("not_probed");
        } else if (!v.hasPosition) {
            v.verdict = Verdict::Reject;
            v.reason = "not_detected";
        } else if (!rigidBodyLabels().contains(v.label)) {
            v.verdict = Verdict::Exclude;
            v.reason = "not_rigid_body";
        } else if (declaredExclusions.contains(v.label)) {
            v.verdict = Verdict::Exclude;
            v.reason = "declared_exclusion";
        } else if (v.dFaceMm < th.rObsMm) {
            v.verdict = Verdict::Reject;
            v.reason = QString("incomplete_observation (%1 mm from %2 face)")
                           .arg(v.dFaceMm, 0, 'f', 1).arg(v.nearestFace);
        } else if (v.nOk < v.nStarts || v.spreadMm > th.tauSpreadMm) {
            v.verdict = Verdict::Reject;
            v.reason = QString("unstable (%1/%2 starts, spread %3 mm)")
                           .arg(v.nOk).arg(v.nStarts).arg(v.spreadMm, 0, 'f', 1);
        } else {
            v.verdict = Verdict::Accept;
            v.reason = QString("%1 mm from face, spread %2 mm")
                           .arg(v.dFaceMm, 0, 'f', 1).arg(v.spreadMm, 0, 'f', 1);
        }
        report.landmarks.push_back(v);
    }
    report.loaded = true;
    return report;
}

LandmarkQualityEvaluator::PairDecision LandmarkQualityEvaluator::decidePair(
    const ScanReport& fixed, const ScanReport& moving, const Thresholds& th)
{
    PairDecision d;
    d.status = "INSUFFICIENT_VALID_LANDMARKS";

    for (const auto& v : fixed.landmarks) {
        const LandmarkVerdict* m = moving.find(v.label);
        if (v.verdict == Verdict::Accept && m && m->verdict == Verdict::Accept)
            d.commonAccepted << v.label;
    }
    d.commonAccepted.sort();   // same order as sorted() in probe_gates.py
    if (d.commonAccepted.size() < 2) {
        d.message = QString("%1 common accepted landmark(s)").arg(d.commonAccepted.size());
        return d;
    }

    // G5: largest subset whose pairwise distances are preserved (exhaustive;
    // ties broken by the smallest worst-case difference, first in lexicographic order).
    const int n = d.commonAccepted.size();
    std::vector<Eigen::Vector3d> P0(n), P1(n);
    for (int i = 0; i < n; ++i) {
        P0[i] = fixed.find(d.commonAccepted[i])->lpsMm;
        P1[i] = moving.find(d.commonAccepted[i])->lpsMm;
    }
    std::vector<int> best;
    for (int k = n; k >= 2 && best.empty(); --k) {
        std::vector<std::vector<int>> subsets;
        combinations(n, k, subsets);
        double bestWorst = std::numeric_limits<double>::infinity();
        for (const auto& s : subsets) {
            double worst = 0.0;
            for (size_t a = 0; a < s.size(); ++a)
                for (size_t b = a + 1; b < s.size(); ++b)
                    worst = std::max(worst, std::abs((P0[s[a]] - P0[s[b]]).norm()
                                                     - (P1[s[a]] - P1[s[b]]).norm()));
            if (worst <= th.tauDistMm && worst < bestWorst) {
                bestWorst = worst;
                best = s;
            }
        }
    }
    for (int i : best) d.used << d.commonAccepted[i];
    for (const auto& l : d.commonAccepted)
        if (!d.used.contains(l)) d.g5Rejected << l;

    if (d.used.size() < th.minLandmarks) {
        d.message = QString("%1 landmark(s) after cross-time consistency (G5), %2 required")
                        .arg(d.used.size()).arg(th.minLandmarks);
        return d;
    }

    std::vector<Landmark> fixedLms, movingLms;
    for (const auto& l : d.used) {
        const auto* f = fixed.find(l);
        const auto* m = moving.find(l);
        fixedLms.push_back(makeLandmark(l, f->lpsMm, confidenceFromSpread(f->spreadMm, th.fleMm)));
        movingLms.push_back(makeLandmark(l, m->lpsMm, confidenceFromSpread(m->spreadMm, th.fleMm)));
    }
    LandmarkRigidInitializer::Parameters kp;
    kp.minLandmarks = th.minLandmarks;
    kp.minConfidence = 0.0;
    kp.useConfidenceWeights = true;

    const auto init = LandmarkRigidInitializer::estimateFixedToMoving(fixedLms, movingLms, kp);
    if (!init.success) {
        d.status = "GEOMETRY_INSUFFICIENT";
        d.message = init.errorMessage;
        return d;
    }
    d.fixedToMoving = init.transformFixedToMoving;
    const Eigen::Matrix3d R = d.fixedToMoving.block<3, 3>(0, 0);
    const Eigen::Vector3d t = d.fixedToMoving.block<3, 1>(0, 3);
    d.rotationDeg = rotationAngleDeg(R);
    double ss = 0.0;
    for (size_t i = 0; i < fixedLms.size(); ++i) {
        const double r = (R * fixedLms[i].position + t - movingLms[i].position).norm();
        d.residualsMm[d.used[static_cast<int>(i)]] = r;
        ss += r * r;
    }
    d.freMm = std::sqrt(ss / static_cast<double>(fixedLms.size()));

    // Leave-one-out: how far the seed rotation moves when one landmark is dropped.
    if (d.used.size() >= 4) {
        for (int j = 0; j < d.used.size(); ++j) {
            std::vector<Landmark> f2, m2;
            for (int i = 0; i < d.used.size(); ++i)
                if (i != j) { f2.push_back(fixedLms[i]); m2.push_back(movingLms[i]); }
            const auto r2 = LandmarkRigidInitializer::estimateFixedToMoving(f2, m2, kp);
            if (r2.success)
                d.looRotationDeg[d.used[j]] = rotationAngleDeg(
                    R.transpose() * r2.transformFixedToMoving.block<3, 3>(0, 0));
        }
    }

    // G6: seed uncertainty under the Fitzpatrick error model (isotropic FLE on
    // the moving landmarks), measured as in probe_gates.init_uncertainty:
    // moving -> fixed transform, translation error at the moving centroid.
    {
        const auto base = LandmarkRigidInitializer::estimateFixedToMoving(movingLms, fixedLms, kp);
        Eigen::Vector3d cx = Eigen::Vector3d::Zero();
        for (const auto& m : movingLms) cx += m.position;
        cx /= static_cast<double>(movingLms.size());
        const Eigen::Matrix3d B0 = base.transformFixedToMoving.block<3, 3>(0, 0);
        const Eigen::Vector3d b0 = base.transformFixedToMoving.block<3, 1>(0, 3);

        std::mt19937 rng(th.monteCarloSeed);
        std::normal_distribution<double> noise(0.0, th.fleMm / std::sqrt(3.0));
        std::vector<double> trans, rot;
        for (int s = 0; s < th.monteCarloSamples; ++s) {
            std::vector<Landmark> mp = movingLms;
            for (auto& m : mp)
                m.position += Eigen::Vector3d(noise(rng), noise(rng), noise(rng));
            const auto r = LandmarkRigidInitializer::estimateFixedToMoving(mp, fixedLms, kp);
            if (!r.success) continue;
            const Eigen::Matrix3d B = r.transformFixedToMoving.block<3, 3>(0, 0);
            const Eigen::Vector3d b = r.transformFixedToMoving.block<3, 1>(0, 3);
            trans.push_back(((B * cx + b) - (B0 * cx + b0)).norm());
            rot.push_back(rotationAngleDeg(B0.transpose() * B));
        }
        d.seedTranslation95Mm = percentile(trans, 0.95);
        d.seedRotation95Deg = percentile(rot, 0.95);
    }

    if (th.tauTreMm > 0.0 && d.seedTranslation95Mm > th.tauTreMm) {
        d.status = "GEOMETRY_INSUFFICIENT";
        d.message = QString("seed translation uncertainty %1 mm > capture range %2 mm")
                        .arg(d.seedTranslation95Mm, 0, 'f', 2).arg(th.tauTreMm, 0, 'f', 2);
        return d;
    }
    d.status = "VALID_LANDMARK_SET";
    d.useLandmarks = true;
    d.message = th.tauTreMm > 0.0 ? "all gates passed"
                                  : "all gates passed (G6 capture range not set: reported only)";
    return d;
}

bool LandmarkQualityEvaluator::loadManifest(const QString& path, Manifest& m, QString& error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) { error = QString("cannot open %1").arg(path); return false; }
    const QByteArray bytes = f.readAll();
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &pe);
    if (!doc.isObject()) { error = QString("%1: %2").arg(path, pe.errorString()); return false; }
    m = Manifest{};
    m.path = path;
    m.sha256 = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
    m.aliCommit = doc.object().value("ali_commit").toString();
    const QJsonObject models = doc.object().value("models").toObject();
    for (auto l = models.constBegin(); l != models.constEnd(); ++l) {
        const QJsonObject scales = l.value().toObject();
        for (auto s = scales.constBegin(); s != scales.constEnd(); ++s)
            m.md5[l.key()][s.key()] = s.value().toObject().value("md5").toString();
    }
    if (m.aliCommit.size() < 7 || m.md5.isEmpty()) {
        error = QString("%1: manifest needs ali_commit and models").arg(path);
        return false;
    }
    m.loaded = true;
    return true;
}

QStringList LandmarkQualityEvaluator::verifyProvenance(const ScanReport& r, const Manifest& m)
{
    QStringList p;
    const QString commit = r.aliCommitFull.isEmpty() ? r.aliCommit : r.aliCommitFull;
    if (commit.size() < 7)
        p << "no ALI commit recorded";
    else if (!m.aliCommit.startsWith(commit) && !commit.startsWith(m.aliCommit))
        p << QString("ALI commit %1 != frozen %2").arg(commit.left(12), m.aliCommit.left(12));
    if (r.aliDirty < 0)
        p << "ALI working-tree state not recorded (re-run tools/ali_probe.py v3)";
    else if (r.aliDirty > 0)
        p << "ALI checkout had modified tracked files";
    QStringList labels = r.probedLabels.values();
    labels.sort();
    for (const QString& l : labels) {
        if (!m.md5.contains(l)) { p << QString("%1: not in the frozen model set").arg(l); continue; }
        if (!r.modelMd5.contains(l)) {
            p << QString("%1: no model md5 recorded (re-run tools/ali_probe.py v3)").arg(l);
            continue;
        }
        for (auto s = m.md5[l].constBegin(); s != m.md5[l].constEnd(); ++s) {
            const QString got = r.modelMd5[l].value(s.key());
            if (got != s.value())
                p << QString("%1/%2: model md5 %3 != frozen %4").arg(l, s.key(),
                         got.isEmpty() ? QString("missing") : got.left(8), s.value().left(8));
        }
    }
    return p;
}

QJsonObject LandmarkQualityEvaluator::toJson(const Thresholds& th)
{
    return QJsonObject{
        {"r_obs_mm", th.rObsMm}, {"tau_spread_mm", th.tauSpreadMm},
        {"fle_mm", th.fleMm}, {"tau_dist_mm", th.tauDistMm},
        {"min_landmarks", th.minLandmarks}, {"tau_tre_mm", th.tauTreMm},
        {"monte_carlo_samples", th.monteCarloSamples},
        {"monte_carlo_seed", static_cast<qint64>(th.monteCarloSeed)}};
}

QJsonObject LandmarkQualityEvaluator::toJson(const ScanReport& r)
{
    QJsonObject lms;
    for (const auto& v : r.landmarks) {
        QJsonObject o{{"verdict", verdictName(v.verdict)}, {"reason", v.reason},
                      {"n_ok", v.nOk}, {"n_starts", v.nStarts}};
        if (v.hasPosition) {
            o["lps_mm"] = vecJson(v.lpsMm);
            o["d_face_mm"] = v.dFaceMm;
            o["nearest_face"] = v.nearestFace;
        }
        if (std::isfinite(v.spreadMm)) o["spread_mm"] = v.spreadMm;
        lms[v.label] = o;
    }
    return QJsonObject{{"report", r.path}, {"ali_commit", r.aliCommit},
                       {"ali_commit_full", r.aliCommitFull}, {"ali_dirty", r.aliDirty},
                       {"landmarks", lms}};
}

QJsonObject LandmarkQualityEvaluator::toJson(const PairDecision& d)
{
    QJsonArray A;
    for (int r = 0; r < 4; ++r)
        A.append(QJsonArray{d.fixedToMoving(r, 0), d.fixedToMoving(r, 1),
                            d.fixedToMoving(r, 2), d.fixedToMoving(r, 3)});
    QJsonObject res, loo;
    for (auto it = d.residualsMm.constBegin(); it != d.residualsMm.constEnd(); ++it)
        res[it.key()] = it.value();
    for (auto it = d.looRotationDeg.constBegin(); it != d.looRotationDeg.constEnd(); ++it)
        loo[it.key()] = it.value();
    return QJsonObject{
        {"status", d.status}, {"use_landmarks", d.useLandmarks}, {"message", d.message},
        {"common_accepted", QJsonArray::fromStringList(d.commonAccepted)},
        {"used", QJsonArray::fromStringList(d.used)},
        {"g5_rejected", QJsonArray::fromStringList(d.g5Rejected)},
        {"fixed_to_moving", A}, {"rotation_deg", d.rotationDeg}, {"fre_mm", d.freMm},
        {"residuals_mm", res}, {"loo_rotation_deg", loo},
        {"seed_translation95_mm", d.seedTranslation95Mm},
        {"seed_rotation95_deg", d.seedRotation95Deg}};
}

} // namespace CBCTAlign
