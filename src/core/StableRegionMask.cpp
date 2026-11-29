#include "StableRegionMask.h"
#include "LandmarkRigidInitializer.h"
#include "Logger.h"

#include <QMap>
#include <QSet>

#include <itkImageRegionIterator.h>
#include <itkImageRegionConstIterator.h>
#include <itkOtsuThresholdImageFilter.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace CBCTAlign {
namespace {

using MaskImageType = StableRegionMask::MaskImageType;

QMap<QString, const Landmark*> mapByCanonicalId(
    const std::vector<Landmark>& landmarks)
{
    QMap<QString, const Landmark*> result;
    for (const auto& lm : landmarks) {
        const QString id = LandmarkRigidInitializer::canonicalId(lm);
        if (id.isEmpty())
            continue;
        if (!result.contains(id) || result[id]->confidence < lm.confidence)
            result[id] = &lm;
    }
    return result;
}

QStringList presentIds(const QMap<QString, const Landmark*>& byId,
                       const QStringList& candidates)
{
    QStringList present;
    for (const auto& id : candidates) {
        if (byId.contains(id))
            present << id;
    }
    return present;
}

QStringList chooseStableIds(const QMap<QString, const Landmark*>& byId,
                            QString requested,
                            int minLandmarks,
                            QString& selectedRegion)
{
    requested = requested.trimmed().toLower();

    // Regions intentionally avoid landmarks in the tooth-bearing alveolar area.
    // The goal is to use anatomically stable neighbourhoods and leave the graft/
    // regeneration site free to change biologically.
    // C2-C4 excluded: the cervical spine moves with head posture, not with the skull.
    const QStringList cranial = {"S", "N", "Ba", "RPo", "LPo"};
    const QStringList maxilla = {"ANS", "PNS", "ZR", "ZL", "RPo", "LPo"};
    const QStringList mandible = {"Me", "Pg"};

    auto choose = [&](const QString& name, const QStringList& candidates) {
        const QStringList ids = presentIds(byId, candidates);
        if (ids.size() >= minLandmarks) {
            selectedRegion = name;
            return ids;
        }
        return QStringList{};
    };

    if (requested == "cranial" || requested == "cranialbase")
        return choose("cranial", cranial);
    if (requested == "maxilla" || requested == "maxillary")
        return choose("maxilla", maxilla);
    if (requested == "mandible" || requested == "mandibular")
        return choose("mandible", mandible);

    // AUTO: prefer cranial base when sufficiently represented, then maxilla,
    // then mandible. This ordering follows the principle of using the most
    // remote/stable reference available in the common FOV.
    QStringList ids = choose("cranial", cranial);
    if (!ids.isEmpty()) return ids;
    ids = choose("maxilla", maxilla);
    if (!ids.isEmpty()) return ids;
    ids = choose("mandible", mandible);
    if (!ids.isEmpty()) return ids;

    selectedRegion = "none";
    return {};
}

} // namespace

StableRegionMask::Result StableRegionMask::build(
    const CBCTVolume& fixed,
    const std::vector<Landmark>& landmarks)
{
    return build(fixed, landmarks, Parameters{});
}

StableRegionMask::Result StableRegionMask::build(
    const CBCTVolume& fixed,
    const std::vector<Landmark>& landmarks,
    const Parameters& params)
{
    Result result;

    if (!fixed.isLoaded()) {
        result.errorMessage = "Fixed volume is not loaded";
        return result;
    }
    if (params.radiusMm <= 0.0) {
        result.errorMessage = "Stable-region radius must be > 0 mm";
        return result;
    }

    const auto byId = mapByCanonicalId(landmarks);
    QString selectedRegion;
    const QStringList ids = chooseStableIds(
        byId, params.region, params.minLandmarks, selectedRegion);

    if (ids.size() < params.minLandmarks) {
        result.errorMessage = QString(
            "Insufficient stable landmarks for region '%1': %2 found, %3 required")
            .arg(params.region)
            .arg(ids.size())
            .arg(params.minLandmarks);
        return result;
    }

    const auto image = fixed.getITKImage();
    const auto region = image->GetLargestPossibleRegion();
    const auto size = region.GetSize();
    const auto spacing = image->GetSpacing();

    auto mask = MaskImageType::New();
    mask->SetRegions(region);
    mask->CopyInformation(image);
    mask->Allocate();
    mask->FillBuffer(0);

    // Estimate a foreground threshold once. We only use it to remove obvious
    // background/air within the stable anatomical neighbourhoods.
    double otsuThreshold = 0.0;
    if (params.intersectForeground) {
        using OtsuType = itk::OtsuThresholdImageFilter<ImageType, MaskImageType>;
        auto otsu = OtsuType::New();
        otsu->SetInput(image);
        otsu->SetInsideValue(0);
        otsu->SetOutsideValue(1);
        otsu->Update();
        otsuThreshold = otsu->GetThreshold();
    }

    const double radiusSquared = params.radiusMm * params.radiusMm;

    // Paint a union of physical spheres around stable cephalometric landmarks.
    // Limiting iteration to an index bounding box keeps this inexpensive even
    // for large CBCT volumes.
    for (const QString& id : ids) {
        const Landmark* lm = byId.value(id, nullptr);
        if (!lm) continue;

        const Eigen::Vector3d p = lm->position;
        Eigen::Vector3i center = fixed.physicalToIndex(p);

        int rIndex[3];
        for (int d = 0; d < 3; ++d) {
            const double sp = std::max(1e-6, static_cast<double>(spacing[d]));
            rIndex[d] = static_cast<int>(std::ceil(params.radiusMm / sp)) + 1;
        }

        const int x0 = std::max(0, center.x() - rIndex[0]);
        const int y0 = std::max(0, center.y() - rIndex[1]);
        const int z0 = std::max(0, center.z() - rIndex[2]);
        const int x1 = std::min(static_cast<int>(size[0]) - 1, center.x() + rIndex[0]);
        const int y1 = std::min(static_cast<int>(size[1]) - 1, center.y() + rIndex[1]);
        const int z1 = std::min(static_cast<int>(size[2]) - 1, center.z() + rIndex[2]);

        for (int z = z0; z <= z1; ++z) {
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x) {
                    ImageType::IndexType idx;
                    idx[0] = x; idx[1] = y; idx[2] = z;

                    ImageType::PointType phys;
                    image->TransformIndexToPhysicalPoint(idx, phys);
                    const double dx = phys[0] - p.x();
                    const double dy = phys[1] - p.y();
                    const double dz = phys[2] - p.z();
                    if (dx*dx + dy*dy + dz*dz > radiusSquared)
                        continue;

                    if (params.intersectForeground &&
                        image->GetPixel(idx) <= otsuThreshold)
                        continue;

                    mask->SetPixel(idx, 1);
                }
            }
        }
    }

    int voxels = 0;
    itk::ImageRegionIterator<MaskImageType> it(mask, region);
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        if (it.Get() != 0)
            ++voxels;
    }

    const long long total = static_cast<long long>(size[0]) *
                            static_cast<long long>(size[1]) *
                            static_cast<long long>(size[2]);

    result.mask = mask;
    result.selectedRegion = selectedRegion;
    result.usedLandmarks = ids;
    result.voxelCount = voxels;
    result.totalVoxels = static_cast<int>(std::min<long long>(
        total, std::numeric_limits<int>::max()));
    result.fraction = total > 0 ? static_cast<double>(voxels) / total : 0.0;
    result.foregroundThreshold = otsuThreshold;

    if (voxels < params.minMaskVoxels) {
        result.errorMessage = QString(
            "Stable-region mask too small: %1 voxels (< %2)")
            .arg(voxels)
            .arg(params.minMaskVoxels);
        return result;
    }

    result.success = true;
    Logger::instance().info(QString(
        "[STABLE-ROI] region=%1 landmarks=[%2] radius=%3mm voxels=%4 (%5%) Otsu=%6")
        .arg(result.selectedRegion)
        .arg(result.usedLandmarks.join(","))
        .arg(params.radiusMm, 0, 'f', 1)
        .arg(result.voxelCount)
        .arg(result.fraction * 100.0, 0, 'f', 3)
        .arg(result.foregroundThreshold, 0, 'f', 2));

    return result;
}

StableRegionMask::MaskPointer StableRegionMask::intersectWithMovingSupport(
    const CBCTVolume& fixed,
    const CBCTVolume& moving,
    MaskPointer baseMask,
    const Eigen::Matrix4d& fixedToMoving,
    int* keptVoxels)
{
    if (keptVoxels) *keptVoxels = 0;
    if (!fixed.isLoaded() || !moving.isLoaded() || !baseMask)
        return nullptr;

    const auto fixedImage = fixed.getITKImage();
    const auto movingImage = moving.getITKImage();
    const auto movingRegion = movingImage->GetLargestPossibleRegion();
    const auto movingStart = movingRegion.GetIndex();
    const auto movingSize = movingRegion.GetSize();

    auto output = MaskImageType::New();
    output->SetRegions(baseMask->GetLargestPossibleRegion());
    output->CopyInformation(baseMask);
    output->Allocate();
    output->FillBuffer(0);

    itk::ImageRegionConstIterator<MaskImageType> src(
        baseMask, baseMask->GetLargestPossibleRegion());
    itk::ImageRegionIterator<MaskImageType> dst(
        output, output->GetLargestPossibleRegion());

    int kept = 0;
    for (src.GoToBegin(), dst.GoToBegin(); !src.IsAtEnd(); ++src, ++dst) {
        if (src.Get() == 0)
            continue;

        ImageType::PointType fixedPoint;
        fixedImage->TransformIndexToPhysicalPoint(src.GetIndex(), fixedPoint);
        Eigen::Vector4d pf(fixedPoint[0], fixedPoint[1], fixedPoint[2], 1.0);
        const Eigen::Vector4d pm = fixedToMoving * pf;

        ImageType::PointType movingPoint;
        movingPoint[0] = pm[0];
        movingPoint[1] = pm[1];
        movingPoint[2] = pm[2];

        itk::ContinuousIndex<double, 3> ci;
        if (!movingImage->TransformPhysicalPointToContinuousIndex(movingPoint, ci))
            continue;

        bool inside = true;
        for (int d = 0; d < 3; ++d) {
            const double lo = static_cast<double>(movingStart[d]);
            const double hi = lo + static_cast<double>(movingSize[d] - 1);
            if (ci[d] < lo || ci[d] > hi) {
                inside = false;
                break;
            }
        }
        if (!inside)
            continue;

        dst.Set(1);
        ++kept;
    }

    if (keptVoxels) *keptVoxels = kept;
    return output;
}

} // namespace CBCTAlign
