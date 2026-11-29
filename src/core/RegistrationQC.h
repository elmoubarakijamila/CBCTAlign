#ifndef REGISTRATIONQC_H
#define REGISTRATIONQC_H

#include <Eigen/Dense>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <functional>
#include <vector>

#include "RigidRegistration.h"

namespace CBCTAlign {

class CBCTVolume;

/**
 * Registration quality control on the final (stable-region) rigid transform.
 * All displacements are measured at the evaluation points where bone change is
 * analysed: the 8 corners + centre of the declared surgical-site bounding box
 * (StableRegionBuilder::roiPoints). Units: the fine-grid voxel (0.3 mm).
 */
class RegistrationQC
{
public:
    struct Thresholds {
        double voxelMm = 0.3;
        double passVoxels = 1.0;     // split-half / sensitivity agreement for PASS
        double failVoxels = 2.0;     // split-half disagreement beyond this: FAIL
        double minVolumeCm3 = 2.0;
    };

    struct SplitHalf {
        bool ran = false;
        bool convergedA = false, convergedB = false;
        double volumeCm3A = 0.0, volumeCm3B = 0.0;
        double disagreementMm = -1.0;      // half A vs half B at the ROI
        double fullToAMm = -1.0, fullToBMm = -1.0;
        Eigen::Matrix4d a = Eigen::Matrix4d::Identity(), b = Eigen::Matrix4d::Identity();
    };

    struct Variant {
        QString name;
        bool ok = false;
        double displacementMm = -1.0;      // vs the frozen-parameter result, at the ROI
        double volumeCm3 = 0.0;
        QString error;
    };

    struct CapturePoint {
        QString kind;                      // rotation | translation
        int axis = 0;                      // 0 = x (L), 1 = y (P), 2 = z (S), LPS
        int sign = 1;
        double magnitude = 0.0;            // deg or mm
        bool success = false;
        double errorMm = -1.0;             // final vs reference at the ROI
        QString note;
    };

    struct CaptureSummary {
        double translationMm = 0.0;        // largest magnitude with all 6 directions OK (and all below)
        Eigen::Vector3d rotationDeg = Eigen::Vector3d::Zero();   // per axis, both signs OK
    };

    struct Verdict {
        QString status;                    // PASS | WARNING | FAIL
        QStringList reasons;
    };

    // Fine registration on each half of the pair mask, same seed and parameters.
    static SplitHalf splitHalf(RigidRegistration& reg, const CBCTVolume& fixed,
                               const CBCTVolume& moving, RegistrationMaskType::Pointer pairMask,
                               const RigidRegistration::Parameters& fineParams,
                               const Eigen::Matrix4d& fullResult,
                               const std::vector<Eigen::Vector3d>& roi);

    // Perturb the reference transform (rotations about `center`, translations),
    // rerun coarse -> pair support -> fine, success if within `successMm` of the
    // reference at the ROI. supportFn(coarse) returns the pair stable mask.
    static std::vector<CapturePoint> captureRange(
        RigidRegistration& reg, const CBCTVolume& fixed, const CBCTVolume& moving,
        const Eigen::Matrix4d& reference, const Eigen::Vector3d& center,
        const RigidRegistration::Parameters& coarseParams,
        const RigidRegistration::Parameters& fineParams,
        const std::function<RegistrationMaskType::Pointer(const Eigen::Matrix4d&)>& supportFn,
        const std::vector<Eigen::Vector3d>& roi, double successMm,
        const std::vector<double>& rotationsDeg, const std::vector<double>& translationsMm);
    static CaptureSummary summarize(const std::vector<CapturePoint>& pts);

    static double maxDisplacementMm(const Eigen::Matrix4d& A, const Eigen::Matrix4d& B,
                                    const std::vector<Eigen::Vector3d>& pts);
    static Verdict verdict(bool fineConverged, double supportCm3, const SplitHalf& sh,
                           const std::vector<Variant>& sensitivity, bool hasSurgicalRegion,
                           const Thresholds& th);

    static QJsonObject toJson(const SplitHalf& s);
    static QJsonObject toJson(const Verdict& v);
    static QJsonObject toJson(const std::vector<Variant>& v);
    static QJsonObject toJson(const std::vector<CapturePoint>& v, const CaptureSummary& s);
};

} // namespace CBCTAlign

#endif // REGISTRATIONQC_H
