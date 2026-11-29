#include "RegistrationInitializerSelector.h"
#include "CBCTVolume.h"
#include "Logger.h"

#include <QJsonArray>

#include <itkImageRegionConstIteratorWithIndex.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace CBCTAlign {
namespace {

QJsonArray matrixJson(const Eigen::Matrix4d& A)
{
    QJsonArray rows;
    for (int r = 0; r < 4; ++r)
        rows.append(QJsonArray{A(r, 0), A(r, 1), A(r, 2), A(r, 3)});
    return rows;
}

} // namespace

bool RegistrationInitializerSelector::maskCentroidAndBounds(
    RegistrationMaskType::Pointer mask,
    Eigen::Vector3d& centroid, Eigen::Vector3d& bboxMin, Eigen::Vector3d& bboxMax)
{
    if (!mask) return false;
    Eigen::Vector3d sum = Eigen::Vector3d::Zero();
    bboxMin.setConstant(std::numeric_limits<double>::infinity());
    bboxMax.setConstant(-std::numeric_limits<double>::infinity());
    long long n = 0;
    itk::ImageRegionConstIteratorWithIndex<RegistrationMaskType> it(
        mask, mask->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        if (it.Get() == 0) continue;
        RegistrationMaskType::PointType p;
        mask->TransformIndexToPhysicalPoint(it.GetIndex(), p);
        const Eigen::Vector3d v(p[0], p[1], p[2]);
        sum += v;
        bboxMin = bboxMin.cwiseMin(v);
        bboxMax = bboxMax.cwiseMax(v);
        ++n;
    }
    if (n == 0) return false;
    centroid = sum / static_cast<double>(n);
    return true;
}

Eigen::Matrix4d RegistrationInitializerSelector::rotationAbout(
    const Eigen::Vector3d& anglesDeg, const Eigen::Vector3d& center)
{
    const Eigen::Vector3d a = anglesDeg * M_PI / 180.0;
    const Eigen::Matrix3d R =
        (Eigen::AngleAxisd(a.z(), Eigen::Vector3d::UnitZ()) *
         Eigen::AngleAxisd(a.y(), Eigen::Vector3d::UnitY()) *
         Eigen::AngleAxisd(a.x(), Eigen::Vector3d::UnitX())).toRotationMatrix();
    Eigen::Matrix4d P = Eigen::Matrix4d::Identity();
    P.block<3, 3>(0, 0) = R;
    P.block<3, 1>(0, 3) = center - R * center;
    return P;
}

double RegistrationInitializerSelector::maxCornerDisplacementMm(
    const Eigen::Matrix4d& A, const Eigen::Matrix4d& B,
    const Eigen::Vector3d& bboxMin, const Eigen::Vector3d& bboxMax)
{
    double worst = 0.0;
    for (int c = 0; c < 8; ++c) {
        const Eigen::Vector4d p((c & 1) ? bboxMax.x() : bboxMin.x(),
                                (c & 2) ? bboxMax.y() : bboxMin.y(),
                                (c & 4) ? bboxMax.z() : bboxMin.z(), 1.0);
        worst = std::max(worst, (A * p - B * p).head<3>().norm());
    }
    return worst;
}

RegistrationInitializerSelector::Result RegistrationInitializerSelector::run(
    RigidRegistration& registration,
    const CBCTVolume& fixed,
    const CBCTVolume& moving,
    const Eigen::Matrix4d* landmarkSeed,
    const RigidRegistration::Parameters& base,
    const Parameters& params)
{
    Result r;
    auto fgFixed = RigidRegistration::computeForegroundMask(fixed, base.maskAirThreshold);
    Eigen::Vector3d cf, bmin, bmax;
    if (!maskCentroidAndBounds(fgFixed, cf, bmin, bmax)) {
        r.errorMessage = "empty fixed foreground mask";
        return r;
    }
    r.rotationCenter = cf;

    if (landmarkSeed) {
        r.seed = *landmarkSeed;
        r.seedSource = "LANDMARK";
    } else {
        auto fgMoving = RigidRegistration::computeForegroundMask(moving, base.maskAirThreshold);
        Eigen::Vector3d cm, mmin, mmax;
        if (!maskCentroidAndBounds(fgMoving, cm, mmin, mmax)) {
            r.errorMessage = "empty moving foreground mask";
            return r;
        }
        r.seed = Eigen::Matrix4d::Identity();
        r.seed.block<3, 1>(0, 3) = cm - cf;   // fixed -> moving translation
        r.seedSource = "FOREGROUND_CENTROID";
    }
    Logger::instance().info(QString("[INIT] seed=%1, rotation centre=[%2, %3, %4] mm")
        .arg(r.seedSource).arg(cf.x(), 0, 'f', 2).arg(cf.y(), 0, 'f', 2).arg(cf.z(), 0, 'f', 2));

    if (!params.multiStart) {
        r.best = r.seed;
        r.seedToBestMm = 0.0;
        r.success = true;
        Logger::instance().info("[INIT] multi-start disabled: coarse MI starts from the seed");
        return r;
    }

    int index = 0;
    for (double ax : params.gridAnglesDeg)
        for (double ay : params.gridAnglesDeg)
            for (double az : params.gridAnglesDeg) {
                Candidate c;
                c.index = index++;
                c.anglesDeg = Eigen::Vector3d(ax, ay, az);
                c.start = r.seed * rotationAbout(c.anglesDeg, cf);

                auto p = base;
                p.initMethod = RigidRegistration::InitMethod::ExplicitTransform;
                p.initialTransform = c.start;
                p.shrinkFactors = params.shrinkFactors;
                p.smoothingSigmas = params.smoothingSigmasMm;
                p.maxIterations = params.maxIterations;
                p.minStepLength = params.minStepLength;
                p.samplingPercentage = params.samplingPercentage;
                p.computeInitialMetric = false;
                p.saveTransformTfm = false;
                registration.setParameters(p);

                const auto res = registration.align(fixed, moving, fgFixed);
                if (!res.errorMessage.isEmpty() || !res.transform.allFinite()) {
                    c.errorMessage = res.errorMessage.isEmpty() ? "non-finite transform"
                                                                : res.errorMessage;
                    r.candidates.push_back(c);
                    continue;
                }
                c.result = res.transform;
                c.iterations = res.iterations;
                c.stopCondition = res.stopCondition;

                const auto ev = RigidRegistration::evaluateMetric(
                    fixed, moving, fgFixed, c.result,
                    params.evaluationStrideVoxels, base.numberOfHistogramBins);
                c.ok = ev.ok;
                c.metric = ev.value;
                c.validPoints = ev.validPoints;
                c.totalPoints = ev.totalPoints;
                if (!ev.ok) c.errorMessage = ev.errorMessage;
                r.candidates.push_back(c);
            }
    registration.setParameters(base);

    int maxValid = 0;
    for (const auto& c : r.candidates)
        if (c.ok) maxValid = std::max(maxValid, c.validPoints);
    for (auto& c : r.candidates)
        c.eligible = c.ok && c.validPoints >= params.minOverlapRatio * maxValid;

    for (const auto& c : r.candidates)
        if (c.eligible && (r.bestIndex < 0 || c.metric < r.candidates[r.bestIndex].metric))
            r.bestIndex = c.index;
    if (r.bestIndex < 0) {
        r.errorMessage = "no eligible start (all short registrations failed)";
        return r;
    }
    r.best = r.candidates[r.bestIndex].result;

    for (const auto& c : r.candidates) {
        if (!c.eligible || c.index == r.bestIndex) continue;
        const double dist = maxCornerDisplacementMm(r.best, c.result, bmin, bmax);
        if (dist <= params.distinctMm) continue;
        if (r.secondIndex < 0 || c.metric < r.candidates[r.secondIndex].metric) {
            r.secondIndex = c.index;
            r.secondDistanceMm = dist;
        }
    }
    r.seedToBestMm = maxCornerDisplacementMm(r.seed, r.best, bmin, bmax);
    r.success = true;

    const auto& b = r.candidates[r.bestIndex];
    Logger::instance().info(QString(
        "[INIT] multi-start: best start #%1 (%2,%3,%4 deg) metric=%5 valid=%6/%7; "
        "seed->best %8 mm")
        .arg(b.index).arg(b.anglesDeg.x()).arg(b.anglesDeg.y()).arg(b.anglesDeg.z())
        .arg(b.metric, 0, 'f', 6).arg(b.validPoints).arg(b.totalPoints)
        .arg(r.seedToBestMm, 0, 'f', 2));
    if (r.secondIndex >= 0) {
        const auto& s = r.candidates[r.secondIndex];
        Logger::instance().info(QString(
            "[INIT] runner-up (distinct by %1 mm): start #%2 metric=%3 (gap %4)")
            .arg(r.secondDistanceMm, 0, 'f', 2).arg(s.index)
            .arg(s.metric, 0, 'f', 6).arg(s.metric - b.metric, 0, 'f', 6));
    } else {
        Logger::instance().info("[INIT] all eligible starts converged to the same solution");
    }
    return r;
}

QJsonObject RegistrationInitializerSelector::toJson(const Result& r)
{
    QJsonArray cands;
    for (const auto& c : r.candidates)
        cands.append(QJsonObject{
            {"index", c.index},
            {"angles_deg", QJsonArray{c.anglesDeg.x(), c.anglesDeg.y(), c.anglesDeg.z()}},
            {"ok", c.ok}, {"eligible", c.eligible}, {"metric", c.metric},
            {"valid_points", c.validPoints}, {"total_points", c.totalPoints},
            {"iterations", c.iterations}, {"stop", c.stopCondition},
            {"error", c.errorMessage}});
    QJsonObject o{
        {"success", r.success}, {"seed_source", r.seedSource},
        {"seed", matrixJson(r.seed)}, {"best", matrixJson(r.best)},
        {"rotation_center_lps_mm",
         QJsonArray{r.rotationCenter.x(), r.rotationCenter.y(), r.rotationCenter.z()}},
        {"best_index", r.bestIndex}, {"second_index", r.secondIndex},
        {"second_distance_mm", r.secondDistanceMm}, {"seed_to_best_mm", r.seedToBestMm},
        {"candidates", cands}, {"error", r.errorMessage}};
    if (r.bestIndex >= 0 && r.secondIndex >= 0)
        o["second_metric_gap"] = r.candidates[r.secondIndex].metric
                                 - r.candidates[r.bestIndex].metric;
    return o;
}

} // namespace CBCTAlign
