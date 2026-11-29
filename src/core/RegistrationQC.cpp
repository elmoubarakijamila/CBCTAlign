#include "RegistrationQC.h"
#include "CBCTVolume.h"
#include "Logger.h"
#include "RegistrationInitializerSelector.h"
#include "StableRegionBuilder.h"

#include <QJsonArray>

#include <itkImageRegionConstIterator.h>

#include <algorithm>
#include <map>
#include <set>

namespace CBCTAlign {
namespace {

double volumeCm3(RegistrationMaskType::Pointer m)
{
    if (!m) return 0.0;
    long long n = 0;
    itk::ImageRegionConstIterator<RegistrationMaskType> it(m, m->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) n += (it.Get() != 0);
    const auto sp = m->GetSpacing();
    return n * sp[0] * sp[1] * sp[2] / 1000.0;
}

QJsonArray matrixJson(const Eigen::Matrix4d& A)
{
    QJsonArray rows;
    for (int r = 0; r < 4; ++r) rows.append(QJsonArray{A(r, 0), A(r, 1), A(r, 2), A(r, 3)});
    return rows;
}

} // namespace

double RegistrationQC::maxDisplacementMm(const Eigen::Matrix4d& A, const Eigen::Matrix4d& B,
                                         const std::vector<Eigen::Vector3d>& pts)
{
    double worst = 0.0;
    for (const auto& p : pts) {
        const Eigen::Vector4d h(p.x(), p.y(), p.z(), 1.0);
        worst = std::max(worst, (A * h - B * h).head<3>().norm());
    }
    return worst;
}

RegistrationQC::SplitHalf RegistrationQC::splitHalf(
    RigidRegistration& reg, const CBCTVolume& fixed, const CBCTVolume& moving,
    RegistrationMaskType::Pointer pairMask, const RigidRegistration::Parameters& fineParams,
    const Eigen::Matrix4d& fullResult, const std::vector<Eigen::Vector3d>& roi)
{
    SplitHalf s;
    if (!pairMask) return s;
    const auto halves = StableRegionBuilder::splitHalves(pairMask);
    s.volumeCm3A = volumeCm3(halves.first);
    s.volumeCm3B = volumeCm3(halves.second);
    reg.setParameters(fineParams);
    const auto ra = reg.align(fixed, moving, halves.first);
    const auto rb = reg.align(fixed, moving, halves.second);
    s.ran = true;
    s.convergedA = ra.converged && ra.errorMessage.isEmpty();
    s.convergedB = rb.converged && rb.errorMessage.isEmpty();
    s.a = ra.transform;
    s.b = rb.transform;
    s.disagreementMm = maxDisplacementMm(s.a, s.b, roi);
    s.fullToAMm = maxDisplacementMm(fullResult, s.a, roi);
    s.fullToBMm = maxDisplacementMm(fullResult, s.b, roi);
    return s;
}

std::vector<RegistrationQC::CapturePoint> RegistrationQC::captureRange(
    RigidRegistration& reg, const CBCTVolume& fixed, const CBCTVolume& moving,
    const Eigen::Matrix4d& reference, const Eigen::Vector3d& center,
    const RigidRegistration::Parameters& coarseParams,
    const RigidRegistration::Parameters& fineParams,
    const std::function<RegistrationMaskType::Pointer(const Eigen::Matrix4d&)>& supportFn,
    const std::vector<Eigen::Vector3d>& roi, double successMm,
    const std::vector<double>& rotationsDeg, const std::vector<double>& translationsMm)
{
    std::vector<CapturePoint> out;
    auto runOne = [&](CapturePoint cp, const Eigen::Matrix4d& start) {
        auto pc = coarseParams;
        pc.initMethod = RigidRegistration::InitMethod::ExplicitTransform;
        pc.initialTransform = start;
        pc.saveTransformTfm = false;
        reg.setParameters(pc);
        const auto rc = reg.align(fixed, moving);
        if (!rc.errorMessage.isEmpty() || !rc.converged) {
            cp.note = rc.errorMessage.isEmpty() ? "coarse not converged" : rc.errorMessage;
        } else if (auto support = supportFn(rc.transform)) {
            auto pf = fineParams;
            pf.initialTransform = rc.transform;
            reg.setParameters(pf);
            const auto rf = reg.align(fixed, moving, support);
            cp.errorMm = maxDisplacementMm(rf.transform, reference, roi);
            cp.success = rf.converged && rf.errorMessage.isEmpty() && cp.errorMm <= successMm;
            if (!rf.converged) cp.note = "fine not converged";
        } else {
            cp.note = "insufficient common stable support";
        }
        Logger::instance().info(QString("[CAPTURE] %1 axis %2 %3%4: %5 (%6 mm)")
            .arg(cp.kind).arg(QString("xyz")[cp.axis]).arg(cp.sign > 0 ? "+" : "-")
            .arg(cp.magnitude).arg(cp.success ? "OK" : "FAIL " + cp.note)
            .arg(cp.errorMm, 0, 'f', 3));
        out.push_back(cp);
    };
    for (double m : rotationsDeg)
        for (int axis = 0; axis < 3; ++axis)
            for (int sign : {1, -1}) {
                Eigen::Vector3d ang = Eigen::Vector3d::Zero();
                ang[axis] = sign * m;
                CapturePoint cp;
                cp.kind = "rotation"; cp.axis = axis; cp.sign = sign; cp.magnitude = m;
                runOne(cp, reference * RegistrationInitializerSelector::rotationAbout(ang, center));
            }
    for (double m : translationsMm)
        for (int axis = 0; axis < 3; ++axis)
            for (int sign : {1, -1}) {
                Eigen::Matrix4d T = Eigen::Matrix4d::Identity();
                T(axis, 3) = sign * m;
                CapturePoint cp;
                cp.kind = "translation"; cp.axis = axis; cp.sign = sign; cp.magnitude = m;
                runOne(cp, reference * T);
            }
    return out;
}

RegistrationQC::CaptureSummary RegistrationQC::summarize(const std::vector<CapturePoint>& pts)
{
    CaptureSummary s;
    std::map<double, bool> trans;                       // magnitude -> all directions OK
    std::map<double, bool> rot[3];
    for (const auto& p : pts) {
        if (p.kind == "translation") {
            auto it = trans.emplace(p.magnitude, true).first;
            it->second = it->second && p.success;
        } else {
            auto it = rot[p.axis].emplace(p.magnitude, true).first;
            it->second = it->second && p.success;
        }
    }
    for (const auto& [m, ok] : trans) { if (!ok) break; s.translationMm = m; }
    for (int a = 0; a < 3; ++a)
        for (const auto& [m, ok] : rot[a]) { if (!ok) break; s.rotationDeg[a] = m; }
    return s;
}

RegistrationQC::Verdict RegistrationQC::verdict(
    bool fineConverged, double supportCm3, const SplitHalf& sh,
    const std::vector<Variant>& sensitivity, bool hasSurgicalRegion, const Thresholds& th)
{
    QStringList fail, warn;
    const double pass = th.passVoxels * th.voxelMm, failMm = th.failVoxels * th.voxelMm;
    if (!fineConverged) fail << "fine stable-region registration did not converge";
    if (supportCm3 < th.minVolumeCm3)
        fail << QString("common stable support %1 cm3 < %2 cm3").arg(supportCm3, 0, 'f', 2)
                    .arg(th.minVolumeCm3, 0, 'f', 2);
    if (sh.ran) {
        if (!sh.convergedA || !sh.convergedB)
            warn << "a split-half registration did not converge";
        else if (sh.disagreementMm > failMm)
            fail << QString("split-half disagreement %1 mm > %2 mm").arg(sh.disagreementMm, 0, 'f', 3)
                        .arg(failMm, 0, 'f', 2);
        else if (sh.disagreementMm > pass)
            warn << QString("split-half disagreement %1 mm > %2 mm").arg(sh.disagreementMm, 0, 'f', 3)
                        .arg(pass, 0, 'f', 2);
    }
    for (const auto& v : sensitivity) {
        if (!v.ok) warn << QString("sensitivity variant %1 failed: %2").arg(v.name, v.error);
        else if (v.displacementMm > pass)
            warn << QString("sensitive to %1: %2 mm > %3 mm").arg(v.name)
                        .arg(v.displacementMm, 0, 'f', 3).arg(pass, 0, 'f', 2);
    }
    if (!hasSurgicalRegion) warn << "no surgical site declared: nothing excluded from the stable region";
    Verdict v;
    v.status = !fail.isEmpty() ? "FAIL" : (!warn.isEmpty() ? "WARNING" : "PASS");
    v.reasons = fail + warn;
    return v;
}

QJsonObject RegistrationQC::toJson(const SplitHalf& s)
{
    return QJsonObject{
        {"ran", s.ran}, {"converged_a", s.convergedA}, {"converged_b", s.convergedB},
        {"volume_cm3_a", s.volumeCm3A}, {"volume_cm3_b", s.volumeCm3B},
        {"disagreement_mm", s.disagreementMm}, {"full_to_a_mm", s.fullToAMm},
        {"full_to_b_mm", s.fullToBMm}, {"a", matrixJson(s.a)}, {"b", matrixJson(s.b)}};
}

QJsonObject RegistrationQC::toJson(const Verdict& v)
{
    return QJsonObject{{"status", v.status}, {"reasons", QJsonArray::fromStringList(v.reasons)}};
}

QJsonObject RegistrationQC::toJson(const std::vector<Variant>& vs)
{
    QJsonObject o;
    for (const auto& v : vs)
        o[v.name] = QJsonObject{{"ok", v.ok}, {"displacement_mm", v.displacementMm},
                                {"volume_cm3", v.volumeCm3}, {"error", v.error}};
    return o;
}

QJsonObject RegistrationQC::toJson(const std::vector<CapturePoint>& pts, const CaptureSummary& s)
{
    QJsonArray a;
    for (const auto& p : pts)
        a.append(QJsonObject{{"kind", p.kind}, {"axis", QString(QString("xyz")[p.axis])},
                             {"sign", p.sign}, {"magnitude", p.magnitude},
                             {"success", p.success}, {"error_mm", p.errorMm}, {"note", p.note}});
    return QJsonObject{
        {"runs", a}, {"translation_capture_mm", s.translationMm},
        {"rotation_capture_deg", QJsonArray{s.rotationDeg.x(), s.rotationDeg.y(), s.rotationDeg.z()}}};
}

} // namespace CBCTAlign
