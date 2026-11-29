#include "StableRegionBuilder.h"
#include "CBCTVolume.h"
#include "Logger.h"
#include "RigidRegistration.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>

#include <itkBinaryBallStructuringElement.h>
#include <itkBinaryMorphologicalOpeningImageFilter.h>
#include <itkConnectedComponentImageFilter.h>
#include <itkRelabelComponentImageFilter.h>
#include <itkImageFileReader.h>
#include <itkImageFileWriter.h>
#include <itkImageRegionConstIteratorWithIndex.h>
#include <itkImageRegionIterator.h>
#include <itkImageRegionIteratorWithIndex.h>
#include <itkNearestNeighborInterpolateImageFunction.h>
#include <itkOtsuThresholdImageFilter.h>
#include <itkResampleImageFilter.h>
#include <itkSignedMaurerDistanceMapImageFilter.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace CBCTAlign {
namespace {

using Mask = StableRegionBuilder::MaskImageType;
using MaskPtr = StableRegionBuilder::MaskPointer;
using FloatImage = itk::Image<float, 3>;
using LabelImage = itk::Image<int, 3>;

QString sha256File(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(&f);
    return QString::fromLatin1(h.result().toHex());
}

MaskPtr newMask(const ImageType* ref, unsigned char fill)
{
    auto m = Mask::New();
    m->SetRegions(ref->GetLargestPossibleRegion());
    m->CopyInformation(ref);
    m->Allocate();
    m->FillBuffer(fill);
    return m;
}

long long count(const Mask* m)
{
    long long n = 0;
    itk::ImageRegionConstIterator<Mask> it(m, m->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) n += (it.Get() != 0);
    return n;
}

// Euclidean dilation by r mm (exact, physical units). r <= 0: copy.
MaskPtr dilate(const MaskPtr& m, double r)
{
    auto out = Mask::New();
    out->SetRegions(m->GetLargestPossibleRegion());
    out->CopyInformation(m);
    out->Allocate();
    if (r <= 0.0 || count(m) == 0) {
        itk::ImageRegionConstIterator<Mask> s(m, m->GetLargestPossibleRegion());
        itk::ImageRegionIterator<Mask> d(out, out->GetLargestPossibleRegion());
        for (s.GoToBegin(), d.GoToBegin(); !s.IsAtEnd(); ++s, ++d) d.Set(s.Get() ? 1 : 0);
        return out;
    }
    auto dm = itk::SignedMaurerDistanceMapImageFilter<Mask, FloatImage>::New();
    dm->SetInput(m);
    dm->SetUseImageSpacing(true);
    dm->SetSquaredDistance(false);
    dm->SetInsideIsPositive(false);
    dm->SetBackgroundValue(0);
    dm->Update();
    itk::ImageRegionConstIterator<FloatImage> s(dm->GetOutput(), m->GetLargestPossibleRegion());
    itk::ImageRegionIterator<Mask> d(out, out->GetLargestPossibleRegion());
    for (s.GoToBegin(), d.GoToBegin(); !s.IsAtEnd(); ++s, ++d)
        d.Set(s.Get() <= r ? 1 : 0);
    return out;
}

// Label file -> fixed grid (nearest neighbour, physical space), selected labels -> 1.
MaskPtr rasterizeLabelFile(const QString& path, const QList<int>& labels,
                           const ImageType* ref, QString& error)
{
    try {
        auto reader = itk::ImageFileReader<LabelImage>::New();
        reader->SetFileName(path.toStdString());
        reader->Update();
        auto rs = itk::ResampleImageFilter<LabelImage, LabelImage>::New();
        rs->SetInput(reader->GetOutput());
        rs->SetInterpolator(itk::NearestNeighborInterpolateImageFunction<LabelImage, double>::New());
        rs->SetOutputOrigin(ref->GetOrigin());
        rs->SetOutputSpacing(ref->GetSpacing());
        rs->SetOutputDirection(ref->GetDirection());
        rs->SetSize(ref->GetLargestPossibleRegion().GetSize());
        rs->SetOutputStartIndex(ref->GetLargestPossibleRegion().GetIndex());
        rs->SetDefaultPixelValue(0);
        rs->Update();
        auto m = newMask(ref, 0);
        itk::ImageRegionConstIterator<LabelImage> s(rs->GetOutput(), m->GetLargestPossibleRegion());
        itk::ImageRegionIterator<Mask> d(m, m->GetLargestPossibleRegion());
        for (s.GoToBegin(), d.GoToBegin(); !s.IsAtEnd(); ++s, ++d) {
            const int v = s.Get();
            d.Set((labels.isEmpty() ? v != 0 : labels.contains(v)) ? 1 : 0);
        }
        return m;
    } catch (const itk::ExceptionObject& ex) {
        error = QString("cannot read %1: %2").arg(path, ex.what());
        return nullptr;
    }
}

// mode "and": voxel kept if every primitive contains it; "or": if any does.
void applyPrimitives(const MaskPtr& m, const std::vector<StableRegionBuilder::Primitive>& prims,
                     bool conjunction)
{
    if (prims.empty()) return;
    itk::ImageRegionIteratorWithIndex<Mask> it(m, m->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        if (conjunction && it.Get() == 0) continue;
        Mask::PointType q;
        m->TransformIndexToPhysicalPoint(it.GetIndex(), q);
        const Eigen::Vector3d p(q[0], q[1], q[2]);
        if (conjunction) {
            for (const auto& pr : prims)
                if (!pr.contains(p)) { it.Set(0); break; }
        } else if (it.Get() == 0) {
            for (const auto& pr : prims)
                if (pr.contains(p)) { it.Set(1); break; }
        }
    }
}

float foregroundQuantile(const ImageType* img, const Mask* fg, double q)
{
    std::vector<float> v;
    itk::ImageRegionConstIterator<ImageType> a(img, img->GetLargestPossibleRegion());
    itk::ImageRegionConstIterator<Mask> b(fg, fg->GetLargestPossibleRegion());
    for (a.GoToBegin(), b.GoToBegin(); !a.IsAtEnd(); ++a, ++b)
        if (b.Get()) v.push_back(a.Get());
    if (v.empty()) return std::numeric_limits<float>::max();
    const size_t k = static_cast<size_t>(std::floor(std::clamp(q, 0.0, 1.0) * (v.size() - 1)));
    std::nth_element(v.begin(), v.begin() + static_cast<long>(k), v.end());
    return v[k];
}

// Metal = connected components above the threshold of at least
// metalMinComponentMm3 (implants, crowns), dilated by metalMarginMm.
MaskPtr metalMask(const ImageType* img, const Mask* fg, const StableRegionBuilder::Config& c,
                  double* thr, int* nComp, double* volMm3)
{
    if (c.metalMode == "off") return nullptr;
    const float t = c.metalMode == "absolute" ? static_cast<float>(c.metalValue)
                                              : foregroundQuantile(img, fg, c.metalValue);
    if (thr) *thr = t;
    auto m = newMask(img, 0);
    itk::ImageRegionConstIterator<ImageType> a(img, img->GetLargestPossibleRegion());
    itk::ImageRegionIterator<Mask> d(m, m->GetLargestPossibleRegion());
    for (a.GoToBegin(), d.GoToBegin(); !a.IsAtEnd(); ++a, ++d) d.Set(a.Get() >= t ? 1 : 0);

    using LabelImg = itk::Image<unsigned int, 3>;
    auto cc = itk::ConnectedComponentImageFilter<Mask, LabelImg>::New();
    cc->SetInput(m);
    cc->SetFullyConnected(true);
    const auto sp = img->GetSpacing();
    const double voxMm3 = sp[0] * sp[1] * sp[2];
    auto rl = itk::RelabelComponentImageFilter<LabelImg, LabelImg>::New();
    rl->SetInput(cc->GetOutput());
    rl->SetMinimumObjectSize(static_cast<itk::SizeValueType>(std::ceil(c.metalMinComponentMm3 / voxMm3)));
    rl->Update();
    long long n = 0;
    itk::ImageRegionConstIterator<LabelImg> l(rl->GetOutput(), m->GetLargestPossibleRegion());
    for (l.GoToBegin(), d.GoToBegin(); !l.IsAtEnd(); ++l, ++d) {
        d.Set(l.Get() ? 1 : 0);
        n += (l.Get() != 0);
    }
    if (nComp) *nComp = static_cast<int>(rl->GetNumberOfObjects());
    if (volMm3) *volMm3 = n * voxMm3;
    return dilate(m, c.metalMarginMm);
}

Eigen::Vector3d vec3(const QJsonValue& v, bool ras, bool* ok)
{
    const QJsonArray a = v.toArray();
    *ok = a.size() == 3;
    if (!*ok) return Eigen::Vector3d::Zero();
    Eigen::Vector3d p(a[0].toDouble(), a[1].toDouble(), a[2].toDouble());
    if (ras) { p.x() = -p.x(); p.y() = -p.y(); }          // RAS (Slicer) -> LPS
    return p;
}

bool parsePrimitives(const QJsonArray& arr, bool ras, std::vector<StableRegionBuilder::Primitive>& out,
                     QString& error)
{
    for (const auto& v : arr) {
        const QJsonObject o = v.toObject();
        StableRegionBuilder::Primitive p;
        p.type = o.value("type").toString().toLower();
        bool ok1 = true, ok2 = true;
        if (p.type == "sphere") {
            p.a = vec3(o.value("center"), ras, &ok1);
            p.radiusMm = o.value("radius_mm").toDouble(-1.0);
            ok2 = p.radiusMm > 0;
        } else if (p.type == "box") {
            const Eigen::Vector3d c1 = vec3(o.value("min"), ras, &ok1);
            const Eigen::Vector3d c2 = vec3(o.value("max"), ras, &ok2);
            p.a = c1.cwiseMin(c2);           // RAS->LPS flips the order of x and y
            p.b = c1.cwiseMax(c2);
        } else if (p.type == "halfspace") {
            p.a = vec3(o.value("point"), ras, &ok1);
            p.b = vec3(o.value("normal"), ras, &ok2);
            ok2 = ok2 && p.b.norm() > 0;
        } else {
            error = QString("unknown primitive type '%1'").arg(p.type);
            return false;
        }
        if (!ok1 || !ok2) {
            error = QString("malformed %1 primitive").arg(p.type);
            return false;
        }
        out.push_back(p);
    }
    return true;
}

QJsonArray v3(const Eigen::Vector3d& v) { return QJsonArray{v.x(), v.y(), v.z()}; }

} // namespace

bool StableRegionBuilder::Primitive::contains(const Eigen::Vector3d& p) const
{
    if (type == "sphere") return (p - a).norm() <= radiusMm;
    if (type == "box") return (p.array() >= a.array()).all() && (p.array() <= b.array()).all();
    if (type == "halfspace") return (p - a).dot(b) >= 0.0;
    return false;
}

bool StableRegionBuilder::loadConfig(const QString& path, Config& c, QString& error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) { error = QString("cannot open %1").arg(path); return false; }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (!doc.isObject()) { error = QString("%1: %2").arg(path, pe.errorString()); return false; }
    const QJsonObject r = doc.object();
    const QDir base = QFileInfo(path).absoluteDir();
    c = Config{};
    c.path = QFileInfo(path).absoluteFilePath();
    c.sha256 = sha256File(path);
    c.patient = r.value("patient").toString();
    c.declaredBy = r.value("declared_by").toString();
    c.declaredOn = r.value("declared_on").toString();
    c.source = r.value("source").toString();
    const QString cs = r.value("coordinate_system").toString("LPS").toUpper();
    if (cs != "LPS" && cs != "RAS") { error = "coordinate_system must be LPS or RAS"; return false; }
    const bool ras = cs == "RAS";

    auto labels = [](const QJsonValue& v) {
        QList<int> out;
        for (const auto& x : v.toArray()) out << x.toInt();
        return out;
    };
    const QJsonObject ref = r.value("reference").toObject();
    c.referenceBody = ref.value("body").toString();
    if (ref.contains("mask_file")) {
        c.referenceMaskFile = base.absoluteFilePath(ref.value("mask_file").toString());
        c.referenceMaskSha256 = sha256File(c.referenceMaskFile);
        if (c.referenceMaskSha256.isEmpty()) { error = "cannot read " + c.referenceMaskFile; return false; }
    }
    c.referenceLabels = labels(ref.value("labels"));
    if (!parsePrimitives(ref.value("primitives").toArray(), ras, c.referencePrimitives, error))
        return false;
    if (c.referenceMaskFile.isEmpty() && c.referencePrimitives.empty()) {
        error = "reference.mask_file or reference.primitives must declare the reference bone";
        return false;
    }
    if (c.referenceBody.isEmpty()) { error = "reference.body (e.g. maxilla) is required"; return false; }

    const QJsonObject sur = r.value("surgical_site").toObject();
    if (sur.contains("mask_file")) {
        c.exclusionMaskFile = base.absoluteFilePath(sur.value("mask_file").toString());
        c.exclusionMaskSha256 = sha256File(c.exclusionMaskFile);
        if (c.exclusionMaskSha256.isEmpty()) { error = "cannot read " + c.exclusionMaskFile; return false; }
    }
    c.exclusionLabels = labels(sur.value("labels"));
    if (!parsePrimitives(sur.value("primitives").toArray(), ras, c.exclusionPrimitives, error))
        return false;
    if (c.exclusionMaskFile.isEmpty() && c.exclusionPrimitives.empty()) {
        error = "surgical_site.mask_file or surgical_site.primitives is required in auto mode";
        return false;
    }

    const QJsonObject p = r.value("parameters").toObject();
    c.exclusionMarginMm = p.value("exclusion_margin_mm").toDouble(c.exclusionMarginMm);
    c.shellMm = p.value("shell_mm").toDouble(c.shellMm);
    c.boneThresholdScale = p.value("bone_threshold_scale").toDouble(c.boneThresholdScale);
    c.minVolumeCm3 = p.value("min_volume_cm3").toDouble(c.minVolumeCm3);
    c.minSurgicalOnReference = p.value("min_surgical_on_reference").toDouble(c.minSurgicalOnReference);
    const QJsonObject metal = p.value("metal").toObject();
    c.metalMode = metal.value("mode").toString(c.metalMode).toLower();
    c.metalValue = metal.value("value").toDouble(c.metalValue);
    c.metalMarginMm = metal.value("margin_mm").toDouble(c.metalMarginMm);
    c.metalMinComponentMm3 = metal.value("min_component_mm3").toDouble(c.metalMinComponentMm3);
    if (c.metalMode != "quantile" && c.metalMode != "absolute" && c.metalMode != "off") {
        error = "parameters.metal.mode must be quantile, absolute or off";
        return false;
    }
    return true;
}

StableRegionBuilder::Result StableRegionBuilder::build(const CBCTVolume& fixed, const Config& c)
{
    Result res;
    if (!fixed.isLoaded()) { res.errorMessage = "fixed volume not loaded"; return res; }
    const ImageType* img = fixed.getITKImage();
    const auto sp = img->GetSpacing();
    Stats& s = res.stats;
    s.voxelVolumeMm3 = sp[0] * sp[1] * sp[2];

    // F: foreground (same construction as the registration's air-exclusion mask)
    MaskPtr fg = RigidRegistration::computeForegroundMask(fixed);
    s.nForeground = count(fg);

    // B: bone = upper Otsu class inside the foreground, opened (radius 1 voxel)
    auto otsu = itk::OtsuThresholdImageFilter<ImageType, Mask, Mask>::New();
    otsu->SetInput(img);
    otsu->SetMaskImage(fg);
    otsu->SetMaskValue(1);
    otsu->SetNumberOfHistogramBins(256);
    otsu->Update();
    s.boneThreshold = otsu->GetThreshold() * c.boneThresholdScale;
    auto bone = newMask(img, 0);
    {
        itk::ImageRegionConstIterator<ImageType> a(img, img->GetLargestPossibleRegion());
        itk::ImageRegionConstIterator<Mask> f(fg, fg->GetLargestPossibleRegion());
        itk::ImageRegionIterator<Mask> d(bone, bone->GetLargestPossibleRegion());
        for (a.GoToBegin(), f.GoToBegin(), d.GoToBegin(); !a.IsAtEnd(); ++a, ++f, ++d)
            d.Set(f.Get() && a.Get() >= s.boneThreshold ? 1 : 0);
    }
    using Ball = itk::BinaryBallStructuringElement<unsigned char, 3>;
    Ball ball;
    ball.SetRadius(1);
    ball.CreateStructuringElement();
    auto open = itk::BinaryMorphologicalOpeningImageFilter<Mask, Mask, Ball>::New();
    open->SetInput(bone);
    open->SetKernel(ball);
    open->SetForegroundValue(1);
    open->Update();
    MaskPtr boneOpen = open->GetOutput();
    s.nBone = count(boneOpen);
    MaskPtr omega = dilate(boneOpen, c.shellMm);
    {   // bone shell restricted to the (dilated) imaged object
        MaskPtr fgS = dilate(fg, c.shellMm);
        itk::ImageRegionIterator<Mask> o(omega, omega->GetLargestPossibleRegion());
        itk::ImageRegionConstIterator<Mask> f(fgS, fgS->GetLargestPossibleRegion());
        for (o.GoToBegin(), f.GoToBegin(); !o.IsAtEnd(); ++o, ++f) if (!f.Get()) o.Set(0);
    }
    s.nBoneShell = count(omega);

    // R: declared reference bone (label file AND primitives), dilated by the shell
    MaskPtr ref;
    if (!c.referenceMaskFile.isEmpty()) {
        ref = rasterizeLabelFile(c.referenceMaskFile, c.referenceLabels, img, res.errorMessage);
        if (!ref) return res;
        if (count(ref) == 0) {
            res.errorMessage = "reference mask has no voxel with the declared label(s) on the T0 grid";
            return res;
        }
    } else {
        ref = newMask(img, 1);
    }
    applyPrimitives(ref, c.referencePrimitives, true);
    MaskPtr refS = dilate(ref, c.shellMm);
    {
        itk::ImageRegionIterator<Mask> o(omega, omega->GetLargestPossibleRegion());
        itk::ImageRegionConstIterator<Mask> r(refS, refS->GetLargestPossibleRegion());
        for (o.GoToBegin(), r.GoToBegin(); !o.IsAtEnd(); ++o, ++r) if (!r.Get()) o.Set(0);
    }
    s.nReference = count(omega);

    // S: declared surgical site (union), checked against R, removed with margin
    MaskPtr sur;
    if (!c.exclusionMaskFile.isEmpty()) {
        sur = rasterizeLabelFile(c.exclusionMaskFile, c.exclusionLabels, img, res.errorMessage);
        if (!sur) return res;
    } else {
        sur = newMask(img, 0);
    }
    applyPrimitives(sur, c.exclusionPrimitives, false);
    long long nSur = 0, nSurBone = 0, nSurBoneOnRef = 0;
    {
        Eigen::Vector3d mn = Eigen::Vector3d::Constant(1e30), mx = Eigen::Vector3d::Constant(-1e30);
        itk::ImageRegionConstIteratorWithIndex<Mask> si(sur, sur->GetLargestPossibleRegion());
        for (si.GoToBegin(); !si.IsAtEnd(); ++si) {
            if (!si.Get()) continue;
            ++nSur;
            Mask::PointType q;
            sur->TransformIndexToPhysicalPoint(si.GetIndex(), q);
            const Eigen::Vector3d p(q[0], q[1], q[2]);
            mn = mn.cwiseMin(p);
            mx = mx.cwiseMax(p);
        }
        s.hasSurgicalRegion = nSur > 0;
        if (s.hasSurgicalRegion) { s.roiMin = mn; s.roiMax = mx; }
    }
    if (!s.hasSurgicalRegion) {
        res.errorMessage = "declared surgical site is empty on the T0 grid";
        return res;
    }
    if (s.hasSurgicalRegion) {
        // The host bone around the site (site + margin) must lie on the declared
        // reference bone; at T0 the site itself may be a defect without bone.
        MaskPtr surM = dilate(sur, c.exclusionMarginMm);
        nSurBone = nSurBoneOnRef = 0;
        itk::ImageRegionConstIterator<Mask> x(surM, surM->GetLargestPossibleRegion());
        itk::ImageRegionConstIterator<Mask> bi(boneOpen, boneOpen->GetLargestPossibleRegion());
        itk::ImageRegionConstIterator<Mask> ri(refS, refS->GetLargestPossibleRegion());
        for (x.GoToBegin(), bi.GoToBegin(), ri.GoToBegin(); !x.IsAtEnd(); ++x, ++bi, ++ri)
            if (x.Get() && bi.Get()) { ++nSurBone; nSurBoneOnRef += ri.Get() ? 1 : 0; }
        if (nSurBone > 0) {
            s.surgicalBoneOnReference = static_cast<double>(nSurBoneOnRef) / nSurBone;
            if (s.surgicalBoneOnReference < c.minSurgicalOnReference) {
                res.errorMessage = QString(
                    "declared surgical site is not on the declared reference bone '%1' "
                    "(%2% of the bone within %3 mm of the site lies in the reference region, "
                    "%4% required)")
                    .arg(c.referenceBody).arg(100.0 * s.surgicalBoneOnReference, 0, 'f', 1)
                    .arg(c.exclusionMarginMm, 0, 'f', 1).arg(100.0 * c.minSurgicalOnReference, 0, 'f', 0);
                return res;
            }
        }
        itk::ImageRegionIterator<Mask> o(omega, omega->GetLargestPossibleRegion());
        for (o.GoToBegin(), x.GoToBegin(); !o.IsAtEnd(); ++o, ++x) if (x.Get()) o.Set(0);
    }
    s.nAfterExclusion = count(omega);

    // M: metal / saturation in T0, removed with margin
    if (MaskPtr metal = metalMask(img, fg, c, &s.metalThreshold, &s.metalComponents,
                                  &s.metalVolumeMm3)) {
        itk::ImageRegionIterator<Mask> o(omega, omega->GetLargestPossibleRegion());
        itk::ImageRegionConstIterator<Mask> x(metal, metal->GetLargestPossibleRegion());
        for (o.GoToBegin(), x.GoToBegin(); !o.IsAtEnd(); ++o, ++x) if (x.Get()) o.Set(0);
    }

    long long n = 0;
    Eigen::Matrix3d cov;
    Eigen::Vector3d bmin, bmax;
    moments(omega, n, s.centroid, cov, bmin, bmax);
    s.nFinal = n;
    s.volumeCm3 = n * s.voxelVolumeMm3 / 1000.0;
    if (n > 0) {
        Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es(cov);
        s.principalSdMm = es.eigenvalues().cwiseMax(0.0).cwiseSqrt();
    }
    if (!s.hasSurgicalRegion && n > 0) { s.roiMin = bmin; s.roiMax = bmax; }

    res.mask = omega;
    if (s.volumeCm3 < c.minVolumeCm3) {
        res.errorMessage = QString("stable region %1 cm3 < minimum %2 cm3")
                               .arg(s.volumeCm3, 0, 'f', 2).arg(c.minVolumeCm3, 0, 'f', 2);
        return res;
    }
    res.success = true;
    Logger::instance().info(QString(
        "[STABLE-ROI] image-based: body=%1 bone>=%2 shell=%3mm margin=%4mm metal>=%5 | "
        "bone %6 -> shell %7 -> reference %8 -> minus site %9 -> minus metal %10 voxels "
        "(%11 cm3), principal SD [%12, %13, %14] mm")
        .arg(c.referenceBody).arg(s.boneThreshold, 0, 'f', 1).arg(c.shellMm, 0, 'f', 1)
        .arg(c.exclusionMarginMm, 0, 'f', 1)
        .arg(c.metalMode == "off" ? QString("off") : QString::number(s.metalThreshold, 'f', 1))
        .arg(s.nBone).arg(s.nBoneShell).arg(s.nReference).arg(s.nAfterExclusion).arg(s.nFinal)
        .arg(s.volumeCm3, 0, 'f', 2).arg(s.principalSdMm[0], 0, 'f', 1)
        .arg(s.principalSdMm[1], 0, 'f', 1).arg(s.principalSdMm[2], 0, 'f', 1));
    return res;
}

StableRegionBuilder::MaskPointer StableRegionBuilder::movingExclusion(
    const CBCTVolume& moving, const Config& c, double* threshold, int* components,
    double* volumeMm3)
{
    if (!moving.isLoaded() || c.metalMode == "off") return nullptr;
    MaskPtr fg = RigidRegistration::computeForegroundMask(moving);
    return metalMask(moving.getITKImage(), fg, c, threshold, components, volumeMm3);
}

StableRegionBuilder::MaskPointer StableRegionBuilder::pairSupport(
    const CBCTVolume& fixed, const CBCTVolume& moving, MaskPointer omega,
    const Eigen::Matrix4d& fixedToMoving, MaskPointer movingExcl, long long* kept)
{
    if (kept) *kept = 0;
    if (!fixed.isLoaded() || !moving.isLoaded() || !omega) return nullptr;
    const ImageType* mov = moving.getITKImage();
    const auto start = mov->GetLargestPossibleRegion().GetIndex();
    const auto size = mov->GetLargestPossibleRegion().GetSize();
    auto out = Mask::New();
    out->SetRegions(omega->GetLargestPossibleRegion());
    out->CopyInformation(omega);
    out->Allocate();
    out->FillBuffer(0);
    long long n = 0;
    itk::ImageRegionConstIteratorWithIndex<Mask> it(omega, omega->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        if (!it.Get()) continue;
        Mask::PointType pf;
        omega->TransformIndexToPhysicalPoint(it.GetIndex(), pf);
        const Eigen::Vector4d pm = fixedToMoving * Eigen::Vector4d(pf[0], pf[1], pf[2], 1.0);
        ImageType::PointType q;
        q[0] = pm[0]; q[1] = pm[1]; q[2] = pm[2];
        itk::ContinuousIndex<double, 3> ci;
        mov->TransformPhysicalPointToContinuousIndex(q, ci);
        bool inside = true;
        for (int d = 0; d < 3 && inside; ++d)
            inside = ci[d] >= start[d] && ci[d] <= start[d] + static_cast<double>(size[d]) - 1.0;
        if (!inside) continue;
        if (movingExcl) {
            Mask::IndexType idx;
            for (int d = 0; d < 3; ++d) idx[d] = static_cast<long>(std::lround(ci[d]));
            if (movingExcl->GetPixel(idx)) continue;
        }
        out->SetPixel(it.GetIndex(), 1);
        ++n;
    }
    if (kept) *kept = n;
    return out;
}

bool StableRegionBuilder::moments(MaskPointer m, long long& n, Eigen::Vector3d& c,
                                  Eigen::Matrix3d& cov, Eigen::Vector3d& bmin, Eigen::Vector3d& bmax)
{
    n = 0;
    Eigen::Vector3d s1 = Eigen::Vector3d::Zero();
    Eigen::Matrix3d s2 = Eigen::Matrix3d::Zero();
    bmin.setConstant(1e30);
    bmax.setConstant(-1e30);
    itk::ImageRegionConstIteratorWithIndex<Mask> it(m, m->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        if (!it.Get()) continue;
        Mask::PointType q;
        m->TransformIndexToPhysicalPoint(it.GetIndex(), q);
        const Eigen::Vector3d p(q[0], q[1], q[2]);
        s1 += p;
        s2 += p * p.transpose();
        bmin = bmin.cwiseMin(p);
        bmax = bmax.cwiseMax(p);
        ++n;
    }
    if (n == 0) { c.setZero(); cov.setZero(); return false; }
    c = s1 / static_cast<double>(n);
    cov = s2 / static_cast<double>(n) - c * c.transpose();
    return true;
}

std::pair<StableRegionBuilder::MaskPointer, StableRegionBuilder::MaskPointer>
StableRegionBuilder::splitHalves(MaskPointer m)
{
    long long n = 0;
    Eigen::Vector3d c, bmin, bmax;
    Eigen::Matrix3d cov;
    auto a = Mask::New(), b = Mask::New();
    for (auto& h : {a, b}) {
        h->SetRegions(m->GetLargestPossibleRegion());
        h->CopyInformation(m);
        h->Allocate();
        h->FillBuffer(0);
    }
    if (!moments(m, n, c, cov, bmin, bmax)) return {a, b};
    Eigen::SelfAdjointEigenSolver<Eigen::Matrix3d> es(cov);
    const Eigen::Vector3d e1 = es.eigenvectors().col(2);      // largest principal axis
    itk::ImageRegionConstIteratorWithIndex<Mask> it(m, m->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        if (!it.Get()) continue;
        Mask::PointType q;
        m->TransformIndexToPhysicalPoint(it.GetIndex(), q);
        const double side = (Eigen::Vector3d(q[0], q[1], q[2]) - c).dot(e1);
        (side < 0 ? a : b)->SetPixel(it.GetIndex(), 1);
    }
    return {a, b};
}

std::vector<Eigen::Vector3d> StableRegionBuilder::roiPoints(const Stats& s)
{
    std::vector<Eigen::Vector3d> pts;
    for (int k = 0; k < 8; ++k)
        pts.emplace_back((k & 1) ? s.roiMax.x() : s.roiMin.x(),
                         (k & 2) ? s.roiMax.y() : s.roiMin.y(),
                         (k & 4) ? s.roiMax.z() : s.roiMin.z());
    pts.push_back(0.5 * (s.roiMin + s.roiMax));
    return pts;
}

bool StableRegionBuilder::writeMask(MaskPointer m, const QString& path)
{
    try {
        auto w = itk::ImageFileWriter<Mask>::New();
        w->SetInput(m);
        w->SetFileName(path.toStdString());
        w->UseCompressionOn();
        w->Update();
        return true;
    } catch (const itk::ExceptionObject&) {
        return false;
    }
}

QJsonObject StableRegionBuilder::toJson(const Config& c)
{
    auto prims = [](const std::vector<Primitive>& v) {
        QJsonArray a;
        for (const auto& p : v)
            a.append(QJsonObject{{"type", p.type}, {"a", v3(p.a)}, {"b", v3(p.b)},
                                 {"radius_mm", p.radiusMm}});
        return a;
    };
    auto labels = [](const QList<int>& l) {
        QJsonArray a;
        for (int x : l) a.append(x);
        return a;
    };
    return QJsonObject{
        {"config", c.path}, {"config_sha256", c.sha256}, {"patient", c.patient},
        {"declared_by", c.declaredBy}, {"declared_on", c.declaredOn}, {"source", c.source},
        {"reference_body", c.referenceBody},
        {"reference_mask", c.referenceMaskFile}, {"reference_mask_sha256", c.referenceMaskSha256},
        {"reference_labels", labels(c.referenceLabels)},
        {"reference_primitives_lps", prims(c.referencePrimitives)},
        {"surgical_mask", c.exclusionMaskFile}, {"surgical_mask_sha256", c.exclusionMaskSha256},
        {"surgical_labels", labels(c.exclusionLabels)},
        {"surgical_primitives_lps", prims(c.exclusionPrimitives)},
        {"exclusion_margin_mm", c.exclusionMarginMm}, {"shell_mm", c.shellMm},
        {"bone_threshold_scale", c.boneThresholdScale}, {"metal_mode", c.metalMode},
        {"metal_value", c.metalValue}, {"metal_margin_mm", c.metalMarginMm},
        {"metal_min_component_mm3", c.metalMinComponentMm3},
        {"min_volume_cm3", c.minVolumeCm3},
        {"min_surgical_on_reference", c.minSurgicalOnReference}};
}

QJsonObject StableRegionBuilder::toJson(const Stats& s)
{
    return QJsonObject{
        {"bone_threshold", s.boneThreshold}, {"metal_threshold", s.metalThreshold},
        {"metal_components", s.metalComponents}, {"metal_volume_mm3", s.metalVolumeMm3},
        {"n_foreground", s.nForeground}, {"n_bone", s.nBone}, {"n_bone_shell", s.nBoneShell},
        {"n_reference", s.nReference}, {"n_after_site_exclusion", s.nAfterExclusion},
        {"n_final", s.nFinal}, {"volume_cm3", s.volumeCm3},
        {"centroid_lps_mm", v3(s.centroid)}, {"principal_sd_mm", v3(s.principalSdMm)},
        {"has_surgical_region", s.hasSurgicalRegion},
        {"surgical_bone_on_reference", s.surgicalBoneOnReference},
        {"roi_min_lps_mm", v3(s.roiMin)}, {"roi_max_lps_mm", v3(s.roiMax)}};
}

} // namespace CBCTAlign
