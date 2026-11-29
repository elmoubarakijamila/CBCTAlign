/**
 * @file PipelineManager.cpp
 */
#include "PipelineManager.h"
#include "Logger.h"
#include "SliceNormalizer.h"
#include "LandmarkRigidInitializer.h"
#include "StableRegionMask.h"
#include <QMap>
#include <QPair>
#include <QElapsedTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTextStream>
#include <algorithm>
#include <cmath>
#include <QImage>
#include <QRect>
#include <QCoreApplication>
#include <numeric>
#include <limits>

namespace CBCTAlign {

// R2_R3_PATCH_V1_BEGIN
namespace {

const Landmark* findAnsLandmark(const std::vector<Landmark>& landmarks)
{
    for (const auto& lm : landmarks) {
        if (lm.name.compare("ANS", Qt::CaseInsensitive) == 0 ||
            lm.abbreviation.compare("AN", Qt::CaseInsensitive) == 0 ||
            lm.abbreviation.compare("ANS", Qt::CaseInsensitive) == 0) {
            return &lm;
        }
    }
    return nullptr;
}

QMap<QString, const Landmark*> landmarksByCanonicalId(
    const std::vector<Landmark>& landmarks)
{
    QMap<QString, const Landmark*> byId;
    for (const auto& lm : landmarks) {
        const QString id = LandmarkRigidInitializer::canonicalId(lm);
        if (id.isEmpty()) continue;
        if (!byId.contains(id) || byId[id]->confidence < lm.confidence)
            byId[id] = &lm;
    }
    return byId;
}

bool environmentFlag(const char* name, bool defaultValue)
{
    const QString value = qEnvironmentVariable(name).trimmed().toLower();
    if (value.isEmpty()) return defaultValue;
    if (value == "0" || value == "false" || value == "off" || value == "no")
        return false;
    if (value == "1" || value == "true" || value == "on" || value == "yes")
        return true;
    return defaultValue;
}

// Stable-region (regional) refinement after the coarse MI stage.
// - auto: always on, because the registration QC runs inside this stage.
// - multilandmark: on by default.
// - ans / geometry: off by default, so that the single-stage Case 1 protocol
//   described in the article (ANS or geometric-centre initialization, one
//   multi-resolution MI registration) is reproduced exactly.
// CBCTALIGN_REGIONAL=0|1 overrides the default for every mode except auto.
bool regionalRefinementEnabled(const QString& initializationMode)
{
    if (initializationMode == "auto")
        return true;
    const bool byDefault = (initializationMode == "multilandmark");
    return environmentFlag("CBCTALIGN_REGIONAL", byDefault);
}

StableRegionMask::Parameters stableMaskParametersFromEnvironment()
{
    StableRegionMask::Parameters p;
    const QString region = qEnvironmentVariable("CBCTALIGN_STABLE_REGION").trimmed();
    if (!region.isEmpty()) p.region = region;

    bool ok = false;
    const double radius = qEnvironmentVariable("CBCTALIGN_STABLE_RADIUS_MM").toDouble(&ok);
    if (ok && radius > 0.0) p.radiusMm = radius;
    return p;
}

RigidRegistration::Parameters fineRegistrationParameters(
    const RigidRegistration::Parameters& base,
    const Eigen::Matrix4d& coarseTransform)
{
    auto p = base;
    p.initMethod = RigidRegistration::InitMethod::MultiLandmark;
    p.initialTransform = coarseTransform;
    p.initialTranslation = Eigen::Vector3d::Zero();
    p.numberOfHistogramBins = std::max(64, base.numberOfHistogramBins);
    p.samplingPercentage = std::max(0.50, base.samplingPercentage);
    p.maxIterations = std::min(150, std::max(80, base.maxIterations));
    p.maxStepLength = std::min(0.5, base.maxStepLength);
    p.minStepLength = std::min(0.0005, base.minStepLength);
    p.shrinkFactors = {2, 1};
    p.smoothingSigmas = {1.0, 0.0};
    // The explicit stable mask supplied to align() replaces the generic air mask.
    p.useFixedImageMask = false;
    return p;
}

QRect contentBoundingRect(const QImage& input, int threshold = 8)
{
    if (input.isNull())
        return QRect();

    const QImage gray = input.convertToFormat(QImage::Format_Grayscale8);
    int minX = gray.width();
    int minY = gray.height();
    int maxX = -1;
    int maxY = -1;

    for (int y = 0; y < gray.height(); ++y) {
        const uchar* row = gray.constScanLine(y);
        for (int x = 0; x < gray.width(); ++x) {
            if (row[x] > threshold) {
                minX = std::min(minX, x);
                minY = std::min(minY, y);
                maxX = std::max(maxX, x);
                maxY = std::max(maxY, y);
            }
        }
    }

    if (maxX < minX || maxY < minY)
        return QRect();

    return QRect(minX, minY, maxX - minX + 1, maxY - minY + 1);
}

Slice2D cropSlice2D(const Slice2D& input, const QRect& requested)
{
    const QRect bounds(0, 0, input.width, input.height);
    const QRect rect = requested.intersected(bounds);

    if (!rect.isValid() || rect.width() <= 0 || rect.height() <= 0)
        return Slice2D{};

    Slice2D output = input;
    output.width = rect.width();
    output.height = rect.height();
    output.data.resize(
        static_cast<size_t>(output.width) * output.height
    );

    for (int y = 0; y < output.height; ++y) {
        for (int x = 0; x < output.width; ++x) {
            const size_t srcIndex =
                static_cast<size_t>(rect.y() + y) * input.width
                + (rect.x() + x);
            const size_t dstIndex =
                static_cast<size_t>(y) * output.width + x;
            output.data[dstIndex] = input.data[srcIndex];
        }
    }

    return output;
}

double metricMean(const std::vector<double>& values)
{
    if (values.empty())
        return 0.0;
    return std::accumulate(values.begin(), values.end(), 0.0) / values.size();
}

double metricSampleSd(const std::vector<double>& values)
{
    if (values.size() < 2)
        return 0.0;
    const double mean = metricMean(values);
    double sum = 0.0;
    for (const double value : values) {
        const double d = value - mean;
        sum += d * d;
    }
    return std::sqrt(sum / static_cast<double>(values.size() - 1));
}

} // namespace
// R2_R3_PATCH_V1_END


PipelineManager::PipelineManager(QObject* parent)
    : QObject(parent)
{
}


void PipelineManager::resetTimings()
{
    m_timingReport = TimingReport{};
}

bool PipelineManager::saveTimingsCsv(const QString& outputDir)
{
    qint64 registrationTotalMs = 0;
    for (const qint64 ms : m_timingReport.registrationMs)
        registrationTotalMs += ms;

    m_timingReport.totalMs =
        m_timingReport.preprocessingMs
        + registrationTotalMs
        + m_timingReport.extractionMs
        + m_timingReport.outputMs
        + m_timingReport.validationMs;

    const QString csvPath = QDir(outputDir).filePath("timings.csv");
    QFile file(csvPath);

    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        Logger::instance().error(
            QString("Impossible d'ecrire le fichier de temps: %1")
                .arg(csvPath));
        return false;
    }

    QTextStream out(&file);
    out << "stage,item,duration_ms,duration_s,details\n";

    auto writeRow = [&out](const QString& stage,
                           const QString& item,
                           qint64 durationMs,
                           const QString& details)
    {
        out << stage << ','
            << item << ','
            << durationMs << ','
            << QString::number(durationMs / 1000.0, 'f', 3) << ','
            << details << '\n';
    };

    for (size_t i = 0;
         i < m_timingReport.preprocessingPerVolumeMs.size();
         ++i) {
        writeRow(
            "preprocessing_volume",
            QString("T%1").arg(i),
            m_timingReport.preprocessingPerVolumeMs[i],
            "resampling_0.3mm_plus_median_3x3x3");
    }

    writeRow(
        "preprocessing_total",
        "T0_to_T3",
        m_timingReport.preprocessingMs,
        "four_CBCT_volumes");

    for (size_t i = 0; i < m_timingReport.registrationMs.size(); ++i) {
        writeRow(
            "registration",
            QString("T%1_to_T0").arg(i + 1),
            m_timingReport.registrationMs[i],
            "rigid_optimization_plus_resampling_to_T0_grid");
    }

    writeRow(
        "slice_extraction",
        "all_timepoints",
        m_timingReport.extractionMs,
        QString("%1_slices").arg(m_timingReport.extractedSlices));

    writeRow(
        "normalization_and_export",
        "all_timepoints",
        m_timingReport.outputMs,
        "common_FOV_plus_NIfTI_and_PNG_export");

    writeRow(
        "validation_metrics",
        "all_timepoints",
        m_timingReport.validationMs,
        "landmark_and_MCAGPC_metrics");

    writeRow(
        "core_workflow_total",
        "all_timepoints",
        m_timingReport.totalMs,
        "excludes_interactive_loading_and_optional_ALI_CBCT");

    file.close();

    Logger::instance().info(
        QString("[TIMING] Rapport sauvegarde: %1").arg(csvPath));

    Logger::instance().info(
        QString("[TIMING] Temps total du workflow principal: %1 s")
            .arg(m_timingReport.totalMs / 1000.0, 0, 'f', 3));

    return true;
}

void PipelineManager::setManualLandmarks(const std::vector<Landmark>& landmarks)
{
    m_manualLandmarks = landmarks;
    m_useManualLandmarks = true;


    for (const auto& lm : landmarks) {
        if (lm.abbreviation == "S" || lm.name == "Sella") {
            Logger::instance().info(
                QString("[MANUAL] Landmarks manuels definis - Sella: [%1, %2, %3]")
                    .arg(lm.position.x(), 0, 'f', 2)
                    .arg(lm.position.y(), 0, 'f', 2)
                    .arg(lm.position.z(), 0, 'f', 2));
            return;
        }
    }

    for (const auto& lm : landmarks) {
        if (lm.abbreviation == "N" || lm.name == "Nasion") {
            Logger::instance().info(
                QString("[MANUAL] Landmarks manuels definis - Nasion: [%1, %2, %3]")
                    .arg(lm.position.x(), 0, 'f', 2)
                    .arg(lm.position.y(), 0, 'f', 2)
                    .arg(lm.position.z(), 0, 'f', 2));
            return;
        }
    }

    if (!landmarks.empty()) {
        Logger::instance().info(
            QString("[MANUAL] Landmarks manuels definis - %1 landmarks, premier: %2")
                .arg(landmarks.size()).arg(landmarks[0].name));
    }
}


void PipelineManager::setManualLandmarksMulti(
    const std::vector<std::vector<Landmark>>& allTpLm)
{
    m_allTimepointLandmarks = allTpLm;
    if (!allTpLm.empty()) {
        m_manualLandmarks = allTpLm[0];  
        m_useManualLandmarks = true;
        Logger::instance().info(QString(
            "[V5] Multi-timepoint landmarks: %1 timepoints").arg(allTpLm.size()));
    }
}

void PipelineManager::setLoadedVolumes(
    const std::vector<std::shared_ptr<CBCTVolume>>& volumes)
{
    m_volumes = volumes;
    m_volumesPreloaded = true;

    for (size_t i = 0; i < m_volumes.size(); ++i) {
        m_volumes[i]->setName(QString("T%1").arg(i));
    }

    Logger::instance().info(
        QString("Pipeline: %1 volumes pre-charges")
            .arg(m_volumes.size()));
}


QString PipelineManager::findBestRefLandmark(const QString& requested) const
{
    if (m_landmarks.empty() || m_landmarks[0].empty())
        return requested;

    for (const auto& lm : m_landmarks[0]) {
        if (lm.name.contains(requested, Qt::CaseInsensitive) ||
            lm.abbreviation.contains(requested, Qt::CaseInsensitive)) {
            return lm.name;
        }
    }

    Logger::instance().warning(
        QString("Landmark demande '%1' introuvable dans T0")
            .arg(requested)
    );


    return requested;
}





void PipelineManager::runFullPipeline(const QStringList& cbctPaths,
                                       const QString& outputDir,
                                       const QString& refLandmark,
                                       double /*sliceDistance*/,
                                       int slicesPerOrientation,
                                       double sliceRangeMm)
{
    m_cancelled = false;
    resetTimings();
    m_outputDir = outputDir;
    Logger::instance().info("========== DEMARRAGE PIPELINE ==========");
    Logger::instance().info(QString("Point fixe demande: %1").arg(refLandmark));
    QDir().mkpath(outputDir);


    emit stageStarted(PipelineStage::Loading);
    if (!m_volumesPreloaded && !loadVolumes(cbctPaths)) {
        emit stageCompleted(PipelineStage::Loading, false);
        emit pipelineFinished(false);
        return;
    }
    emit stageCompleted(PipelineStage::Loading, true);
    if (m_cancelled) { emit pipelineFinished(false); return; }


    emit stageStarted(PipelineStage::Preprocessing);
    if (!preprocessVolumes()) {
        emit stageCompleted(PipelineStage::Preprocessing, false);
        emit pipelineFinished(false);
        return;
    }
    emit stageCompleted(PipelineStage::Preprocessing, true);
    if (m_cancelled) { emit pipelineFinished(false); return; }


    emit stageStarted(PipelineStage::Registration);
    if (!registerVolumes()) {
        emit stageCompleted(PipelineStage::Registration, false);
        emit pipelineFinished(false);
        return;
    }
    emit stageCompleted(PipelineStage::Registration, true);
    if (m_cancelled) { emit pipelineFinished(false); return; }


    emit stageStarted(PipelineStage::LandmarkDetection);
    if (!detectLandmarks()) {
        emit stageCompleted(PipelineStage::LandmarkDetection, false);
        emit pipelineFinished(false);
        return;
    }
    emit stageCompleted(PipelineStage::LandmarkDetection, true);
    if (m_cancelled) { emit pipelineFinished(false); return; }


    QString effectiveRef = findBestRefLandmark(refLandmark);
    Logger::instance().info(QString("Point fixe effectif: %1").arg(effectiveRef));


    emit stageStarted(PipelineStage::SliceExtraction);
    if (!extractSlices(effectiveRef, slicesPerOrientation, sliceRangeMm)) {
        emit stageCompleted(PipelineStage::SliceExtraction, false);
        emit pipelineFinished(false);
        return;
    }
    emit stageCompleted(PipelineStage::SliceExtraction, true);


    emit stageStarted(PipelineStage::Validation);
    validateSlices();
    saveResults(outputDir);
    savePairMetricsCsv(outputDir);
    saveRegistrationSummaryCsv(outputDir);
    saveTimingsCsv(outputDir);
    emit stageCompleted(PipelineStage::Validation, true);

    m_volumesPreloaded = false;
    Logger::instance().info("========== PIPELINE TERMINE ==========");
    emit pipelineFinished(true);
}

void PipelineManager::cancel()
{
    m_cancelled = true;
    m_registration.cancel();
    Logger::instance().info("Pipeline annule");
}

bool PipelineManager::loadVolumes(const QStringList& paths)
{
    Logger::instance().info(QString("Chargement de %1 volumes...").arg(paths.size()));
    m_volumes.clear();

    for (int i = 0; i < paths.size(); ++i) {
        emit progressUpdated(i * 100 / paths.size(),
                             QString("Chargement %1...").arg(QFileInfo(paths[i]).fileName()));

        auto vol = std::make_shared<CBCTVolume>();
        QFileInfo fi(paths[i]);

        bool ok = fi.isDir()
            ? vol->loadFromDICOM(paths[i])
            : vol->loadFromNIfTI(paths[i]);

        if (ok) {
            vol->setName(QString("T%1").arg(i));
            m_volumes.push_back(vol);
        } else {
            Logger::instance().error(QString("Echec chargement: %1").arg(paths[i]));
            return false;
        }
    }
    return !m_volumes.empty();
}

bool PipelineManager::preprocessVolumes()
{
    if (m_volumes.empty()) {
        Logger::instance().error("Aucun volume a pretraiter");
        return false;
    }

    QElapsedTimer stageTimer;
    stageTimer.start();
    m_timingReport.preprocessingPerVolumeMs.clear();

    const double targetSpacing = 0.3;

    for (size_t i = 0; i < m_volumes.size(); ++i) {
        QElapsedTimer volumeTimer;
        volumeTimer.start();

        emit progressUpdated(
            static_cast<int>(i * 100 / m_volumes.size()),
            QString("Pretraitement %1...")
                .arg(m_volumes[i]->getName()));

        const auto sp = m_volumes[i]->getSpacing();

        const bool needsResampling =
            std::abs(sp.x() - targetSpacing) > 1e-6 ||
            std::abs(sp.y() - targetSpacing) > 1e-6 ||
            std::abs(sp.z() - targetSpacing) > 1e-6;

        if (needsResampling) {
            Logger::instance().info(
                QString("%1: resampling [%2,%3,%4] -> 0.3 mm isotrope")
                    .arg(m_volumes[i]->getName())
                    .arg(sp.x(), 0, 'f', 3)
                    .arg(sp.y(), 0, 'f', 3)
                    .arg(sp.z(), 0, 'f', 3));

            m_volumes[i]->resampleIsotropic(targetSpacing);
        }

        m_volumes[i]->applyMedianFilter(3);

        const qint64 volumeMs = volumeTimer.elapsed();
        m_timingReport.preprocessingPerVolumeMs.push_back(volumeMs);

        Logger::instance().info(
            QString("[TIMING] Preprocessing T%1: %2 s")
                .arg(i)
                .arg(volumeMs / 1000.0, 0, 'f', 3));
    }

    m_timingReport.preprocessingMs = stageTimer.elapsed();

    Logger::instance().info(
        QString("[TIMING] Preprocessing total: %1 s")
            .arg(m_timingReport.preprocessingMs / 1000.0, 0, 'f', 3));

    return true;
}


bool PipelineManager::registerVolumes()
{
    if (m_volumes.size() < 2) {
        Logger::instance().error("Il faut au moins 2 volumes");
        return false;
    }

    Logger::instance().info(QString("Registration: reference = %1").arg(m_volumes[0]->getName()));

    m_initializationMode =
        qEnvironmentVariable("CBCTALIGN_INIT", "multilandmark").trimmed().toLower();
    if (!QStringList{"multilandmark", "auto", "geometry", "ans"}
             .contains(m_initializationMode)) {
        Logger::instance().error(QString(
            "[R3] Unknown CBCTALIGN_INIT='%1' (multilandmark|auto|geometry|ans)")
            .arg(m_initializationMode));
        return false;
    }
    m_lmqcLoaded = false;
    Logger::instance().info(
        QString("[R3] Initialization mode: %1").arg(m_initializationMode)
    );


    auto refOrigin = m_volumes[0]->getOrigin();
    auto refSpacing = m_volumes[0]->getSpacing();
    auto refSize = m_volumes[0]->getSize();
    Logger::instance().info(QString("  Grille T0: %1x%2x%3, spacing=[%4,%5,%6], origin=[%7,%8,%9]")
        .arg(refSize.x()).arg(refSize.y()).arg(refSize.z())
        .arg(refSpacing.x(), 0, 'f', 3).arg(refSpacing.y(), 0, 'f', 3).arg(refSpacing.z(), 0, 'f', 3)
        .arg(refOrigin.x(), 0, 'f', 2).arg(refOrigin.y(), 0, 'f', 2).arg(refOrigin.z(), 0, 'f', 2));

    m_alignedVolumes.clear();
    m_alignedVolumes.push_back(m_volumes[0]);
    m_registrationResults.clear();

    const auto baseRegistrationParams = m_registration.getParameters();
    const bool useRegionalRefinement =
        regionalRefinementEnabled(m_initializationMode);
    Logger::instance().info(
        QString("[REGIONAL] stable-region refinement: %1 (mode=%2)")
            .arg(useRegionalRefinement ? "on" : "off")
            .arg(m_initializationMode));
    // auto mode: never fall back to a whole-FOV (graft-containing) final transform
    const bool stableRegionRequired = (m_initializationMode == "auto");

    StableRegionMask::Parameters stableParams;
    stableParams.region = "auto";
    stableParams.radiusMm = 16.0;
    StableRegionMask::Result stableMask;
    if (useRegionalRefinement) {
        if (m_initializationMode != "auto" &&
            (m_allTimepointLandmarks.empty() ||
             m_allTimepointLandmarks[0].empty())) {
            Logger::instance().warning(
                "[STABLE-ROI] No T0 landmarks available; regional refinement disabled");
        } else {
            stableMask = buildStableRegion(stableParams);
            if (!stableMask.success) {
                Logger::instance().warning(
                    QString("[STABLE-ROI] %1").arg(stableMask.errorMessage));
                if (stableRegionRequired)
                    return false;
            }
        }
    }

    for (size_t i = 1; i < m_volumes.size(); ++i) {
        emit progressUpdated(static_cast<int>(i * 100 / m_volumes.size()),
                             QString("Registration T%1 -> T0...").arg(i));


        auto tiOrigin = m_volumes[i]->getOrigin();
        auto tiSize = m_volumes[i]->getSize();
        Logger::instance().info(QString("  Grille T%1: %2x%3x%4, origin=[%5,%6,%7]")
            .arg(i).arg(tiSize.x()).arg(tiSize.y()).arg(tiSize.z())
            .arg(tiOrigin.x(), 0, 'f', 2).arg(tiOrigin.y(), 0, 'f', 2).arg(tiOrigin.z(), 0, 'f', 2));


        auto params = baseRegistrationParams;
        params.initialTranslation = Eigen::Vector3d::Zero();
        params.initialTransform = Eigen::Matrix4d::Identity();

        if (m_initializationMode == "auto") {
            if (!autoInitialize(i, params))
                return false;
        } else if (m_initializationMode == "geometry") {
            params.initMethod = RigidRegistration::InitMethod::Geometry;
            Logger::instance().info(
                QString("[R4] T0->T%1: geometry initialization").arg(i));
        } else if (m_initializationMode == "ans") {
            const Landmark* ansT0Landmark =
                (!m_allTimepointLandmarks.empty())
                    ? findAnsLandmark(m_allTimepointLandmarks[0]) : nullptr;
            const Landmark* ansTiLandmark =
                (i < m_allTimepointLandmarks.size())
                    ? findAnsLandmark(m_allTimepointLandmarks[i]) : nullptr;

            if (!ansT0Landmark || !ansTiLandmark) {
                Logger::instance().error(
                    QString("[R4] Legacy ANS initialization requested, but ANS is missing for T%1")
                        .arg(i));
                return false;
            }

            params.initMethod = RigidRegistration::InitMethod::Landmark;
            params.initialTranslation =
                ansTiLandmark->position - ansT0Landmark->position;
            Logger::instance().info(
                QString("[R4] T0->T%1: legacy ANS-only initialization").arg(i));
        } else {
            if (m_allTimepointLandmarks.empty() ||
                i >= m_allTimepointLandmarks.size()) {
                Logger::instance().error(
                    QString("[R4] Multi-landmark initialization requires landmarks for T0 and T%1")
                        .arg(i));
                return false;
            }

            LandmarkRigidInitializer::Parameters initParams;
            initParams.minLandmarks = 3;
            initParams.minConfidence = 0.0;
            initParams.useConfidenceWeights = true;

            const auto init = LandmarkRigidInitializer::estimateFixedToMoving(
                m_allTimepointLandmarks[0],
                m_allTimepointLandmarks[i],
                initParams);

            if (!init.success) {
                Logger::instance().error(
                    QString("[R4] Multi-landmark initialization failed T0->T%1: %2")
                        .arg(i).arg(init.errorMessage));
                return false;
            }

            params.initMethod = RigidRegistration::InitMethod::MultiLandmark;
            params.initialTransform = init.transformFixedToMoving;
            Logger::instance().info(
                QString("[R4] T0->T%1: multi-landmark init with %2 points [%3], RMS=%4 mm")
                    .arg(i)
                    .arg(init.matchedCount)
                    .arg(init.usedLandmarks.join(","))
                    .arg(init.weightedRmsMm, 0, 'f', 3));
        }
        m_registration.setParameters(params);

        QElapsedTimer pairTimer;
        pairTimer.start();

        // Stage 1: coarse rigid registration. The full/common anatomy is used
        // only to obtain a robust basin of convergence.
        auto coarseResult = m_registration.align(*m_volumes[0], *m_volumes[i]);
        auto result = coarseResult;

        // Stage 2: regional voxel-based refinement. Only stable anatomy in T0
        // participates in the similarity metric, so the graft/regeneration site
        // cannot pull the registration toward biological change.
        if (coarseResult.converged && useRegionalRefinement && stableMask.success) {
            Logger::instance().info(QString(
                "[REGIONAL] T0->T%1 fine rigid refinement on %2 [%3]")
                .arg(i)
                .arg(stableMask.selectedRegion)
                .arg(stableMask.usedLandmarks.join(",")));

            int pairStableVoxels = 0;
            auto pairStableMask = pairStableSupport(
                i, stableMask.mask, coarseResult.transform, &pairStableVoxels);

            if (!pairStableMask || pairStableVoxels < stableParams.minMaskVoxels) {
                Logger::instance().warning(QString(
                    "[REGIONAL] T0->T%1 insufficient common stable support: %2 voxels")
                    .arg(i).arg(pairStableVoxels));
                if (stableRegionRequired) {
                    m_registration.setParameters(baseRegistrationParams);
                    return false;
                }
            } else {
                Logger::instance().info(QString(
                    "[REGIONAL] T0->T%1 common stable support=%2 voxels")
                    .arg(i).arg(pairStableVoxels));

                auto fineParams = fineRegistrationParameters(
                    baseRegistrationParams, coarseResult.transform);
                m_registration.setParameters(fineParams);
                auto fineResult = m_registration.align(
                    *m_volumes[0], *m_volumes[i], pairStableMask);

                if (fineResult.converged) {
                result = fineResult;
                if (m_initializationMode == "auto" &&
                    !registrationQc(i, baseRegistrationParams, coarseResult, fineResult,
                                    pairStableMask, fineParams)) {
                    m_registration.setParameters(baseRegistrationParams);
                    return false;
                }
                Logger::instance().info(QString(
                    "[REGIONAL] T0->T%1 accepted: coarse=%2 fine=%3")
                    .arg(i)
                    .arg(coarseResult.finalMetric, 0, 'f', 6)
                    .arg(fineResult.finalMetric, 0, 'f', 6));
                } else {
                    Logger::instance().warning(QString(
                        "[REGIONAL] T0->T%1 fine refinement failed; keeping coarse transform (%2)")
                        .arg(i).arg(fineResult.errorMessage));
                    if (stableRegionRequired) {
                        m_registration.setParameters(baseRegistrationParams);
                        return false;
                    }
                }
            }
        }

        // Restore base parameters so the next pair starts from the intended
        // coarse configuration instead of inheriting fine-stage settings.
        m_registration.setParameters(baseRegistrationParams);

        if (result.converged) {
            m_registrationResults.push_back(result); 

            auto aligned = m_registration.applyTransform(
                *m_volumes[i], *m_volumes[0], result.transform);

            aligned->setName(QString("T%1_aligned").arg(i));
            m_alignedVolumes.push_back(aligned);

            Logger::instance().info(QString("T%1 aligne sur grille T0: MI=%2, iter=%3")
                .arg(i).arg(result.finalMetric, 0, 'f', 4).arg(result.iterations));


            auto alignedOrigin = aligned->getOrigin();
            auto alignedSize = aligned->getSize();
            Logger::instance().info(QString("  T%1_aligned: %2x%3x%4, origin=[%5,%6,%7] (doit = T0)")
                .arg(i).arg(alignedSize.x()).arg(alignedSize.y()).arg(alignedSize.z())
                .arg(alignedOrigin.x(), 0, 'f', 2)
                .arg(alignedOrigin.y(), 0, 'f', 2)
                .arg(alignedOrigin.z(), 0, 'f', 2));
        } else {
            const qint64 pairMs = pairTimer.elapsed();
            m_timingReport.registrationMs.push_back(pairMs);

            Logger::instance().error(
                QString("Echec registration T%1 apres %2 s")
                    .arg(i)
                    .arg(pairMs / 1000.0, 0, 'f', 3));

            return false;
        }

        const qint64 pairMs = pairTimer.elapsed();
        m_timingReport.registrationMs.push_back(pairMs);

        Logger::instance().info(
            QString("[TIMING] Registration T%1 -> T0: %2 s")
                .arg(i)
                .arg(pairMs / 1000.0, 0, 'f', 3));

        if (m_cancelled) return false;
    }
    return true;
}

bool PipelineManager::detectLandmarks()
{
    Logger::instance().info("=== Detection cephalometrique ===");
    m_landmarks.clear();

    if (m_useManualLandmarks) {
        Logger::instance().info("[MANUAL/ALI_CBCT] Utilisation des landmarks fournis");
        for (const auto& lm : m_manualLandmarks) {
            Logger::instance().info(QString("  %1 (%2) = [%3, %4, %5] conf=%6")
                .arg(lm.name).arg(lm.abbreviation)
                .arg(lm.position.x(), 0, 'f', 2)
                .arg(lm.position.y(), 0, 'f', 2)
                .arg(lm.position.z(), 0, 'f', 2)
                .arg(lm.confidence, 0, 'f', 2));
        }

        if (!m_allTimepointLandmarks.empty() &&
            m_allTimepointLandmarks.size() == m_alignedVolumes.size()) {
            m_landmarks = m_allTimepointLandmarks;
            Logger::instance().info(
                QString("[V5] Using per-timepoint landmarks (%1 sets)")
                    .arg(m_allTimepointLandmarks.size()));
        } else {

            for (size_t i = 0; i < m_alignedVolumes.size(); ++i) {
                m_landmarks.push_back(m_manualLandmarks);
            }
        }
        return true;
    }


    for (size_t i = 0; i < m_alignedVolumes.size(); ++i) {
        emit progressUpdated(static_cast<int>(i * 100 / m_alignedVolumes.size()),
                             QString("Landmarks %1...").arg(m_alignedVolumes[i]->getName()));

        auto lms = m_detector.detectAll(*m_alignedVolumes[i]);
        m_landmarks.push_back(lms);

        Logger::instance().info(QString("%1: %2 landmarks")
            .arg(m_alignedVolumes[i]->getName()).arg(lms.size()));

        for (const auto& lm : lms) {
            Logger::instance().info(QString("  %1: [%2, %3, %4] conf=%5")
                .arg(lm.name)
                .arg(lm.position.x(), 0, 'f', 2).arg(lm.position.y(), 0, 'f', 2)
                .arg(lm.position.z(), 0, 'f', 2).arg(lm.confidence, 0, 'f', 2));
        }
    }


    if (m_landmarks.size() >= 2) {
        Logger::instance().info("=== Ecarts landmarks post-registration (matched by canonical ID) ===");
        QMap<QString, const Landmark*> t1ById;
        for (const auto& lm : m_landmarks[1])
            t1ById[LandmarkRigidInitializer::canonicalId(lm)] = &lm;

        for (const auto& lm0 : m_landmarks[0]) {
            const QString id = LandmarkRigidInitializer::canonicalId(lm0);
            if (!t1ById.contains(id))
                continue;
            const double dist = (lm0.position - t1ById[id]->position).norm();
            Logger::instance().info(QString("  %1 [%2]: dT0-T1 = %3 mm %4")
                .arg(lm0.name)
                .arg(id)
                .arg(dist, 0, 'f', 2)
                .arg(dist < 2.0 ? "OK" : dist < 5.0 ? "WARN" : "FAIL"));
        }
    }

    return !m_landmarks.empty();
}


bool PipelineManager::extractSlices(const QString& refLandmark,
                                     int numSlices,
                                     double rangeMm)
{
    QElapsedTimer extractionTimer;
    extractionTimer.start();

    Q_UNUSED(numSlices);

Logger::instance().info(
    QString("=== Extraction coupes (ref=%1, range nominal=+/-%2mm) ===")
        .arg(refLandmark)
        .arg(rangeMm, 0, 'f', 1)
);

    m_slices.clear();

    if (m_landmarks.empty()) {
        Logger::instance().error("Pas de landmarks detectes");
        return false;
    }


    Landmark refLmT0;
    bool found = false;
    for (const auto& lm : m_landmarks[0]) {
        if (lm.name.contains(refLandmark, Qt::CaseInsensitive) ||
            lm.abbreviation.contains(refLandmark, Qt::CaseInsensitive)) {
            refLmT0 = lm;
            found = true;
            break;
        }
    }

    if (!found) {
    Logger::instance().error(
        QString(
            "Landmark de reference '%1' introuvable dans T0 - "
            "extraction annulee"
        ).arg(refLandmark)
    );

    return false;
}

    Logger::instance().info(QString("Point fixe UNIQUE (T0): %1 (%2) [%3, %4, %5]")
        .arg(refLmT0.name).arg(refLmT0.abbreviation)
        .arg(refLmT0.position.x(), 0, 'f', 2)
        .arg(refLmT0.position.y(), 0, 'f', 2)
        .arg(refLmT0.position.z(), 0, 'f', 2));

    for (size_t i = 0; i < m_alignedVolumes.size(); ++i) {
        auto org = m_alignedVolumes[i]->getOrigin();
        auto sz = m_alignedVolumes[i]->getSize();
        auto sp = m_alignedVolumes[i]->getSpacing();
        Eigen::Vector3d maxPhys = org + Eigen::Vector3d(
            (sz.x()-1) * sp.x(), (sz.y()-1) * sp.y(), (sz.z()-1) * sp.z());
        Logger::instance().info(QString("  %1: origin=[%2,%3,%4], max=[%5,%6,%7], size=%8x%9x%10")
            .arg(m_alignedVolumes[i]->getName())
            .arg(org.x(), 0, 'f', 2).arg(org.y(), 0, 'f', 2).arg(org.z(), 0, 'f', 2)
            .arg(maxPhys.x(), 0, 'f', 2).arg(maxPhys.y(), 0, 'f', 2).arg(maxPhys.z(), 0, 'f', 2)
            .arg(sz.x()).arg(sz.y()).arg(sz.z()));
    }


    auto refOrg = m_alignedVolumes[0]->getOrigin();
    auto refSz = m_alignedVolumes[0]->getSize();
    auto refSp = m_alignedVolumes[0]->getSpacing();
    Eigen::Vector3d refMax = refOrg + Eigen::Vector3d(
        (refSz.x()-1) * refSp.x(), (refSz.y()-1) * refSp.y(), (refSz.z()-1) * refSp.z());


    double anchorCoords[3] = {
    refLmT0.position.x(),
    refLmT0.position.y(),
    refLmT0.position.z()
};
    double orgCoords[3] = {refOrg.x(), refOrg.y(), refOrg.z()};
    double maxCoords[3] = {refMax.x(), refMax.y(), refMax.z()};
    QString axisNames[3] = {"X(Sagittal)", "Y(Coronal)", "Z(Axial)"};

    for (int a = 0; a < 3; ++a) {
        double lo = anchorCoords[a] - rangeMm;
double hi = anchorCoords[a] + rangeMm;
        if (lo < orgCoords[a] || hi > maxCoords[a]) {
            Logger::instance().warning(
                QString("  ATTENTION %1: range [%2,%3] depasse le volume [%4,%5]")
                    .arg(axisNames[a])
                    .arg(lo, 0, 'f', 1).arg(hi, 0, 'f', 1)
                    .arg(orgCoords[a], 0, 'f', 1).arg(maxCoords[a], 0, 'f', 1));
        }
    }

    m_planeCalc.setReferenceLandmark(refLmT0);


    // ============================================================
// Grid-conformant slice sampling
// N is derived from the physical range and baseline-grid spacing.
// ============================================================

double anchorXYZ[3] = {
    refLmT0.position.x(),
    refLmT0.position.y(),
    refLmT0.position.z()
};

double spacingXYZ[3] = {
    refSp.x(),
    refSp.y(),
    refSp.z()
};

int sizeXYZ[3] = {
    static_cast<int>(refSz.x()),
    static_cast<int>(refSz.y()),
    static_cast<int>(refSz.z())
};

double dMinPerAxis[3];
double dMaxPerAxis[3];
double stepPerAxis[3];
int numPerAxis[3];

// The preprocessing stage must provide an isotropic reference grid.
const double gridSpacing = refSp.x();

if (std::abs(refSp.x() - refSp.y()) > 1e-6 ||
    std::abs(refSp.x() - refSp.z()) > 1e-6) {

    Logger::instance().error(
        QString("Grille T0 non isotrope: [%1,%2,%3] mm")
            .arg(refSp.x(), 0, 'f', 3)
            .arg(refSp.y(), 0, 'f', 3)
            .arg(refSp.z(), 0, 'f', 3)
    );

    return false;
}

// Example for R = 25 mm and s = 0.3 mm:
// halfSteps = round(25/0.3) = 83
// N = 2*83 + 1 = 167.
const int halfSteps =
    static_cast<int>(std::lround(rangeMm / gridSpacing));

const int gridNumSlices = 2 * halfSteps + 1;

Logger::instance().info(
    QString(
        "Grid-conformant extraction: spacing=%1 mm, "
        "%2 planes/orientation, nominal range=+/-%3 mm"
    )
        .arg(gridSpacing, 0, 'f', 2)
        .arg(gridNumSlices)
        .arg(rangeMm, 0, 'f', 1)
);

for (int a = 0; a < 3; ++a) {

    const double sp = spacingXYZ[a];

    if (sizeXYZ[a] < gridNumSlices) {

        Logger::instance().error(
            QString(
                "Axe %1: seulement %2 plans disponibles; "
                "%3 necessaires"
            )
                .arg(axisNames[a])
                .arg(sizeXYZ[a])
                .arg(gridNumSlices)
        );

        return false;
    }

    // Nearest native voxel plane to the anatomical anchor.
    int anchorIndex = static_cast<int>(
        std::lround(
            (anchorXYZ[a] - orgCoords[a]) / sp
        )
    );

    anchorIndex =
        std::clamp(anchorIndex, 0, sizeXYZ[a] - 1);

    // Initially center the sampling window around that plane.
    int firstIndex = anchorIndex - halfSteps;

    // If a boundary is encountered, shift the complete window
    // inward. Never compress the spacing.
    firstIndex =
        std::clamp(
            firstIndex,
            0,
            sizeXYZ[a] - gridNumSlices
        );

    const int lastIndex =
        firstIndex + gridNumSlices - 1;

m_anchorSliceIndex[a] = anchorIndex - firstIndex;

    dMinPerAxis[a] =
        orgCoords[a]
        + firstIndex * sp
        - anchorXYZ[a];

    dMaxPerAxis[a] =
        orgCoords[a]
        + lastIndex * sp
        - anchorXYZ[a];

    stepPerAxis[a] = sp;
    numPerAxis[a] = gridNumSlices;
}

    
   Logger::instance().info(
    QString("  Sagittal(X): [%1, %2]mm  "
            "Coronal(Y): [%3, %4]mm  "
            "Axial(Z): [%5, %6]mm")
        .arg(dMinPerAxis[0], 0, 'f', 1)
        .arg(dMaxPerAxis[0], 0, 'f', 1)
        .arg(dMinPerAxis[1], 0, 'f', 1)
        .arg(dMaxPerAxis[1], 0, 'f', 1)
        .arg(dMinPerAxis[2], 0, 'f', 1)
        .arg(dMaxPerAxis[2], 0, 'f', 1)
);

    QStringList orientNames = {"Axial", "Coronal", "Sagittal"};

    for (size_t i = 0; i < m_alignedVolumes.size(); ++i) {
        Logger::instance().info(QString("--- Extraction %1 (point fixe T0: %2) ---")
            .arg(m_alignedVolumes[i]->getName()).arg(refLmT0.name));

        int sliceCount = 0;
        int outOfBoundsCount = 0;

        for (auto orient : {SliceOrientation::Axial,
                            SliceOrientation::Coronal,
                            SliceOrientation::Sagittal}) {

            int orientIdx = static_cast<int>(orient);
            
            int axisIdx = (orient == SliceOrientation::Axial) ? 2 :
                          (orient == SliceOrientation::Coronal) ? 1 : 0;
            double axisDMin = dMinPerAxis[axisIdx];
            double axisDMax = dMaxPerAxis[axisIdx];
            double axisStep = stepPerAxis[axisIdx];

            for (int k = 0; k < numPerAxis[axisIdx]; ++k) {
                double d = axisDMin + k * axisStep;

                auto plane = m_planeCalc.computePlane(orient, d);
                Slice2D slice = m_extractor.extractSlice(*m_alignedVolumes[i], plane);
                slice.timepoint = QString("T%1").arg(i);
                slice.sourceCBCT = m_alignedVolumes[i]->getName();
                m_slices.push_back(slice);

                sliceCount++;
            }

            Logger::instance().info(
    QString("  %1: %2 coupes [%3mm -> %4mm], pas=%5mm")
        .arg(orientNames[orientIdx])
        .arg(numPerAxis[axisIdx])
        .arg(axisDMin, 0, 'f', 1)
        .arg(axisDMax, 0, 'f', 1)
        .arg(axisStep, 0, 'f', 2)
);
        }

        int percent = static_cast<int>((i + 1) * 100 / m_alignedVolumes.size());
        emit progressUpdated(percent,
            QString("%1: %2 coupes extraites").arg(m_alignedVolumes[i]->getName()).arg(sliceCount));
    }

    Logger::instance().info(
    QString(
        "Total: %1 coupes "
        "(%2 volumes x 3 orientations x %3 coupes)"
    )
        .arg(m_slices.size())
        .arg(m_alignedVolumes.size())
        .arg(gridNumSlices)
);

    m_timingReport.extractionMs = extractionTimer.elapsed();
    m_timingReport.extractedSlices = static_cast<int>(m_slices.size());

    Logger::instance().info(
        QString("[TIMING] Extraction de %1 coupes: %2 s")
            .arg(m_timingReport.extractedSlices)
            .arg(m_timingReport.extractionMs / 1000.0, 0, 'f', 3));

    return !m_slices.empty();
}



bool PipelineManager::validateSlices()
{
    QElapsedTimer validationTimer;
    validationTimer.start();

    m_pairMetrics.clear();

    if (m_alignedVolumes.size() < 2 || m_slices.empty()) {
        m_timingReport.validationMs = validationTimer.elapsed();
        Logger::instance().error("[R2] Volumes alignes ou coupes indisponibles");
        return false;
    }

    const int numberOfVolumes = static_cast<int>(m_alignedVolumes.size());
    const int slicesPerVolume =
        static_cast<int>(m_slices.size()) / numberOfVolumes;
    const int slicesPerOrientation = slicesPerVolume / 3;

    if (slicesPerOrientation <= 0) {
        m_timingReport.validationMs = validationTimer.elapsed();
        Logger::instance().error("[R2] Nombre de coupes par orientation invalide");
        return false;
    }

    const QStringList orientationNames = {
        "Axial", "Coronal", "Sagittal"
    };

    Logger::instance().info(
        QString("[R2] Validation pairwise: %1 paires x 3 orientations x %2 plans")
            .arg(numberOfVolumes - 1)
            .arg(slicesPerOrientation)
    );

    // Test interne d'identité sur la coupe axiale de l'ancre.
    const int axialAnchor =
        (m_anchorSliceIndex[2] >= 0 &&
         m_anchorSliceIndex[2] < slicesPerOrientation)
            ? m_anchorSliceIndex[2]
            : slicesPerOrientation / 2;

    const Slice2D& identitySlice = m_slices[axialAnchor];
    const double identitySsim =
        m_validator.computeSSIM(identitySlice, identitySlice);
    const double identityNcc =
        m_validator.computeNCC(identitySlice, identitySlice);

    Logger::instance().info(
        QString("[R2-SELFCHECK] T0/T0 axial: SSIM=%1 NCC=%2 %3")
            .arg(identitySsim, 0, 'f', 4)
            .arg(identityNcc, 0, 'f', 4)
            .arg(identitySsim > 0.9999 && identityNcc > 0.9999
                     ? "OK" : "ECHEC")
    );

    if (identitySsim <= 0.9999 || identityNcc <= 0.9999) {
        m_timingReport.validationMs = validationTimer.elapsed();
        Logger::instance().error("[R2] Echec du self-check identite");
        return false;
    }

    for (int movingIndex = 1; movingIndex < numberOfVolumes; ++movingIndex) {
        double deltaP = -1.0;
        if (static_cast<size_t>(movingIndex - 1) < m_registrationReports.size())
            deltaP = m_registrationReports[movingIndex - 1].deltaLandmark;

        if (deltaP < 0.0) {
            Logger::instance().warning(
                QString("[R2] T0->T%1: residu ANS indisponible; terme anatomique nul")
                    .arg(movingIndex)
            );
        }

        const double anatomicalTerm =
            1.0 - std::min(1.0, (deltaP >= 0.0 ? deltaP : 2.0) / 2.0);

        for (int orientation = 0; orientation < 3; ++orientation) {
            const int axisIndex =
                orientation == 0 ? 2 :
                orientation == 1 ? 1 : 0;

            const int anchorPlane =
                (m_anchorSliceIndex[axisIndex] >= 0 &&
                 m_anchorSliceIndex[axisIndex] < slicesPerOrientation)
                    ? m_anchorSliceIndex[axisIndex]
                    : slicesPerOrientation / 2;

            int validPlanes = 0;

            for (int k = 0; k < slicesPerOrientation; ++k) {
                const int fixedSliceIndex =
                    orientation * slicesPerOrientation + k;
                const int movingSliceIndex =
                    movingIndex * slicesPerVolume
                    + orientation * slicesPerOrientation
                    + k;

                if (fixedSliceIndex < 0 || movingSliceIndex < 0 ||
                    fixedSliceIndex >= static_cast<int>(m_slices.size()) ||
                    movingSliceIndex >= static_cast<int>(m_slices.size())) {
                    continue;
                }

                const QImage fixedFull =
                    m_slices[fixedSliceIndex].toQImage(300, 2400);
                const QImage movingFull =
                    m_slices[movingSliceIndex].toQImage(300, 2400);

                if (fixedFull.isNull() || movingFull.isNull() ||
                    fixedFull.size() != movingFull.size()) {
                    continue;
                }

                const QRect fixedContent = contentBoundingRect(fixedFull);
                const QRect movingContent = contentBoundingRect(movingFull);
                const QRect commonRect = fixedContent.intersected(movingContent);

                if (!commonRect.isValid() ||
                    commonRect.width() < 2 || commonRect.height() < 2) {
                    continue;
                }

                const Slice2D fixedCommon =
                    cropSlice2D(m_slices[fixedSliceIndex], commonRect);
                const Slice2D movingCommon =
                    cropSlice2D(m_slices[movingSliceIndex], commonRect);

                if (fixedCommon.data.empty() || movingCommon.data.empty())
                    continue;

                PairMetricRow row;
                row.pair = QString("T0_T%1").arg(movingIndex);
                row.orientation = orientationNames[orientation];
                row.sliceIndex = k;
                row.anchorPlane = anchorPlane;
                row.ssimCommon =
                    m_validator.computeSSIM(fixedCommon, movingCommon);
                row.nccCommon =
                    m_validator.computeNCC(fixedCommon, movingCommon);
                row.deltaP = deltaP;
                row.mcagpc =
                    0.5 * row.ssimCommon
                    + 0.3 * row.nccCommon
                    + 0.2 * anatomicalTerm;
                row.commonAreaFraction =
                    static_cast<double>(commonRect.width()) * commonRect.height()
                    / (static_cast<double>(fixedFull.width()) * fixedFull.height());
                row.ssimFull = m_validator.computeSSIM(
                    m_slices[fixedSliceIndex],
                    m_slices[movingSliceIndex]
                );
                row.nccFull = m_validator.computeNCC(
                    m_slices[fixedSliceIndex],
                    m_slices[movingSliceIndex]
                );
                row.initMode = m_initializationMode;

                m_pairMetrics.push_back(row);
                ++validPlanes;
            }

            Logger::instance().info(
                QString("[R2] T0->T%1 %2: %3/%4 plans valides, ancre k=%5")
                    .arg(movingIndex)
                    .arg(orientationNames[orientation])
                    .arg(validPlanes)
                    .arg(slicesPerOrientation)
                    .arg(anchorPlane)
            );
        }
    }

    m_timingReport.validationMs = validationTimer.elapsed();

    Logger::instance().info(
        QString("[TIMING] Calcul des metriques pairwise R2: %1 s")
            .arg(m_timingReport.validationMs / 1000.0, 0, 'f', 3)
    );

    return !m_pairMetrics.empty();
}


bool PipelineManager::savePairMetricsCsv(const QString& outputDir)
{
    if (m_pairMetrics.empty()) {
        Logger::instance().warning("[R2] Aucune metrique pairwise a exporter");
        return false;
    }

    const QString detailPath =
        QDir(outputDir).filePath("pairwise_metrics_per_slice.csv");
    QFile detailFile(detailPath);
    if (!detailFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
        Logger::instance().error(
            QString("[R2] Impossible d'ecrire %1").arg(detailPath)
        );
        return false;
    }

    QTextStream detail(&detailFile);
    detail << "pair,orientation,slice_k,anchor_plane_k,ssim_common,ncc_common,mcagpc,delta_p_mm,common_area_fraction,ssim_fullplane,ncc_fullplane,init_mode\n";

    for (const auto& row : m_pairMetrics) {
        detail
            << row.pair << ','
            << row.orientation << ','
            << row.sliceIndex << ','
            << row.anchorPlane << ','
            << QString::number(row.ssimCommon, 'f', 6) << ','
            << QString::number(row.nccCommon, 'f', 6) << ','
            << QString::number(row.mcagpc, 'f', 6) << ','
            << QString::number(row.deltaP, 'f', 6) << ','
            << QString::number(row.commonAreaFraction, 'f', 6) << ','
            << QString::number(row.ssimFull, 'f', 6) << ','
            << QString::number(row.nccFull, 'f', 6) << ','
            << row.initMode << '\n';
    }
    detailFile.close();

    const QString summaryPath =
        QDir(outputDir).filePath("pairwise_metrics_summary.csv");
    QFile summaryFile(summaryPath);
    if (!summaryFile.open(QIODevice::WriteOnly | QIODevice::Text)) {
        Logger::instance().error(
            QString("[R2] Impossible d'ecrire %1").arg(summaryPath)
        );
        return false;
    }

    QTextStream summary(&summaryFile);
    summary << "pair,orientation,n_valid,ssim_mean,ssim_sd,ncc_mean,ncc_sd,mcagpc_mean,mcagpc_sd,delta_p_mm,common_area_fraction_mean,ssim_full_mean,ncc_full_mean,anchor_plane_k,anchor_ssim,anchor_ncc,anchor_mcagpc,init_mode\n";

    const QStringList pairs = {"T0_T1", "T0_T2", "T0_T3"};
    const QStringList orientations = {"Axial", "Coronal", "Sagittal"};

    for (const QString& pair : pairs) {
        for (const QString& orientation : orientations) {
            std::vector<double> ssim;
            std::vector<double> ncc;
            std::vector<double> mcagpc;
            std::vector<double> area;
            std::vector<double> ssimFull;
            std::vector<double> nccFull;
            const PairMetricRow* anchorRow = nullptr;
            double deltaP = -1.0;
            QString initMode = m_initializationMode;
            int anchorPlane = -1;

            for (const auto& row : m_pairMetrics) {
                if (row.pair != pair || row.orientation != orientation)
                    continue;

                ssim.push_back(row.ssimCommon);
                ncc.push_back(row.nccCommon);
                mcagpc.push_back(row.mcagpc);
                area.push_back(row.commonAreaFraction);
                ssimFull.push_back(row.ssimFull);
                nccFull.push_back(row.nccFull);
                deltaP = row.deltaP;
                initMode = row.initMode;
                anchorPlane = row.anchorPlane;
                if (row.sliceIndex == row.anchorPlane)
                    anchorRow = &row;
            }

            if (ssim.empty())
                continue;

            summary
                << pair << ','
                << orientation << ','
                << ssim.size() << ','
                << QString::number(metricMean(ssim), 'f', 6) << ','
                << QString::number(metricSampleSd(ssim), 'f', 6) << ','
                << QString::number(metricMean(ncc), 'f', 6) << ','
                << QString::number(metricSampleSd(ncc), 'f', 6) << ','
                << QString::number(metricMean(mcagpc), 'f', 6) << ','
                << QString::number(metricSampleSd(mcagpc), 'f', 6) << ','
                << QString::number(deltaP, 'f', 6) << ','
                << QString::number(metricMean(area), 'f', 6) << ','
                << QString::number(metricMean(ssimFull), 'f', 6) << ','
                << QString::number(metricMean(nccFull), 'f', 6) << ','
                << anchorPlane << ','
                << QString::number(anchorRow ? anchorRow->ssimCommon : -1.0, 'f', 6) << ','
                << QString::number(anchorRow ? anchorRow->nccCommon : -1.0, 'f', 6) << ','
                << QString::number(anchorRow ? anchorRow->mcagpc : -1.0, 'f', 6) << ','
                << initMode << '\n';

            Logger::instance().info(
                QString("[R2-SUMMARY] %1 %2: n=%3 SSIM=%4+-%5 NCC=%6+-%7 MCAGPC=%8+-%9 common=%10%")
                    .arg(QString(pair).replace('_', "->"))
                    .arg(orientation)
                    .arg(static_cast<int>(ssim.size()))
                    .arg(metricMean(ssim), 0, 'f', 4)
                    .arg(metricSampleSd(ssim), 0, 'f', 4)
                    .arg(metricMean(ncc), 0, 'f', 4)
                    .arg(metricSampleSd(ncc), 0, 'f', 4)
                    .arg(metricMean(mcagpc), 0, 'f', 4)
                    .arg(metricSampleSd(mcagpc), 0, 'f', 4)
                    .arg(100.0 * metricMean(area), 0, 'f', 1)
            );
        }
    }

    summaryFile.close();

    Logger::instance().info(
        QString("[R2] CSV ecrits: %1 et %2")
            .arg(detailPath)
            .arg(summaryPath)
    );
    return true;
}

bool PipelineManager::saveRegistrationSummaryCsv(const QString& outputDir)
{
    if (m_registrationReports.empty()) {
        Logger::instance().warning("[R3] Aucun rapport de registration a exporter");
        return false;
    }

    const QString path =
        QDir(outputDir).filePath("registration_summary.csv");
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        Logger::instance().error(
            QString("[R3] Impossible d'ecrire %1").arg(path)
        );
        return false;
    }

    QTextStream out(&file);
    out << "init_mode,pair,converged,regional_refinement,stable_region,stable_mask_voxels,raw_ans_mm,aligned_ans_mm,coarse_objective,final_objective,iterations,time_s\n";

    for (const auto& report : m_registrationReports) {
        out
            << m_initializationMode << ','
            << QString("T0_T%1").arg(report.timepoint) << ','
            << (report.converged ? 1 : 0) << ','
            << (report.regionalRefinement ? 1 : 0) << ','
            << report.stableRegion << ','
            << report.stableMaskVoxels << ','
            << QString::number(report.deltaLandmarkRaw, 'f', 6) << ','
            << QString::number(report.deltaLandmark, 'f', 6) << ','
            << QString::number(report.coarseMetric, 'f', 8) << ','
            << QString::number(report.finalMetric, 'f', 8) << ','
            << report.iterations << ','
            << QString::number(report.elapsedMs / 1000.0, 'f', 6)
            << '\n';
    }

    file.close();
    Logger::instance().info(
        QString("[R3] registration_summary.csv ecrit: %1 mode=%2")
            .arg(path)
            .arg(m_initializationMode)
    );
    return true;
}

bool PipelineManager::saveResults(const QString& outputDir)
{
    QElapsedTimer outputTimer;
    outputTimer.start();

    Logger::instance().info("=== Sauvegarde ===");


    for (size_t i = 0; i < m_alignedVolumes.size(); ++i) {
        QString path = QDir(outputDir).filePath(QString("T%1_aligned.nii.gz").arg(i));
        if (m_alignedVolumes[i]->saveToNIfTI(path))
            Logger::instance().info(QString("Volume: %1").arg(path));
    }

    QStringList orientNames = {"Axial", "Coronal", "Sagittal"};
    int slicesPerVol = static_cast<int>(m_slices.size() / m_alignedVolumes.size());
    int slicesPerOrient = slicesPerVol / 3;
    int numTimepoints = static_cast<int>(m_alignedVolumes.size());


    SliceNormalizer normalizer;
    normalizer.setBlackThreshold(8);
    normalizer.setSafetyMargin(2);
    bool normalizationEnabled = true;

    Logger::instance().info(
        QString("[NORMALIZE] Normalisation au plus petit FOV : %1")
            .arg(normalizationEnabled ? "ACTIVEE" : "DESACTIVEE"));


    QMap<QPair<int,int>, SliceNormalizer::BoundingBox> commonBBoxes;

    if (normalizationEnabled && numTimepoints >= 2) {
        Logger::instance().info("[NORMALIZE] Calcul des bbox communes...");

        for (int o = 0; o < 3; ++o) {
            int normalizedCount = 0;
            for (int k = 0; k < slicesPerOrient; ++k) {
                std::vector<QImage> timepointImages;

for (int tp = 0; tp < numTimepoints; ++tp) {
    const int idx =
        tp * slicesPerVol
        + o * slicesPerOrient
        + k;

    if (idx >= static_cast<int>(m_slices.size()))
        break;

    timepointImages.push_back(
        m_slices[idx].toQImage(300, 2400)
    );
}

if (static_cast<int>(timepointImages.size()) != numTimepoints)
    continue;

const int smallestIdx =
    normalizer.detectSmallestFovIndex(timepointImages);

const auto bbox =
    normalizer.detectContentBBox(
        timepointImages[smallestIdx]
    );



                if (bbox.valid) {
                    commonBBoxes[qMakePair(o, k)] = bbox;
                    ++normalizedCount;
                }
            }
           Logger::instance().info(
    QString("[NORMALIZE]   %1 : %2/%3 bbox communes calculees")
        .arg(orientNames[o])
        .arg(normalizedCount)
        .arg(slicesPerOrient));
        }
    }


    for (size_t vi = 0; vi < m_alignedVolumes.size(); ++vi) {
        for (int o = 0; o < 3; ++o) {
            QString subDir = QDir(outputDir).filePath(
                QString("T%1/%2").arg(vi).arg(orientNames[o]));
            QDir().mkpath(subDir);

            for (int k = 0; k < slicesPerOrient; ++k) {
                int idx = static_cast<int>(vi) * slicesPerVol + o * slicesPerOrient + k;
                if (idx >= static_cast<int>(m_slices.size())) break;

                QString path = QDir(subDir).filePath(
                    QString("slice_%1.png").arg(k, 3, 10, QChar('0')));

                QImage img = m_slices[idx].toQImage(300, 2400);

                auto bboxKey = qMakePair(o, k);
                if (normalizationEnabled && commonBBoxes.contains(bboxKey)) {
                    img = normalizer.cropImage(img, commonBBoxes[bboxKey]);
                }

                img.save(path);
            }
            Logger::instance().info(QString("  T%1/%2: %3 coupes sauvegardees")
                .arg(vi).arg(orientNames[o]).arg(slicesPerOrient));
        }
    }


    if (m_landmarks.size() >= 2 && !m_registrationResults.empty()) {
        Logger::instance().info(
            "=== V8: Metriques landmark POST-registration (matching canonical ID) ===");
        const auto fixedById = landmarksByCanonicalId(m_landmarks[0]);

        for (size_t i = 1;
             i < m_landmarks.size() && (i - 1) < m_registrationResults.size();
             ++i) {
            if (m_landmarks[i].empty() || fixedById.isEmpty()) continue;

            const auto movingById = landmarksByCanonicalId(m_landmarks[i]);
            const Eigen::Matrix4d& tf = m_registrationResults[i - 1].transform;

            for (auto it = fixedById.constBegin(); it != fixedById.constEnd(); ++it) {
                if (!movingById.contains(it.key())) continue;

                const Landmark* lm0 = it.value();
                const Landmark* lmi = movingById.value(it.key());
                const Eigen::Vector3d pT0 = lm0->position;
                const Eigen::Vector3d pTi = lmi->position;

                Eigen::Vector4d p4(pTi.x(), pTi.y(), pTi.z(), 1.0);
                Eigen::Vector4d p4Aligned = tf.inverse() * p4;
                Eigen::Vector3d pTiAligned(
                    p4Aligned[0], p4Aligned[1], p4Aligned[2]);

                const double distRaw = (pT0 - pTi).norm();
                const double distAligned = (pT0 - pTiAligned).norm();

                if (it.key() == "ANS")
                    m_lastAlignedDeltaP = distAligned;

                Logger::instance().info(QString(
                    "  %1: dT0-T%2 raw=%3mm aligned=%4mm %5")
                    .arg(it.key())
                    .arg(i)
                    .arg(distRaw, 0, 'f', 2)
                    .arg(distAligned, 0, 'f', 2)
                    .arg(distAligned < 2.0 ? "OK" :
                         distAligned < 5.0 ? "WARN" : "FAIL"));
            }
        }
    } else if (m_landmarks.size() >= 2) {
        Logger::instance().info(
            "=== Metriques landmark brutes (matching canonical ID) ===");
        const auto fixedById = landmarksByCanonicalId(m_landmarks[0]);
        const auto movingById = landmarksByCanonicalId(m_landmarks[1]);
        for (auto it = fixedById.constBegin(); it != fixedById.constEnd(); ++it) {
            if (!movingById.contains(it.key())) continue;
            const double dist =
                (it.value()->position - movingById.value(it.key())->position).norm();
            Logger::instance().info(QString("  %1: dT0-T1 = %2 mm %3")
                .arg(it.key())
                .arg(dist, 0, 'f', 2)
                .arg(dist < 2.0 ? "OK" : dist < 5.0 ? "WARN" : "FAIL"));
        }
    }
    m_timingReport.outputMs = outputTimer.elapsed();

    Logger::instance().info(
        QString("[TIMING] Normalisation FOV et export: %1 s")
            .arg(m_timingReport.outputMs / 1000.0, 0, 'f', 3));

    return true;
}


bool PipelineManager::runRegistrationOnly(const QString& /*refLandmark*/,
                                          double deltaThresholdMm)
{
    m_cancelled = false;
    resetTimings();
    m_initializationMode =
        qEnvironmentVariable("CBCTALIGN_INIT", "multilandmark").trimmed().toLower();
    if (!QStringList{"multilandmark", "auto", "geometry", "ans"}
             .contains(m_initializationMode)) {
        Logger::instance().error(QString(
            "[R3] Unknown CBCTALIGN_INIT='%1' (multilandmark|auto|geometry|ans)")
            .arg(m_initializationMode));
        return false;
    }
    m_lmqcLoaded = false;
    Logger::instance().info(
        QString("[R3] Initialization mode: %1").arg(m_initializationMode)
    );
    m_deltaThresholdMm = deltaThresholdMm;
    m_registrationReports.clear();

    Logger::instance().info("========== REGISTRATION ONLY ==========");

    if (m_volumes.size() < 2) {
        Logger::instance().error("Au moins 2 volumes requis pour le recalage");
        return false;
    }
    if (m_initializationMode != "auto" && m_allTimepointLandmarks.empty()) {
        Logger::instance().error("Aucun landmark charge (faire l'etape 2 d'abord)");
        return false;
    }


    emit stageStarted(PipelineStage::Preprocessing);
    if (!preprocessVolumes()) {
        emit stageCompleted(PipelineStage::Preprocessing, false);
        return false;
    }
    emit stageCompleted(PipelineStage::Preprocessing, true);
    if (m_cancelled) return false;


    emit stageStarted(PipelineStage::Registration);
    QElapsedTimer timer;

    m_alignedVolumes.clear();
    m_alignedVolumes.push_back(m_volumes[0]);
    m_registrationResults.clear();

    const auto baseRegistrationParams = m_registration.getParameters();
    const bool useRegionalRefinement =
        regionalRefinementEnabled(m_initializationMode);
    Logger::instance().info(
        QString("[REGIONAL] stable-region refinement: %1 (mode=%2)")
            .arg(useRegionalRefinement ? "on" : "off")
            .arg(m_initializationMode));
    // auto mode: never fall back to a whole-FOV (graft-containing) final transform
    const bool stableRegionRequired = (m_initializationMode == "auto");

    StableRegionMask::Parameters stableParams;
    stableParams.region = "auto";
    stableParams.radiusMm = 16.0;
    StableRegionMask::Result stableMask;
    if (useRegionalRefinement) {
        stableMask = buildStableRegion(stableParams);
        if (!stableMask.success) {
            Logger::instance().warning(
                QString("[STABLE-ROI] %1").arg(stableMask.errorMessage));
            if (stableRegionRequired)
                return false;
        }
    }

    for (size_t i = 1; i < m_volumes.size(); ++i) {
        emit progressUpdated(static_cast<int>(i * 100 / m_volumes.size()),
                             QString("Registration T%1 -> T0...").arg(i));
        if (m_initializationMode != "auto" && i >= m_allTimepointLandmarks.size()) {
            Logger::instance().error(
                QString("[R3] Landmarks manquants pour T%1").arg(i)
            );
            return false;
        }

        const Landmark* ansT0Landmark =
            (!m_allTimepointLandmarks.empty())
                ? findAnsLandmark(m_allTimepointLandmarks[0]) : nullptr;
        const Landmark* ansTiLandmark =
            (i < m_allTimepointLandmarks.size())
                ? findAnsLandmark(m_allTimepointLandmarks[i]) : nullptr;

        const bool hasAns = ansT0Landmark && ansTiLandmark;
        Eigen::Vector3d ans_T0 = Eigen::Vector3d::Zero();
        Eigen::Vector3d ans_Ti = Eigen::Vector3d::Zero();
        Eigen::Vector3d rawAnsDelta = Eigen::Vector3d::Zero();
        if (hasAns) {
            ans_T0 = ansT0Landmark->position;
            ans_Ti = ansTiLandmark->position;
            rawAnsDelta = ans_Ti - ans_T0;
        }
        auto params = baseRegistrationParams;
        params.initialTranslation = Eigen::Vector3d::Zero();
        params.initialTransform = Eigen::Matrix4d::Identity();

        if (m_initializationMode == "auto") {
            if (!autoInitialize(i, params))
                return false;
        } else if (m_initializationMode == "geometry") {
            params.initMethod = RigidRegistration::InitMethod::Geometry;
            Logger::instance().info(
                QString("[R4] T0->T%1: geometry initialization").arg(i));
        } else if (m_initializationMode == "ans") {
            if (!hasAns) {
                Logger::instance().error(
                    QString("[R4] Legacy ANS initialization requested, but ANS is missing for T%1")
                        .arg(i));
                return false;
            }
            params.initMethod = RigidRegistration::InitMethod::Landmark;
            params.initialTranslation = rawAnsDelta;
            Logger::instance().info(
                QString("[R4] T0->T%1: legacy ANS-only initialization").arg(i));
        } else {
            LandmarkRigidInitializer::Parameters initParams;
            initParams.minLandmarks = 3;
            initParams.minConfidence = 0.0;
            initParams.useConfidenceWeights = true;

            const auto init = LandmarkRigidInitializer::estimateFixedToMoving(
                m_allTimepointLandmarks[0],
                m_allTimepointLandmarks[i],
                initParams);

            if (!init.success) {
                Logger::instance().error(
                    QString("[R4] Multi-landmark initialization failed T0->T%1: %2")
                        .arg(i).arg(init.errorMessage));
                return false;
            }

            params.initMethod = RigidRegistration::InitMethod::MultiLandmark;
            params.initialTransform = init.transformFixedToMoving;
            Logger::instance().info(
                QString("[R4] T0->T%1: multi-landmark init with %2 points [%3], RMS=%4 mm")
                    .arg(i)
                    .arg(init.matchedCount)
                    .arg(init.usedLandmarks.join(","))
                    .arg(init.weightedRmsMm, 0, 'f', 3));
        }
        m_registration.setParameters(params);

        timer.restart();
        auto coarseResult = m_registration.align(*m_volumes[0], *m_volumes[i]);
        auto result = coarseResult;
        bool regionalUsed = false;
        int pairStableVoxelsUsed = 0;

        if (coarseResult.converged && useRegionalRefinement && stableMask.success) {
            Logger::instance().info(QString(
                "[REGIONAL] T0->T%1 fine rigid refinement on %2 [%3]")
                .arg(i)
                .arg(stableMask.selectedRegion)
                .arg(stableMask.usedLandmarks.join(",")));

            int pairStableVoxels = 0;
            auto pairStableMask = pairStableSupport(
                i, stableMask.mask, coarseResult.transform, &pairStableVoxels);

            if (!pairStableMask || pairStableVoxels < stableParams.minMaskVoxels) {
                Logger::instance().warning(QString(
                    "[REGIONAL] T0->T%1 insufficient common stable support: %2 voxels")
                    .arg(i).arg(pairStableVoxels));
                if (stableRegionRequired) {
                    m_registration.setParameters(baseRegistrationParams);
                    return false;
                }
            } else {
                pairStableVoxelsUsed = pairStableVoxels;
                auto fineParams = fineRegistrationParameters(
                    baseRegistrationParams, coarseResult.transform);
                m_registration.setParameters(fineParams);
                auto fineResult = m_registration.align(
                    *m_volumes[0], *m_volumes[i], pairStableMask);

                if (fineResult.converged) {
                    result = fineResult;
                    regionalUsed = true;
                    if (m_initializationMode == "auto" &&
                        !registrationQc(i, baseRegistrationParams, coarseResult, fineResult,
                                        pairStableMask, fineParams)) {
                        m_registration.setParameters(baseRegistrationParams);
                        return false;
                    }
                } else {
                    Logger::instance().warning(QString(
                        "[REGIONAL] T0->T%1 refinement failed; keeping coarse transform: %2")
                        .arg(i).arg(fineResult.errorMessage));
                    if (stableRegionRequired) {
                        m_registration.setParameters(baseRegistrationParams);
                        return false;
                    }
                }
            }
        }
        m_registration.setParameters(baseRegistrationParams);

        RegistrationReport rep;
        rep.timepoint = static_cast<int>(i);
        rep.converged = result.converged;
        rep.coarseMetric = coarseResult.finalMetric;
        rep.finalMetric = result.finalMetric;
        rep.iterations = result.iterations;
        rep.regionalRefinement = regionalUsed;
        rep.stableRegion = stableMask.success ? stableMask.selectedRegion : "none";
        rep.stableMaskVoxels = pairStableVoxelsUsed;
        rep.deltaLandmarkRaw = hasAns ? rawAnsDelta.norm() : -1.0;

        if (result.converged) {
            m_registrationResults.push_back(result);
            auto aligned = m_registration.applyTransform(
                *m_volumes[i], *m_volumes[0], result.transform);
            aligned->setName(QString("T%1_aligned").arg(i));
            m_alignedVolumes.push_back(aligned);


            if (hasAns) {
                Eigen::Vector4d p4(ans_Ti.x(), ans_Ti.y(), ans_Ti.z(), 1.0);
                Eigen::Vector4d p4a = result.transform.inverse() * p4;
                Eigen::Vector3d ans_Ti_aligned(p4a[0], p4a[1], p4a[2]);
                rep.deltaLandmark = (ans_T0 - ans_Ti_aligned).norm();

                Logger::instance().info(
                    QString("  T%1: dANS raw=%2mm aligned=%3mm MI=%4 %5")
                        .arg(i)
                        .arg(rep.deltaLandmarkRaw, 0, 'f', 2)
                        .arg(rep.deltaLandmark, 0, 'f', 2)
                        .arg(rep.finalMetric, 0, 'f', 4)
                        .arg(rep.deltaLandmark < deltaThresholdMm ? "OK" : "WARN"));
            } else {
                rep.deltaLandmark = -1.0;
                Logger::instance().info(
                    QString("  T%1: ANS unavailable; MI=%2 (multi-landmark registration still valid)")
                        .arg(i).arg(rep.finalMetric, 0, 'f', 4));
            }

            // Residual at every landmark present in both T0 and Ti, after
            // registration. In "ans" mode only ANS seeds the transform, so the
            // other landmarks are targets withheld from initialization.
            if (!m_allTimepointLandmarks.empty() && i < m_allTimepointLandmarks.size()) {
                const auto t0ById = landmarksByCanonicalId(m_allTimepointLandmarks[0]);
                const auto tiById = landmarksByCanonicalId(m_allTimepointLandmarks[i]);
                const Eigen::Matrix4d fixedFromMoving = result.transform.inverse();
                for (auto it = t0ById.constBegin(); it != t0ById.constEnd(); ++it) {
                    const QString id = it.key();
                    if (!tiById.contains(id)) continue;
                    const Eigen::Vector3d p0 = it.value()->position;
                    const Eigen::Vector3d pi = tiById.value(id)->position;
                    const Eigen::Vector4d q =
                        fixedFromMoving * Eigen::Vector4d(pi.x(), pi.y(), pi.z(), 1.0);
                    const double rawMm = (pi - p0).norm();
                    const double residualMm = (p0 - q.head<3>()).norm();
                    const bool initAnchor = (m_initializationMode == "ans" && id == "ANS");
                    Logger::instance().info(
                        QString("[TRE] mode=%1 pair=T0_T%2 landmark=%3 raw_mm=%4 "
                                "residual_mm=%5 init_anchor=%6")
                            .arg(m_initializationMode)
                            .arg(i)
                            .arg(id)
                            .arg(rawMm, 0, 'f', 6)
                            .arg(residualMm, 0, 'f', 6)
                            .arg(initAnchor ? "yes" : "no"));
                }
            }
        } else {
            rep.deltaLandmark = -1.0;  
            Logger::instance().error(QString("Echec registration T%1").arg(i));
        }

        rep.elapsedMs = timer.elapsed();
        m_timingReport.registrationMs.push_back(rep.elapsedMs);

        Logger::instance().info(
            QString("[TIMING] Registration T%1 -> T0: %2 s")
                .arg(i)
                .arg(rep.elapsedMs / 1000.0, 0, 'f', 3));

        m_registrationReports.push_back(rep);
        if (m_cancelled) { emit stageCompleted(PipelineStage::Registration, false); return false; }
    }

    emit stageCompleted(PipelineStage::Registration, true);
    const QString registrationOutputDir = QDir::cleanPath(
        QDir(QCoreApplication::applicationDirPath()).filePath("../results")
    );
    QDir().mkpath(registrationOutputDir);
    saveRegistrationSummaryCsv(registrationOutputDir);

    // Optional: write the registered volumes (baseline grid) for figures and
    // offline evaluation. Does not change the registration.
    const QString alignedDir = qEnvironmentVariable("CBCTALIGN_SAVE_ALIGNED").trimmed();
    if (!alignedDir.isEmpty()) {
        QDir().mkpath(alignedDir);
        for (size_t k = 0; k < m_alignedVolumes.size(); ++k) {
            const QString path = QDir(alignedDir).filePath(QString("T%1_aligned.nii.gz").arg(k));
            if (m_alignedVolumes[k] && m_alignedVolumes[k]->saveToNIfTI(path))
                Logger::instance().info(QString("[SAVE] %1").arg(path));
        }
    }

    Logger::instance().info("========== REGISTRATION ONLY TERMINE ==========");
    emit pipelineFinished(true);
    return true;
}


PipelineManager::ExtractionReport
PipelineManager::runExtractionOnly(const QString& outputDir,
                                   const QString& refLandmark,
                                   int slicesPerOrientation,
                                   double sliceRangeMm)
{
    ExtractionReport rep;
    rep.outputDir = outputDir;
    rep.refLandmark = refLandmark;

    Logger::instance().info("========== EXTRACTION ONLY ==========");


    if (m_alignedVolumes.size() < 2) {
        Logger::instance().error("Aucun volume recale. Lancer Registration d'abord.");
        return rep;
    }

    if (m_landmarks.empty()) {

        if (!m_allTimepointLandmarks.empty()) {
            m_landmarks = m_allTimepointLandmarks;
        } else {
            Logger::instance().error("Aucun landmark. Faire l'etape 2 (detection) d'abord.");
            return rep;
        }
    }

    m_outputDir = outputDir;
    QDir().mkpath(outputDir);


    QString effectiveRef = findBestRefLandmark(refLandmark);
    Logger::instance().info(QString("Ancre effective: %1").arg(effectiveRef));


    emit stageStarted(PipelineStage::SliceExtraction);
    if (!extractSlices(effectiveRef, slicesPerOrientation, sliceRangeMm)) {
        emit stageCompleted(PipelineStage::SliceExtraction, false);
        return rep;
    }
    emit stageCompleted(PipelineStage::SliceExtraction, true);


    saveResults(outputDir);

    rep.timepoints =
    static_cast<int>(m_alignedVolumes.size());

rep.totalSlices =
    static_cast<int>(m_slices.size());

rep.slicesPerOrientation =
    (rep.timepoints > 0)
        ? rep.totalSlices / (rep.timepoints * 3)
        : 0;

rep.ok = !m_slices.empty();

Logger::instance().info(
    QString("Extraction terminee: %1 coupes (%2 TP x 3 x %3)")
        .arg(rep.totalSlices)
        .arg(rep.timepoints)
        .arg(rep.slicesPerOrientation)
);





    validateSlices();
    savePairMetricsCsv(outputDir);
    saveRegistrationSummaryCsv(outputDir);
    saveTimingsCsv(outputDir);

    Logger::instance().info("========== EXTRACTION ONLY TERMINE ==========");
    return rep;
}
} // namespace CBCTAlign
