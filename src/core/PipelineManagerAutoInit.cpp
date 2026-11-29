/**
 * @file PipelineManagerAutoInit.cpp
 * CBCTALIGN_INIT=auto: landmark QC + seeded multi-start initialization, an
 * image-based stable region for the fine stage, and registration QC.
 *
 * Environment (auto mode):
 *   CBCTALIGN_INIT=auto                 enable (default: multilandmark = legacy)
 *   CBCTALIGN_LMQC_DIR=<dir>            ali_probe reports <PATIENT>_T<i>_ali_qc.json
 *   CBCTALIGN_ALI_MANIFEST=<json>       frozen ALI commit + model md5 (make_ali_manifest.py)
 *   CBCTALIGN_STABLE_CONFIG=<json>      stable-region declaration (reference bone, surgical site)
 *   CBCTALIGN_LMQC_EXCLUDE=A,IF         landmark labels declared non-stable before analysis
 *   CBCTALIGN_LMQC_TAU_TRE=<mm>         G6 capture range (unset: reported only)
 *   CBCTALIGN_MULTISTART=0              ablation: coarse MI from the seed only
 *   CBCTALIGN_QC_SPLITHALF=0            skip the split-half check (default on)
 *   CBCTALIGN_QC_SENSITIVITY=1          one-at-a-time stable-region parameter sweep
 *   CBCTALIGN_CAPTURE_RANGE=1           capture-range experiment (slow; Case 1, once)
 *   CBCTALIGN_CAPTURE_PAIRS=1,3         restrict the experiment to these Ti
 *   CBCTALIGN_QC_OUT=<dir>              QC outputs (default: CBCTALIGN_LMQC_DIR)
 */
#include "PipelineManager.h"
#include "LandmarkRigidInitializer.h"
#include "RegistrationInitializerSelector.h"
#include "RegistrationQC.h"
#include "Logger.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>

#include <itkImageRegionConstIterator.h>

#include <cmath>

namespace CBCTAlign {
namespace {

QSet<QString> envLabelSet(const char* name)
{
    QSet<QString> out;
    for (const QString& s : qEnvironmentVariable(name).split(',', Qt::SkipEmptyParts))
        if (!s.trimmed().isEmpty()) out.insert(s.trimmed());
    return out;
}

bool volumeExtentLps(const CBCTVolume& v, Eigen::Vector3d& mn, Eigen::Vector3d& mx)
{
    if (!v.isLoaded()) return false;
    const auto image = v.getITKImage();
    const auto region = image->GetLargestPossibleRegion();
    mn.setConstant(1e30);
    mx.setConstant(-1e30);
    for (int c = 0; c < 8; ++c) {
        ImageType::IndexType idx;
        for (int d = 0; d < 3; ++d)
            idx[d] = region.GetIndex()[d]
                     + (((c >> d) & 1) ? static_cast<long>(region.GetSize()[d]) - 1 : 0);
        ImageType::PointType p;
        image->TransformIndexToPhysicalPoint(idx, p);
        const Eigen::Vector3d e(p[0], p[1], p[2]);
        mn = mn.cwiseMin(e);
        mx = mx.cwiseMax(e);
    }
    return true;
}

QString vec(const Eigen::Vector3d& v, int prec = 1)
{
    return QString("[%1, %2, %3]").arg(v.x(), 0, 'f', prec)
        .arg(v.y(), 0, 'f', prec).arg(v.z(), 0, 'f', prec);
}

QString qcDir()
{
    QString d = qEnvironmentVariable("CBCTALIGN_QC_OUT");
    if (d.isEmpty()) d = qEnvironmentVariable("CBCTALIGN_LMQC_DIR");
    if (!d.isEmpty()) QDir().mkpath(d);
    return d;
}

void writeJson(const QString& name, const QJsonObject& o)
{
    const QString dir = qcDir();
    if (dir.isEmpty()) return;
    const QString path = QDir(dir).filePath(name);
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
        Logger::instance().info(QString("[QC] written: %1").arg(path));
    } else {
        Logger::instance().warning(QString("[QC] cannot write %1").arg(path));
    }
}

double maskVolumeCm3(RegistrationMaskType::Pointer m)
{
    if (!m) return 0.0;
    long long n = 0;
    itk::ImageRegionConstIterator<RegistrationMaskType> it(m, m->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) n += (it.Get() != 0);
    const auto sp = m->GetSpacing();
    return n * sp[0] * sp[1] * sp[2] / 1000.0;
}

} // namespace

bool PipelineManager::ensureLandmarkQc()
{
    if (m_lmqcLoaded)
        return m_lmqcReports.size() == m_volumes.size() && !m_lmqcReports.empty();
    m_lmqcLoaded = true;
    m_lmqcReports.clear();
    m_stableOmega = nullptr;
    m_movingExclusion.clear();
    m_stableVariants.clear();

    const QString dirPath = qEnvironmentVariable("CBCTALIGN_LMQC_DIR");
    if (dirPath.isEmpty()) {
        Logger::instance().error("[LMQC] CBCTALIGN_INIT=auto requires CBCTALIGN_LMQC_DIR "
                                 "(folder with ali_probe <PATIENT>_T<i>_ali_qc.json reports)");
        return false;
    }
    const QString manifestPath = qEnvironmentVariable("CBCTALIGN_ALI_MANIFEST");
    QString err;
    if (manifestPath.isEmpty() ||
        !LandmarkQualityEvaluator::loadManifest(manifestPath, m_aliManifest, err)) {
        Logger::instance().error(QString("[LMQC] CBCTALIGN_INIT=auto requires CBCTALIGN_ALI_MANIFEST "
                                         "(tools/make_ali_manifest.py) %1").arg(err));
        return false;
    }
    m_lmqcThresholds = LandmarkQualityEvaluator::Thresholds{};
    const QString tau = qEnvironmentVariable("CBCTALIGN_LMQC_TAU_TRE");
    if (!tau.isEmpty()) m_lmqcThresholds.tauTreMm = tau.toDouble();
    const QSet<QString> exclusions = envLabelSet("CBCTALIGN_LMQC_EXCLUDE");

    Logger::instance().info(QString(
        "[LMQC] reports=%1 | ALI frozen at %2 (%3 labels, manifest sha256 %4) | G2 r_obs=%5 mm, "
        "G3 spread<=%6 mm, G5 tol=%7 mm, FLE=%8 mm, G6 capture range=%9 | declared exclusions=[%10]")
        .arg(dirPath).arg(m_aliManifest.aliCommit.left(12)).arg(m_aliManifest.md5.size())
        .arg(m_aliManifest.sha256.left(12)).arg(m_lmqcThresholds.rObsMm, 0, 'f', 1)
        .arg(m_lmqcThresholds.tauSpreadMm, 0, 'f', 1).arg(m_lmqcThresholds.tauDistMm, 0, 'f', 2)
        .arg(m_lmqcThresholds.fleMm, 0, 'f', 1)
        .arg(m_lmqcThresholds.tauTreMm > 0 ? QString::number(m_lmqcThresholds.tauTreMm) + " mm"
                                           : QString("not set (reported only)"))
        .arg(QStringList(exclusions.values()).join(",")));

    const QDir dir(dirPath);
    QString patient;
    std::vector<LandmarkQualityEvaluator::ScanReport> reports;
    for (size_t t = 0; t < m_volumes.size(); ++t) {
        const QString suffix = QString("_T%1_ali_qc.json").arg(t);
        const QStringList hits = dir.entryList({"*" + suffix}, QDir::Files, QDir::Name);
        if (hits.size() != 1) {
            Logger::instance().error(QString("[LMQC] T%1: expected exactly one *%2 in %3, found %4")
                .arg(t).arg(suffix, dirPath).arg(hits.size()));
            return false;
        }
        const QString prefix = hits[0].left(hits[0].size() - suffix.size());
        if (t == 0) patient = prefix;
        if (prefix != patient) {
            Logger::instance().error(QString("[LMQC] T%1 report %2 belongs to '%3', T0 to '%4'")
                .arg(t).arg(hits[0], prefix, patient));
            return false;
        }

        auto rep = LandmarkQualityEvaluator::evaluateScan(dir.filePath(hits[0]), exclusions,
                                                          m_lmqcThresholds);
        if (!rep.loaded) {
            Logger::instance().error(QString("[LMQC] T%1: %2").arg(t).arg(rep.errorMessage));
            return false;
        }
        const QStringList prov = LandmarkQualityEvaluator::verifyProvenance(rep, m_aliManifest);
        if (!prov.isEmpty()) {
            Logger::instance().error(QString("[LMQC] T%1 %2: provenance check failed: %3")
                .arg(t).arg(hits[0], prov.join("; ")));
            return false;
        }

        Eigen::Vector3d vmin, vmax;
        if (rep.hasGrid && volumeExtentLps(*m_volumes[t], vmin, vmax)) {
            const double dev = std::max((vmin - rep.gridMinLps).cwiseAbs().maxCoeff(),
                                        (vmax - rep.gridMaxLps).cwiseAbs().maxCoeff());
            Logger::instance().info(QString("[LMQC] T%1 %2: volume extent %3-%4, probe grid %5-%6 "
                                             "(max deviation %7 mm)")
                .arg(t).arg(hits[0], vec(vmin), vec(vmax), vec(rep.gridMinLps), vec(rep.gridMaxLps))
                .arg(dev, 0, 'f', 2));
            if (dev > 1.0) {
                Logger::instance().error(QString(
                    "[LMQC] T%1: report %2 does not describe this volume (extent differs by "
                    "%3 mm). Run ali_probe on the scan loaded as T%1.")
                    .arg(t).arg(hits[0]).arg(dev, 0, 'f', 2));
                return false;
            }
        } else {
            Logger::instance().warning(QString("[LMQC] T%1: no grid in report, frame not checked").arg(t));
        }

        if (t < m_allTimepointLandmarks.size()) {
            for (const auto& v : rep.landmarks) {
                if (!v.hasPosition) continue;
                const QString id = LandmarkRigidInitializer::canonicalId(v.label);
                for (const auto& lm : m_allTimepointLandmarks[t]) {
                    if (LandmarkRigidInitializer::canonicalId(lm) != id) continue;
                    const double dist = (lm.position - v.lpsMm).norm();
                    if (dist > 1.0)
                        Logger::instance().warning(QString(
                            "[LMQC] T%1 %2: loaded landmark differs from ALI k=0 by %3 mm "
                            "(different ALI run/version); QC uses the probe position")
                            .arg(t).arg(v.label).arg(dist, 0, 'f', 2));
                }
            }
        }
        for (const auto& v : rep.landmarks)
            Logger::instance().info(QString("[LMQC] T%1 %2 %3 %4")
                .arg(t).arg(v.label, -7)
                .arg(LandmarkQualityEvaluator::verdictName(v.verdict), -7).arg(v.reason));
        reports.push_back(rep);
    }
    m_lmqcPatient = patient;
    m_lmqcReports = reports;
    return true;
}

StableRegionMask::Result PipelineManager::buildStableRegion(StableRegionMask::Parameters& stableParams)
{
    if (m_initializationMode != "auto")
        return StableRegionMask::build(*m_volumes[0],
                                       m_allTimepointLandmarks.empty() ? std::vector<Landmark>{}
                                                                       : m_allTimepointLandmarks[0],
                                       stableParams);
    StableRegionMask::Result out;
    if (!ensureLandmarkQc()) {
        out.errorMessage = "landmark QC / provenance unavailable";
        return out;
    }
    const QString path = qEnvironmentVariable("CBCTALIGN_STABLE_CONFIG");
    QString err;
    if (path.isEmpty() || !StableRegionBuilder::loadConfig(path, m_stableCfg, err)) {
        out.errorMessage = QString("CBCTALIGN_INIT=auto requires CBCTALIGN_STABLE_CONFIG "
                                   "(stable-region declaration) %1").arg(err);
        return out;
    }
    if (!m_stableCfg.patient.isEmpty() && m_stableCfg.patient != m_lmqcPatient) {
        out.errorMessage = QString("stable-region config is for '%1', reports are for '%2'")
                               .arg(m_stableCfg.patient, m_lmqcPatient);
        return out;
    }
    const auto built = StableRegionBuilder::build(*m_volumes[0], m_stableCfg);
    m_stableStats = built.stats;
    writeJson(QString("%1_stable_region.json").arg(m_lmqcPatient),
              QJsonObject{{"declaration", StableRegionBuilder::toJson(m_stableCfg)},
                          {"stats", StableRegionBuilder::toJson(built.stats)},
                          {"success", built.success}, {"error", built.errorMessage}});
    if (built.mask && !qcDir().isEmpty()) {
        const QString mp = QDir(qcDir()).filePath(QString("%1_T0_stable_region.nii.gz").arg(m_lmqcPatient));
        if (StableRegionBuilder::writeMask(built.mask, mp))
            Logger::instance().info(QString("[STABLE-ROI] mask for visual QC: %1").arg(mp));
    }
    if (!built.success) {
        out.errorMessage = built.errorMessage;
        return out;
    }
    m_stableOmega = built.mask;
    stableParams.minMaskVoxels = static_cast<int>(
        std::ceil(m_stableCfg.minVolumeCm3 * 1000.0 / built.stats.voxelVolumeMm3));
    out.success = true;
    out.mask = built.mask;
    out.selectedRegion = "image:" + m_stableCfg.referenceBody;
    out.voxelCount = static_cast<int>(built.stats.nFinal);
    const auto sz = m_volumes[0]->getITKImage()->GetLargestPossibleRegion().GetSize();
    const long long total = static_cast<long long>(sz[0]) * sz[1] * sz[2];
    out.totalVoxels = static_cast<int>(std::min<long long>(total, std::numeric_limits<int>::max()));
    out.fraction = total > 0 ? static_cast<double>(built.stats.nFinal) / total : 0.0;
    out.foregroundThreshold = built.stats.boneThreshold;
    return out;
}

RegistrationMaskType::Pointer PipelineManager::pairStableSupport(
    size_t i, RegistrationMaskType::Pointer omega, const Eigen::Matrix4d& fixedToMoving, int* kept)
{
    if (m_initializationMode != "auto")
        return StableRegionMask::intersectWithMovingSupport(*m_volumes[0], *m_volumes[i], omega,
                                                            fixedToMoving, kept);
    if (!m_movingExclusion.count(i)) {
        double thr = 0.0, vol = 0.0;
        int comps = 0;
        m_movingExclusion[i] = StableRegionBuilder::movingExclusion(*m_volumes[i], m_stableCfg,
                                                                    &thr, &comps, &vol);
        Logger::instance().info(QString("[STABLE-ROI] T%1 metal exclusion: %2")
            .arg(i).arg(m_movingExclusion[i]
                            ? QString(">= %1: %2 component(s), %3 mm3 (+%4 mm)").arg(thr, 0, 'f', 1)
                                  .arg(comps).arg(vol, 0, 'f', 1).arg(m_stableCfg.metalMarginMm)
                            : QString("off")));
    }
    long long n = 0;
    auto mask = StableRegionBuilder::pairSupport(*m_volumes[0], *m_volumes[i], omega, fixedToMoving,
                                                 m_movingExclusion[i], &n);
    if (kept) *kept = static_cast<int>(n);
    Logger::instance().info(QString("[STABLE-ROI] T0->T%1 common stable support: %2 voxels (%3 cm3)")
        .arg(i).arg(n).arg(n * m_stableStats.voxelVolumeMm3 / 1000.0, 0, 'f', 2));
    return mask;
}

bool PipelineManager::registrationQc(size_t i, const RigidRegistration::Parameters& base,
                                     const RegistrationResult& coarse, const RegistrationResult& fine,
                                     RegistrationMaskType::Pointer pairMask,
                                     const RigidRegistration::Parameters& fineParams)
{
    auto& log = Logger::instance();
    const auto sp = m_volumes[0]->getITKImage()->GetSpacing();
    RegistrationQC::Thresholds th;
    th.voxelMm = std::min({sp[0], sp[1], sp[2]});
    th.minVolumeCm3 = m_stableCfg.minVolumeCm3;
    const auto roi = StableRegionBuilder::roiPoints(m_stableStats);
    const double supportCm3 = maskVolumeCm3(pairMask);
    const double coarseToFine = RegistrationQC::maxDisplacementMm(coarse.transform, fine.transform, roi);

    RegistrationQC::SplitHalf sh;
    if (qEnvironmentVariable("CBCTALIGN_QC_SPLITHALF", "1").trimmed() != "0")
        sh = RegistrationQC::splitHalf(m_registration, *m_volumes[0], *m_volumes[i], pairMask,
                                       fineParams, fine.transform, roi);

    std::vector<RegistrationQC::Variant> sens;
    if (qEnvironmentVariable("CBCTALIGN_QC_SENSITIVITY").trimmed() == "1") {
        struct V { QString name; std::function<void(StableRegionBuilder::Config&)> f; bool metal; };
        std::vector<V> vs = {
            {"shell_1.0mm", [](auto& c) { c.shellMm = 1.0; }, false},
            {"shell_3.0mm", [](auto& c) { c.shellMm = 3.0; }, false},
            {"bone_threshold_x0.9", [](auto& c) { c.boneThresholdScale *= 0.9; }, false},
            {"bone_threshold_x1.1", [](auto& c) { c.boneThresholdScale *= 1.1; }, false},
            {"metal_off", [](auto& c) { c.metalMode = "off"; }, true}};
        if (m_stableStats.hasSurgicalRegion) {
            vs.push_back({"margin_3mm", [](auto& c) { c.exclusionMarginMm = 3.0; }, false});
            vs.push_back({"margin_8mm", [](auto& c) { c.exclusionMarginMm = 8.0; }, false});
        }
        if (m_stableCfg.metalMode == "quantile")
            vs.push_back({"metal_q0.9995", [](auto& c) { c.metalValue = 0.9995; }, true});
        for (const auto& v : vs) {
            RegistrationQC::Variant r;
            r.name = v.name;
            auto cfg = m_stableCfg;
            v.f(cfg);
            if (!m_stableVariants.count(v.name)) {
                const auto b = StableRegionBuilder::build(*m_volumes[0], cfg);
                m_stableVariants[v.name] = b.success ? b.mask : nullptr;
            }
            const auto omega = m_stableVariants[v.name];
            if (!omega) { r.error = "variant stable region below minimum"; sens.push_back(r); continue; }
            auto excl = v.metal ? StableRegionBuilder::movingExclusion(*m_volumes[i], cfg)
                                : m_movingExclusion[i];
            long long n = 0;
            auto support = StableRegionBuilder::pairSupport(*m_volumes[0], *m_volumes[i], omega,
                                                            coarse.transform, excl, &n);
            r.volumeCm3 = n * m_stableStats.voxelVolumeMm3 / 1000.0;
            m_registration.setParameters(fineParams);
            const auto rv = m_registration.align(*m_volumes[0], *m_volumes[i], support);
            r.ok = rv.converged && rv.errorMessage.isEmpty();
            r.displacementMm = RegistrationQC::maxDisplacementMm(rv.transform, fine.transform, roi);
            if (!r.ok) r.error = rv.errorMessage.isEmpty() ? "not converged" : rv.errorMessage;
            log.info(QString("[QC] sensitivity %1: %2 mm at the surgical ROI").arg(v.name)
                .arg(r.displacementMm, 0, 'f', 3));
            sens.push_back(r);
        }
    }

    const auto verdict = RegistrationQC::verdict(fine.converged, supportCm3, sh, sens,
                                                 m_stableStats.hasSurgicalRegion, th);
    QJsonObject qc{
        {"patient", m_lmqcPatient}, {"pair", QString("T0->T%1").arg(i)},
        {"verdict", RegistrationQC::toJson(verdict)},
        {"voxel_mm", th.voxelMm},
        {"roi_min_lps_mm", QJsonArray{m_stableStats.roiMin.x(), m_stableStats.roiMin.y(), m_stableStats.roiMin.z()}},
        {"roi_max_lps_mm", QJsonArray{m_stableStats.roiMax.x(), m_stableStats.roiMax.y(), m_stableStats.roiMax.z()}},
        {"support_cm3", supportCm3}, {"fine_converged", fine.converged},
        {"fine_stop", fine.stopCondition}, {"fine_metric", fine.finalMetric},
        {"coarse_to_fine_mm", coarseToFine},
        {"split_half", RegistrationQC::toJson(sh)},
        {"sensitivity", RegistrationQC::toJson(sens)},
        {"stable_region_config_sha256", m_stableCfg.sha256},
        {"ali_manifest_sha256", m_aliManifest.sha256}};

    const QSet<QString> capPairs = envLabelSet("CBCTALIGN_CAPTURE_PAIRS");
    if (qEnvironmentVariable("CBCTALIGN_CAPTURE_RANGE").trimmed() == "1" &&
        (capPairs.isEmpty() || capPairs.contains(QString::number(i)))) {
        Eigen::Vector3d c, bmin, bmax;
        RegistrationInitializerSelector::maskCentroidAndBounds(
            RigidRegistration::computeForegroundMask(*m_volumes[0], base.maskAirThreshold), c, bmin, bmax);
        const int minVox = static_cast<int>(std::ceil(m_stableCfg.minVolumeCm3 * 1000.0 /
                                                      m_stableStats.voxelVolumeMm3));
        auto supportFn = [&](const Eigen::Matrix4d& T) -> RegistrationMaskType::Pointer {
            int n = 0;
            auto m = pairStableSupport(i, m_stableOmega, T, &n);
            return n >= minVox ? m : nullptr;
        };
        log.info(QString("[CAPTURE] T0->T%1: 54 perturbed runs (rotations about the T0 foreground "
                         "centroid, translations), success = final within %2 mm at the ROI")
            .arg(i).arg(th.voxelMm));
        const auto pts = RegistrationQC::captureRange(
            m_registration, *m_volumes[0], *m_volumes[i], fine.transform, c, base, fineParams,
            supportFn, roi, th.voxelMm, {5, 10, 15, 20, 30}, {5, 10, 20, 30});
        const auto sum = RegistrationQC::summarize(pts);
        qc["capture_range"] = RegistrationQC::toJson(pts, sum);
        log.info(QString("[CAPTURE] T0->T%1: translation capture %2 mm, rotation capture "
                         "x %3 / y %4 / z %5 deg")
            .arg(i).arg(sum.translationMm).arg(sum.rotationDeg.x()).arg(sum.rotationDeg.y())
            .arg(sum.rotationDeg.z()));
    }
    m_registration.setParameters(fineParams);

    log.info(QString("[QC] ===== Registration QC: %1  T0 -> T%2: %3 =====")
        .arg(m_lmqcPatient).arg(i).arg(verdict.status));
    log.info(QString("[QC] support %1 cm3 | fine moved coarse by %2 mm at the ROI | split-half "
                     "disagreement %3 mm (halves %4 / %5 cm3)")
        .arg(supportCm3, 0, 'f', 2).arg(coarseToFine, 0, 'f', 3)
        .arg(sh.disagreementMm, 0, 'f', 3).arg(sh.volumeCm3A, 0, 'f', 2).arg(sh.volumeCm3B, 0, 'f', 2));
    for (const auto& r : verdict.reasons)
        (verdict.status == "FAIL" ? log.error(QString("[QC] %1").arg(r))
                                  : log.warning(QString("[QC] %1").arg(r)));
    writeJson(QString("%1_registration_qc_T0-T%2.json").arg(m_lmqcPatient).arg(i), qc);

    if (verdict.status == "FAIL") {
        log.error(QString("[QC] T0->T%1 rejected: final transform is not accepted for downstream bone-change analysis")
                      .arg(i));
        return false;
    }
    return true;
}

bool PipelineManager::autoInitialize(size_t i, RigidRegistration::Parameters& params)
{
    if (!ensureLandmarkQc() || i >= m_lmqcReports.size()) {
        Logger::instance().error(QString("[INIT] T0->T%1: landmark QC unavailable").arg(i));
        return false;
    }
    const auto& t0 = m_lmqcReports[0];
    const auto& ti = m_lmqcReports[i];
    const auto decision = LandmarkQualityEvaluator::decidePair(t0, ti, m_lmqcThresholds);

    RegistrationInitializerSelector::Parameters sel;
    sel.multiStart = qEnvironmentVariable("CBCTALIGN_MULTISTART", "1").trimmed() != "0";
    const auto result = RegistrationInitializerSelector::run(
        m_registration, *m_volumes[0], *m_volumes[i],
        decision.useLandmarks ? &decision.fixedToMoving : nullptr, params, sel);

    auto& log = Logger::instance();
    log.info(QString("[QC] ===== Initialization QC: %1  T0 -> T%2 =====").arg(m_lmqcPatient).arg(i));
    QStringList labels;
    for (const auto& v : t0.landmarks) labels << v.label;
    for (const auto& v : ti.landmarks) if (!labels.contains(v.label)) labels << v.label;
    for (const auto& l : labels) {
        const auto* a = t0.find(l);
        const auto* b = ti.find(l);
        log.info(QString("[QC] %1 T0: %2 | T%3: %4").arg(l, -7)
            .arg(a ? LandmarkQualityEvaluator::verdictName(a->verdict) + " " + a->reason : "not probed", -62)
            .arg(i)
            .arg(b ? LandmarkQualityEvaluator::verdictName(b->verdict) + " " + b->reason : "not probed"));
    }
    log.info(QString("[QC] common accepted: [%1]%2 -> %3 (%4)")
        .arg(decision.commonAccepted.join(","))
        .arg(decision.g5Rejected.isEmpty() ? "" : " G5 removed [" + decision.g5Rejected.join(",") + "]")
        .arg(decision.status, decision.message));
    if (decision.freMm >= 0)
        log.info(QString("[QC] Kabsch [%1]: rotation %2 deg, FRE %3 mm, seed uncertainty (95th pct) "
                         "%4 mm / %5 deg")
            .arg(decision.used.join(",")).arg(decision.rotationDeg, 0, 'f', 1)
            .arg(decision.freMm, 0, 'f', 2).arg(decision.seedTranslation95Mm, 0, 'f', 1)
            .arg(decision.seedRotation95Deg, 0, 'f', 1));
    log.info(QString("[QC] initializer: %1 seed, %2")
        .arg(result.seedSource)
        .arg(sel.multiStart ? QString("%1-start rotation grid").arg(result.candidates.size())
                            : QString("multi-start disabled")));

    writeJson(QString("%1_init_qc_T0-T%2.json").arg(m_lmqcPatient).arg(i), QJsonObject{
        {"patient", m_lmqcPatient}, {"pair", QString("T0->T%1").arg(i)},
        {"ali_manifest", m_aliManifest.path}, {"ali_manifest_sha256", m_aliManifest.sha256},
        {"ali_commit", m_aliManifest.aliCommit},
        {"thresholds", LandmarkQualityEvaluator::toJson(m_lmqcThresholds)},
        {"T0", LandmarkQualityEvaluator::toJson(t0)},
        {QString("T%1").arg(i), LandmarkQualityEvaluator::toJson(ti)},
        {"landmark_decision", LandmarkQualityEvaluator::toJson(decision)},
        {"initializer", RegistrationInitializerSelector::toJson(result)},
        {"multi_start", sel.multiStart}});

    if (!result.success) {
        log.error(QString("[INIT] T0->T%1: initializer failed: %2").arg(i).arg(result.errorMessage));
        return false;
    }
    params.initMethod = RigidRegistration::InitMethod::ExplicitTransform;
    params.initialTransform = result.best;
    log.info(QString("[R4] T0->T%1: auto initialization (%2 seed) handed to coarse MI")
        .arg(i).arg(result.seedSource));
    return true;
}

} // namespace CBCTAlign
