#ifndef REGISTRATIONINITIALIZERSELECTOR_H
#define REGISTRATIONINITIALIZERSELECTOR_H

#include <Eigen/Dense>
#include <QJsonObject>
#include <QString>
#include <vector>

#include "RigidRegistration.h"

namespace CBCTAlign {

class CBCTVolume;

/**
 * Deterministic multi-start search for the rigid seed of the coarse MI stage.
 *
 * Seed: the QC-validated landmark transform when available, otherwise the
 * translation between the foreground (Otsu) centroids of the two scans.
 * Around the seed, a grid of rotations (default {-10,0,+10} deg on each axis,
 * 27 starts) about the fixed foreground centroid is refined by a short
 * coarse Mattes-MI registration. Every result is then re-scored on ONE fixed,
 * regular point set inside the T0 foreground, so candidates are compared on
 * identical samples. Candidates whose number of valid samples falls below
 * minOverlapRatio x the best candidate's are ineligible (a transform must not
 * win by pushing samples out of the moving FOV). Lowest metric wins; ties go
 * to the lowest index. The best distinct runner-up is reported.
 */
class RegistrationInitializerSelector
{
public:
    struct Parameters {
        bool multiStart = true;
        std::vector<double> gridAnglesDeg = {-10.0, 0.0, 10.0};
        std::vector<int> shrinkFactors = {8, 4};
        std::vector<double> smoothingSigmasMm = {4.0, 2.0};
        int maxIterations = 100;
        // Short runs must reach the bottom of their basin, otherwise re-scoring
        // ranks optimizer stopping points instead of basins (with 1e-3 the
        // step-halving rule stops each level after ~10 iterations).
        double minStepLength = 1e-4;
        double samplingPercentage = 0.10;
        int evaluationStrideVoxels = 4;
        double minOverlapRatio = 0.9;
        double distinctMm = 0.6;          // two voxels at 0.3 mm
    };

    struct Candidate {
        int index = -1;
        Eigen::Vector3d anglesDeg = Eigen::Vector3d::Zero();
        Eigen::Matrix4d start = Eigen::Matrix4d::Identity();
        Eigen::Matrix4d result = Eigen::Matrix4d::Identity();
        bool ok = false;
        bool eligible = false;
        double metric = 0.0;              // re-scored, ITK convention (-MI)
        int validPoints = 0;
        int totalPoints = 0;
        int iterations = 0;
        QString stopCondition;
        QString errorMessage;
    };

    struct Result {
        bool success = false;
        QString seedSource;               // LANDMARK | FOREGROUND_CENTROID
        Eigen::Matrix4d seed = Eigen::Matrix4d::Identity();
        Eigen::Matrix4d best = Eigen::Matrix4d::Identity();
        Eigen::Vector3d rotationCenter = Eigen::Vector3d::Zero();
        int bestIndex = -1;
        int secondIndex = -1;             // best candidate distinct from the winner
        double secondDistanceMm = -1.0;
        double seedToBestMm = -1.0;       // how far the search moved the seed
        std::vector<Candidate> candidates;
        QString errorMessage;
    };

    // landmarkSeed == nullptr -> foreground-centroid seed.
    static Result run(RigidRegistration& registration,
                      const CBCTVolume& fixed,
                      const CBCTVolume& moving,
                      const Eigen::Matrix4d* landmarkSeed,
                      const RigidRegistration::Parameters& base,
                      const Parameters& params);

    static bool maskCentroidAndBounds(RegistrationMaskType::Pointer mask,
                                      Eigen::Vector3d& centroid,
                                      Eigen::Vector3d& bboxMin,
                                      Eigen::Vector3d& bboxMax);
    static Eigen::Matrix4d rotationAbout(const Eigen::Vector3d& anglesDeg,
                                         const Eigen::Vector3d& center);
    static double maxCornerDisplacementMm(const Eigen::Matrix4d& A,
                                          const Eigen::Matrix4d& B,
                                          const Eigen::Vector3d& bboxMin,
                                          const Eigen::Vector3d& bboxMax);
    static QJsonObject toJson(const Result& r);
};

} // namespace CBCTAlign

#endif // REGISTRATIONINITIALIZERSELECTOR_H
