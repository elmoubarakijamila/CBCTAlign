#ifndef LANDMARKQUALITYEVALUATOR_H
#define LANDMARKQUALITYEVALUATOR_H

#include <Eigen/Dense>
#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <cmath>
#include <vector>

#include "CephalometricDetector.h"

namespace CBCTAlign {

/**
 * Automatic quality control of ALI-CBCT landmarks before rigid initialization.
 *
 * Input: the per-scan report written by tools/ali_probe.py, which runs ALI's
 * own agents from K seeded start points (k = 0 is ALI's own start, i.e. the
 * ALI CLI result). Thresholds are frozen; their derivations are in Methods.
 *
 * Per landmark (one scan):
 *   G0  detected from ALI's own start point (k = 0)
 *   G1  member of the cranio-maxillary rigid body and not declared excluded
 *   G2  >= rObsMm from every face of the scan (the agent's final view lay
 *       inside the image, i.e. the decision rested on real anatomy)
 *   G3  found from every start point, max pairwise spread <= tauSpreadMm
 * Per pair (T0 -> Ti):
 *   G5  largest subset whose inter-landmark distances are preserved
 *       (|d_ij(T0) - d_ij(Ti)| <= tauDistMm)
 *   G6  >= minLandmarks, non-degenerate (LandmarkRigidInitializer) and, when
 *       tauTreMm > 0, seed translation uncertainty (95th pct) <= tauTreMm
 *
 * tools/probe_gates.py is the Python reference; both must give the same
 * accepted sets and decisions on the same reports.
 */
class LandmarkQualityEvaluator
{
public:
    struct Thresholds {
        double rObsMm = 64 * 0.3 / 2.0;            // 9.6 mm: half the agent's fine view
        double tauSpreadMm = 2 * 4 * 0.3;          // 2.4 mm: Focus neighbourhood diameter
        double fleMm = 1.6;                        // pair-level FLE (Case 1 FRE, Fitzpatrick)
        double tauDistMm = 3.0 * std::sqrt(2.0 / 3.0) * 1.6;  // 3.9 mm: 3 sigma on d_ij difference
        int minLandmarks = 3;
        double tauTreMm = -1.0;                    // <= 0: uncertainty reported, not gated
        int monteCarloSamples = 2000;
        unsigned int monteCarloSeed = 20261122u;
    };

    enum class Verdict { Accept, Reject, Exclude };

    struct LandmarkVerdict {
        QString label;                 // ALI label as written by the probe
        Verdict verdict = Verdict::Reject;
        QString reason;
        bool hasPosition = false;
        Eigen::Vector3d lpsMm = Eigen::Vector3d::Zero();   // k = 0 result
        double dFaceMm = -1.0;
        QString nearestFace;
        double spreadMm = -1.0;
        int nOk = 0;
        int nStarts = 0;
    };

    struct ScanReport {
        bool loaded = false;
        QString path;
        QString errorMessage;
        QString aliCommit;
        QString aliCommitFull;
        int aliDirty = -1;             // -1 unknown (probe < v3), 0 clean, 1 modified
        QSet<QString> probedLabels;
        QMap<QString, QMap<QString, QString>> modelMd5;   // label -> scale -> md5
        bool hasGrid = false;          // physical extent of the scan ALI saw (LPS)
        Eigen::Vector3d gridMinLps = Eigen::Vector3d::Zero();
        Eigen::Vector3d gridMaxLps = Eigen::Vector3d::Zero();
        std::vector<LandmarkVerdict> landmarks;

        // Accepted landmarks; position = ALI k = 0 result, confidence =
        // FLE^2 / (FLE^2 + (spread/2)^2) in (0, 1].
        std::vector<Landmark> accepted(double fleMm) const;
        const LandmarkVerdict* find(const QString& label) const;
    };

    struct PairDecision {
        QString status;                // VALID_LANDMARK_SET | INSUFFICIENT_VALID_LANDMARKS
                                       // | GEOMETRY_INSUFFICIENT
        bool useLandmarks = false;
        QStringList commonAccepted;
        QStringList used;
        QStringList g5Rejected;
        Eigen::Matrix4d fixedToMoving = Eigen::Matrix4d::Identity();
        double rotationDeg = 0.0;
        double freMm = -1.0;           // unweighted RMS residual
        QMap<QString, double> residualsMm;
        QMap<QString, double> looRotationDeg;
        double seedTranslation95Mm = -1.0;
        double seedRotation95Deg = -1.0;
        QString message;
    };

    // Frozen ALI provenance (tools/make_ali_manifest.py): commit + model md5 set.
    struct Manifest {
        bool loaded = false;
        QString path, sha256, aliCommit;
        QMap<QString, QMap<QString, QString>> md5;          // label -> scale -> md5
    };
    static bool loadManifest(const QString& path, Manifest& m, QString& error);
    // Empty list = report produced by exactly the frozen ALI commit and models.
    static QStringList verifyProvenance(const ScanReport& r, const Manifest& m);

    static ScanReport evaluateScan(const QString& probeReportPath,
                                   const QSet<QString>& declaredExclusions,
                                   const Thresholds& th);
    static PairDecision decidePair(const ScanReport& fixed,
                                   const ScanReport& moving,
                                   const Thresholds& th);

    static const QSet<QString>& rigidBodyLabels();
    static QString verdictName(Verdict v);
    static double rotationAngleDeg(const Eigen::Matrix3d& R);

    static QJsonObject toJson(const ScanReport& r);
    static QJsonObject toJson(const PairDecision& d);
    static QJsonObject toJson(const Thresholds& th);
};

} // namespace CBCTAlign

#endif // LANDMARKQUALITYEVALUATOR_H
