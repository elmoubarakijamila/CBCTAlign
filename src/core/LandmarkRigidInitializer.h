#ifndef LANDMARKRIGIDINITIALIZER_H
#define LANDMARKRIGIDINITIALIZER_H

#include <Eigen/Dense>
#include <QString>
#include <QStringList>
#include <vector>

#include "CephalometricDetector.h"

namespace CBCTAlign {

/**
 * Robust rigid initialization from corresponding cephalometric landmarks.
 *
 * IMPORTANT transform convention:
 * The returned affine maps FIXED (T0) physical coordinates to MOVING (Ti)
 * physical coordinates. This is the convention expected by ITK image
 * registration/resampling transforms (output/fixed -> input/moving).
 */
class LandmarkRigidInitializer
{
public:
    struct Parameters {
        int minLandmarks = 3;
        double minConfidence = 0.0;
        bool useConfidenceWeights = true;
        double minWeight = 0.05;
        double nonCollinearityRatio = 1e-4;
    };

    struct Result {
        bool success = false;
        Eigen::Matrix4d transformFixedToMoving = Eigen::Matrix4d::Identity();
        int matchedCount = 0;
        double weightedRmsMm = -1.0;
        QStringList usedLandmarks;
        QString errorMessage;
    };

    static Result estimateFixedToMoving(
        const std::vector<Landmark>& fixedLandmarks,
        const std::vector<Landmark>& movingLandmarks);

    static Result estimateFixedToMoving(
        const std::vector<Landmark>& fixedLandmarks,
        const std::vector<Landmark>& movingLandmarks,
        const Parameters& params);

    static QString canonicalId(const Landmark& landmark);
    static QString canonicalId(const QString& nameOrAbbreviation);
};

} // namespace CBCTAlign

#endif // LANDMARKRIGIDINITIALIZER_H
