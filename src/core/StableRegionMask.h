#ifndef STABLEREGIONMASK_H
#define STABLEREGIONMASK_H

#include <QString>
#include <QStringList>
#include <vector>

#include <itkImage.h>

#include "CBCTVolume.h"
#include "CephalometricDetector.h"

namespace CBCTAlign {

class StableRegionMask
{
public:
    using MaskImageType = itk::Image<unsigned char, 3>;
    using MaskPointer = MaskImageType::Pointer;

    struct Parameters {
        // auto | cranial | maxilla | mandible
        QString region = "auto";
        // Radius of the stable anatomical neighbourhood around each landmark.
        double radiusMm = 16.0;
        // Require at least this many stable anchors before regional refinement.
        int minLandmarks = 2;
        // Intersect the spatial landmark neighbourhood with an Otsu foreground
        // mask so air/background does not participate in the metric.
        bool intersectForeground = true;
        // Safety threshold. A tiny mask is rejected instead of silently running
        // an unstable regional registration.
        int minMaskVoxels = 1500;
    };

    struct Result {
        bool success = false;
        MaskPointer mask;
        QString selectedRegion;
        QStringList usedLandmarks;
        int voxelCount = 0;
        int totalVoxels = 0;
        double fraction = 0.0;
        double foregroundThreshold = 0.0;
        QString errorMessage;
    };

    static Result build(const CBCTVolume& fixed,
                        const std::vector<Landmark>& landmarks);
    static Result build(const CBCTVolume& fixed,
                        const std::vector<Landmark>& landmarks,
                        const Parameters& params);

    // Restrict a fixed-space stable mask to points that are actually inside
    // the moving FOV under the current fixed->moving transform. This is
    // essential for longitudinal CBCTs acquired with different FOVs.
    static MaskPointer intersectWithMovingSupport(
        const CBCTVolume& fixed,
        const CBCTVolume& moving,
        MaskPointer baseMask,
        const Eigen::Matrix4d& fixedToMoving,
        int* keptVoxels = nullptr);
};

} // namespace CBCTAlign

#endif // STABLEREGIONMASK_H
