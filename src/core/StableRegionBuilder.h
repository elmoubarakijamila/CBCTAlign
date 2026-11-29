#ifndef STABLEREGIONBUILDER_H
#define STABLEREGIONBUILDER_H

#include <Eigen/Dense>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <utility>
#include <vector>

#include <itkImage.h>

namespace CBCTAlign {

class CBCTVolume;

/**
 * Image-based stable region for the fine rigid refinement (fixed = T0 space).
 * Independent of ALI landmarks, so it is identical after landmark-seeded and
 * image-fallback initialization.
 *
 *   F   foreground of T0 (air excluded; same construction as the registration mask)
 *   B   bone of T0: I >= Otsu(F) * boneThresholdScale, opened (radius 1 voxel)
 *   R   declared anatomically stable subregion of the jaw that carries the surgical site.
 *       AMASSS MAX/MAND may be used as a starting segmentation, but unstable dental/
 *       dentoalveolar regions must be excluded or cropped according to the frozen protocol.
 *   S   declared surgical site (label mask and/or primitives; union)
 *   M   metal/saturation in T0: I >= metal threshold
 *
 *   Omega = dil(B, shell) ∩ dil(R, shell) \ dil(S, margin) \ dil(M, metalMargin)
 *
 * Per pair (pairSupport): Omega ∩ {x : T(x) inside Ti} \ {x : T(x) in dil(M_Ti)}.
 * Dilations are Euclidean (Maurer distance maps, physical units).
 * Every declared input lives in a JSON file written before registration.
 */
class StableRegionBuilder
{
public:
    using MaskImageType = itk::Image<unsigned char, 3>;
    using MaskPointer = MaskImageType::Pointer;

    struct Primitive {
        QString type;                   // sphere | box | halfspace
        Eigen::Vector3d a = Eigen::Vector3d::Zero();  // centre | min corner | point on plane
        Eigen::Vector3d b = Eigen::Vector3d::Zero();  // -      | max corner | normal (kept side)
        double radiusMm = 0.0;
        bool contains(const Eigen::Vector3d& p) const;
    };

    struct Config {
        QString path, sha256;
        QString patient, referenceBody, declaredBy, declaredOn, source;
        QString referenceMaskFile, referenceMaskSha256;
        QList<int> referenceLabels;               // empty: any non-zero voxel
        std::vector<Primitive> referencePrimitives;   // all must hold
        QString exclusionMaskFile, exclusionMaskSha256;
        QList<int> exclusionLabels;
        std::vector<Primitive> exclusionPrimitives;   // union
        double exclusionMarginMm = 5.0;
        double shellMm = 2.0;                     // 2 x sigma of the fine level (1.0 mm)
        double boneThresholdScale = 1.0;          // sensitivity analysis only
        QString metalMode = "quantile";           // quantile | absolute | off
        double metalValue = 0.999;                // quantile of T0 foreground, or gray value
        double metalMarginMm = 2.0;
        double metalMinComponentMm3 = 20.0;      // isolated bright voxels are noise, not metal
        double minVolumeCm3 = 2.0;
        double minSurgicalOnReference = 0.5;      // declared site must lie on the declared bone
    };

    struct Stats {
        double voxelVolumeMm3 = 0.0;
        double boneThreshold = 0.0;
        double metalThreshold = 0.0;
        int metalComponents = 0;
        double metalVolumeMm3 = 0.0;
        long long nForeground = 0, nBone = 0, nBoneShell = 0, nReference = 0;
        long long nAfterExclusion = 0, nFinal = 0;
        double volumeCm3 = 0.0;
        Eigen::Vector3d centroid = Eigen::Vector3d::Zero();
        Eigen::Vector3d principalSdMm = Eigen::Vector3d::Zero();   // ascending
        bool hasSurgicalRegion = false;
        double surgicalBoneOnReference = -1.0;
        Eigen::Vector3d roiMin = Eigen::Vector3d::Zero();   // where change is measured:
        Eigen::Vector3d roiMax = Eigen::Vector3d::Zero();   // surgical bbox (else Omega bbox)
    };

    struct Result {
        bool success = false;
        MaskPointer mask;
        Stats stats;
        QString errorMessage;
    };

    static bool loadConfig(const QString& path, Config& cfg, QString& error);
    static Result build(const CBCTVolume& fixed, const Config& cfg);

    // Metal of a moving scan, dilated, in its own grid (computed once per scan).
    static MaskPointer movingExclusion(const CBCTVolume& moving, const Config& cfg,
                                       double* threshold = nullptr, int* components = nullptr,
                                       double* volumeMm3 = nullptr);
    static MaskPointer pairSupport(const CBCTVolume& fixed, const CBCTVolume& moving,
                                   MaskPointer omega, const Eigen::Matrix4d& fixedToMoving,
                                   MaskPointer movingExcl, long long* kept = nullptr);

    // Two halves split by the plane through the centroid normal to the largest
    // principal axis.
    static std::pair<MaskPointer, MaskPointer> splitHalves(MaskPointer mask);
    static bool moments(MaskPointer mask, long long& n, Eigen::Vector3d& centroid,
                        Eigen::Matrix3d& covariance, Eigen::Vector3d& bmin, Eigen::Vector3d& bmax);
    static std::vector<Eigen::Vector3d> roiPoints(const Stats& s);   // 8 corners + centre
    static bool writeMask(MaskPointer mask, const QString& path);
    static QJsonObject toJson(const Config& c);
    static QJsonObject toJson(const Stats& s);
};

} // namespace CBCTAlign

#endif // STABLEREGIONBUILDER_H
