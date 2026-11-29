#ifndef PIPELINEMANAGER_H
#define PIPELINEMANAGER_H

#include <QObject>
#include <QStringList>
#include <memory>
#include <vector>

#include "CBCTVolume.h"
#include "RigidRegistration.h"
#include "CephalometricDetector.h"
#include "SlicePlaneCalculator.h"
#include "SliceExtractor.h"
#include "ValidationMetrics.h"
#include "LandmarkQualityEvaluator.h"
#include "StableRegionBuilder.h"
#include "StableRegionMask.h"
#include <map>

namespace CBCTAlign {

enum class PipelineStage {
    Loading, Preprocessing, Registration,
    LandmarkDetection, SliceExtraction, Validation, Finished
};

class PipelineManager : public QObject
{
    Q_OBJECT

public:

    struct RegistrationReport {
        int    timepoint = 0;
        double deltaLandmarkRaw = 0.0;
        double deltaLandmark = -1.0;
        double coarseMetric = 0.0;
        double finalMetric = 0.0;
        int    iterations = 0;
        bool   converged = false;
        bool   regionalRefinement = false;
        QString stableRegion;
        int    stableMaskVoxels = 0;
        qint64 elapsedMs = 0;
    };

    struct ExtractionReport {
        int    timepoints = 0;
        int    slicesPerOrientation = 0;
        int    totalSlices = 0;
        QString refLandmark;
        QString outputDir;
        bool   ok = false;
    };

    struct TimingReport {
        qint64 preprocessingMs = 0;
        std::vector<qint64> preprocessingPerVolumeMs;
        std::vector<qint64> registrationMs;
        qint64 extractionMs = 0;
        qint64 outputMs = 0;
        qint64 validationMs = 0;
        qint64 totalMs = 0;
        int extractedSlices = 0;
    };

    struct PairMetricRow {
        QString pair;
        QString orientation;
        int sliceIndex = -1;
        int anchorPlane = -1;
        double ssimCommon = 0.0;
        double nccCommon = 0.0;
        double mcagpc = 0.0;
        double deltaP = -1.0;
        double commonAreaFraction = 0.0;
        double ssimFull = 0.0;
        double nccFull = 0.0;
        QString initMode;
    };

    explicit PipelineManager(QObject* parent = nullptr);

    void setLoadedVolumes(const std::vector<std::shared_ptr<CBCTVolume>>& volumes);

    void runFullPipeline(const QStringList& cbctPaths,
                     const QString& outputDir,
                     const QString& refLandmark = "ANS",
                     double sliceDistance = 0.0,
                     int slicesPerOrientation = 167,
                     double sliceRangeMm = 25.0);

    void cancel();


    void setManualLandmarks(const std::vector<Landmark>& landmarks);

    void setManualLandmarksMulti(const std::vector<std::vector<Landmark>>& allTpLm);


    bool runRegistrationOnly(const QString& refLandmark = "ANS",
                             double deltaThresholdMm = 2.0);

    ExtractionReport runExtractionOnly(const QString& outputDir,
                                   const QString& refLandmark = "ANS",
                                   int slicesPerOrientation = 167,
                                   double sliceRangeMm = 25.0);


   std::vector<RegistrationReport> getRegistrationReports() const
{
    return m_registrationReports;
}

   TimingReport getTimingReport() const { return m_timingReport; }
bool hasManualLandmarks() const
{
    return m_useManualLandmarks;
}

std::vector<std::shared_ptr<CBCTVolume>> getAlignedVolumes() const
{
    return m_alignedVolumes;
}
    std::vector<Slice2D> getSlices() const { return m_slices; }
    std::vector<std::vector<Landmark>> getLandmarks() const { return m_landmarks; }

signals:
    void stageStarted(PipelineStage stage);
    void stageCompleted(PipelineStage stage, bool success);
    void progressUpdated(int percent, const QString& message);
    void pipelineFinished(bool success);

private:
    bool loadVolumes(const QStringList& paths);
    bool preprocessVolumes();
    bool registerVolumes();
    bool detectLandmarks();
    bool extractSlices(const QString& refLandmark, int numSlices, double rangeMm);
    bool validateSlices();
    bool saveResults(const QString& outputDir);


    void resetTimings();
    bool saveTimingsCsv(const QString& outputDir);
    bool savePairMetricsCsv(const QString& outputDir);
    bool saveRegistrationSummaryCsv(const QString& outputDir);

    QString findBestRefLandmark(const QString& requested) const;

    std::vector<std::shared_ptr<CBCTVolume>> m_volumes;
    std::vector<std::shared_ptr<CBCTVolume>> m_alignedVolumes;
    std::vector<std::vector<Landmark>> m_landmarks;
    std::vector<Slice2D> m_slices;

    bool m_volumesPreloaded = false;
    bool m_cancelled = false;


    bool m_useManualLandmarks = false;
    std::vector<Landmark> m_manualLandmarks;
    std::vector<std::vector<Landmark>> m_allTimepointLandmarks;  
    std::vector<RegistrationResult> m_registrationResults;      


    std::vector<RegistrationReport> m_registrationReports;
    TimingReport m_timingReport;
    std::vector<PairMetricRow> m_pairMetrics;
    QString m_initializationMode = "multilandmark";

    // CBCTALIGN_INIT=auto (definitions in PipelineManagerAutoInit.cpp)
    bool ensureLandmarkQc();
    bool autoInitialize(size_t i, RigidRegistration::Parameters& params);
    StableRegionMask::Result buildStableRegion(StableRegionMask::Parameters& stableParams);
    RegistrationMaskType::Pointer pairStableSupport(size_t i, RegistrationMaskType::Pointer omega,
                                                    const Eigen::Matrix4d& fixedToMoving, int* kept);
    bool registrationQc(size_t i, const RigidRegistration::Parameters& base,
                        const RegistrationResult& coarse, const RegistrationResult& fine,
                        RegistrationMaskType::Pointer pairMask,
                        const RigidRegistration::Parameters& fineParams);
    bool m_lmqcLoaded = false;
    QString m_lmqcPatient;
    LandmarkQualityEvaluator::Thresholds m_lmqcThresholds;
    LandmarkQualityEvaluator::Manifest m_aliManifest;
    std::vector<LandmarkQualityEvaluator::ScanReport> m_lmqcReports;
    StableRegionBuilder::Config m_stableCfg;
    StableRegionBuilder::Stats m_stableStats;
    RegistrationMaskType::Pointer m_stableOmega;
    std::map<size_t, RegistrationMaskType::Pointer> m_movingExclusion;
    std::map<QString, RegistrationMaskType::Pointer> m_stableVariants;

    double m_deltaThresholdMm = 2.0;

    RigidRegistration m_registration;
    CephalometricDetector m_detector;
    SlicePlaneCalculator m_planeCalc;
    SliceExtractor m_extractor;
    ValidationMetrics m_validator;
   double m_lastAlignedDeltaP = -1.0;

int m_anchorSliceIndex[3] = {-1, -1, -1};

QString m_outputDir;
};

} // namespace CBCTAlign
#endif
