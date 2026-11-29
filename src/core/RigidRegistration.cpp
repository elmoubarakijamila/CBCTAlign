/**
 * @file RigidRegistration.cpp
 */

#include "RigidRegistration.h"
#include "CBCTVolume.h"
#include "Logger.h"


#include <itkImageRegistrationMethodv4.h>
#include <itkMattesMutualInformationImageToImageMetricv4.h>
#include <itkRegularStepGradientDescentOptimizerv4.h>
#include <itkCenteredTransformInitializer.h>
#include <itkResampleImageFilter.h>
#include <itkLinearInterpolateImageFunction.h>
#include <itkRegistrationParameterScalesFromPhysicalShift.h>


#include <itkImageMaskSpatialObject.h>
#include <itkOtsuThresholdImageFilter.h>
#include <itkBinaryThresholdImageFilter.h>
#include <itkBinaryFillholeImageFilter.h>
#include <itkBinaryErodeImageFilter.h>
#include <itkBinaryBallStructuringElement.h>
#include <itkImageRegionConstIterator.h>


#include <itkTransformFileWriter.h>
#include <cmath>
#include <limits>

namespace CBCTAlign {


using MaskPixelType       = unsigned char;
using MaskImageType       = RegistrationMaskType;
using MaskSpatialObjectType = itk::ImageMaskSpatialObject<3>;

static itk::Point<double, 3> imagePhysicalCenter(ImageType::Pointer image)
{
    const auto region = image->GetLargestPossibleRegion();
    itk::ContinuousIndex<double, 3> centerIndex;
    const auto start = region.GetIndex();
    const auto size = region.GetSize();
    for (unsigned int d = 0; d < 3; ++d) {
        centerIndex[d] = static_cast<double>(start[d])
            + 0.5 * static_cast<double>(size[d] - 1);
    }

    itk::Point<double, 3> center;
    image->TransformContinuousIndexToPhysicalPoint(centerIndex, center);
    return center;
}

static void setEulerFromAffineMatrix(
    RigidRegistration::TransformPointer transform,
    const Eigen::Matrix4d& affine,
    const itk::Point<double, 3>& center)
{
    RigidRegistration::TransformType::MatrixType rotation;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            rotation(r, c) = affine(r, c);

    transform->SetCenter(center);
    transform->SetMatrix(rotation);

    // Euler3DTransform uses y = R(x-c) + c + t.
    // affine stores y = R x + b, therefore t = b - c + R c.
    Eigen::Vector3d cvec(center[0], center[1], center[2]);
    Eigen::Matrix3d R = affine.block<3,3>(0,0);
    Eigen::Vector3d b = affine.block<3,1>(0,3);
    Eigen::Vector3d t = b - cvec + R * cvec;

    RigidRegistration::TransformType::OutputVectorType translation;
    translation[0] = t.x();
    translation[1] = t.y();
    translation[2] = t.z();
    transform->SetTranslation(translation);
}

static MaskImageType::Pointer buildAirExclusionMask(
    ImageType::Pointer fixedImage,
    float hardThreshold,
    int& voxelsInMask,
    int& totalVoxels,
    float& thresholdUsed)
{
    MaskImageType::Pointer mask;

    if (hardThreshold > 0.0f) {

        using BinThreshType = itk::BinaryThresholdImageFilter<ImageType, MaskImageType>;
        auto bin = BinThreshType::New();
        bin->SetInput(fixedImage);
        bin->SetLowerThreshold(hardThreshold);
        bin->SetUpperThreshold(4096.0f);
        bin->SetInsideValue(1);
        bin->SetOutsideValue(0);
        bin->Update();
        mask = bin->GetOutput();
        thresholdUsed = hardThreshold;
    } else {

        using OtsuType = itk::OtsuThresholdImageFilter<ImageType, MaskImageType>;
        auto otsu = OtsuType::New();
        otsu->SetInput(fixedImage);
        otsu->SetInsideValue(0);    
        otsu->SetOutsideValue(1);  
        otsu->Update();
        mask = otsu->GetOutput();
        thresholdUsed = static_cast<float>(otsu->GetThreshold());
    }


    using FillholeType = itk::BinaryFillholeImageFilter<MaskImageType>;
    auto fill = FillholeType::New();
    fill->SetInput(mask);
    fill->SetForegroundValue(1);
    fill->Update();
    mask = fill->GetOutput();


    using StructElementType = itk::BinaryBallStructuringElement<MaskPixelType, 3>;
    StructElementType ball;
    ball.SetRadius(1); 
    ball.CreateStructuringElement();

    using ErodeType = itk::BinaryErodeImageFilter<MaskImageType, MaskImageType, StructElementType>;
    auto erode = ErodeType::New();
    erode->SetInput(mask);
    erode->SetKernel(ball);
    erode->SetErodeValue(1);
    erode->Update();
    mask = erode->GetOutput();


    voxelsInMask = 0;
    totalVoxels  = 0;
    itk::ImageRegionConstIterator<MaskImageType> it(
        mask, mask->GetLargestPossibleRegion());
    for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
        ++totalVoxels;
        if (it.Get() != 0) ++voxelsInMask;
    }

    return mask;
}


RigidRegistration::RigidRegistration(QObject* parent)
    : QObject(parent), m_cancelled(false)
{
}


bool RigidRegistration::validateParameters(QString& errorMsg) const
{
    if (m_params.shrinkFactors.empty()) {
        errorMsg = "shrinkFactors cannot be empty";
        return false;
    }
    if (m_params.shrinkFactors.size() != m_params.smoothingSigmas.size()) {
        errorMsg = QString("shrinkFactors (%1) and smoothingSigmas (%2) "
                           "must have same size")
            .arg(m_params.shrinkFactors.size())
            .arg(m_params.smoothingSigmas.size());
        return false;
    }
    if (m_params.samplingPercentage <= 0.0 || m_params.samplingPercentage > 1.0) {
        errorMsg = QString("samplingPercentage must be in (0, 1], got %1")
            .arg(m_params.samplingPercentage);
        return false;
    }
    if (m_params.numberOfHistogramBins < 10) {
        errorMsg = "numberOfHistogramBins too low (< 10)";
        return false;
    }
    if (m_params.saveTransformTfm && m_params.transformOutputPath.isEmpty()) {
        errorMsg = "saveTransformTfm enabled but transformOutputPath is empty";
        return false;
    }

    if (m_params.initMethod == InitMethod::MultiLandmark ||
        m_params.initMethod == InitMethod::ExplicitTransform) {
        const Eigen::Matrix3d R = m_params.initialTransform.block<3,3>(0,0);
        const Eigen::Vector3d t = m_params.initialTransform.block<3,1>(0,3);
        if (!R.allFinite() || !t.allFinite()) {
            errorMsg = "initialTransform contains non-finite values";
            return false;
        }
        const double orthogonalityError =
            (R.transpose() * R - Eigen::Matrix3d::Identity()).norm();
        const double determinantError = std::abs(R.determinant() - 1.0);
        if (orthogonalityError > 1e-3 || determinantError > 1e-3) {
            errorMsg = QString(
                "initialTransform is not a valid rigid rotation (orthErr=%1, det=%2)")
                .arg(orthogonalityError, 0, 'g', 4)
                .arg(R.determinant(), 0, 'g', 6);
            return false;
        }
    }
    return true;
}


RegistrationResult RigidRegistration::align(
    const CBCTVolume& fixed, const CBCTVolume& moving)
{
    return align(fixed, moving, nullptr);
}

RegistrationResult RigidRegistration::align(
    const CBCTVolume& fixed, const CBCTVolume& moving,
    RegistrationMaskType::Pointer externalFixedMask)
{
    RegistrationResult result;
    result.converged = false;
    m_cancelled = false;

    Logger::instance().info("=== Rigid Registration v4 ===");


    QString paramErr;
    if (!validateParameters(paramErr)) {
        result.errorMessage = paramErr;
        Logger::instance().error(result.errorMessage);
        return result;
    }
    if (!fixed.isLoaded() || !moving.isLoaded()) {
        result.errorMessage = "Volumes not loaded";
        Logger::instance().error(result.errorMessage);
        return result;
    }

    try {
        ImagePointer fixedImage = fixed.getITKImage();
        ImagePointer movingImage = moving.getITKImage();


        auto fs = fixedImage->GetLargestPossibleRegion().GetSize();
        auto fsp = fixedImage->GetSpacing();
        auto ms = movingImage->GetLargestPossibleRegion().GetSize();
        auto msp = movingImage->GetSpacing();
        Logger::instance().info(QString("  Fixed : %1x%2x%3, spacing=%4mm")
            .arg(fs[0]).arg(fs[1]).arg(fs[2]).arg(fsp[0], 0, 'f', 3));
        Logger::instance().info(QString("  Moving: %1x%2x%3, spacing=%4mm")
            .arg(ms[0]).arg(ms[1]).arg(ms[2]).arg(msp[0], 0, 'f', 3));


        auto transform = TransformType::New();

        using InitializerType = itk::CenteredTransformInitializer<
            TransformType, ImageType, ImageType>;
        auto initializer = InitializerType::New();
        initializer->SetTransform(transform);
        initializer->SetFixedImage(fixedImage);
        initializer->SetMovingImage(movingImage);


        if (m_params.initMethod == InitMethod::MultiLandmark ||
            m_params.initMethod == InitMethod::ExplicitTransform) {
            const auto center = imagePhysicalCenter(fixedImage);
            setEulerFromAffineMatrix(transform, m_params.initialTransform, center);
            Logger::instance().info(
                m_params.initMethod == InitMethod::ExplicitTransform
                    ? "Init: EXPLICIT rigid transform (selected seed)"
                    : "Init: MULTI-LANDMARK rigid transform (rotation + translation)");
        } else if (m_params.initMethod == InitMethod::Landmark) {
            // Legacy mode retained only to reproduce previous experiments.
            initializer->GeometryOn();
            initializer->InitializeTransform();

            TransformType::OutputVectorType lmTrans;
            lmTrans[0] = m_params.initialTranslation.x();
            lmTrans[1] = m_params.initialTranslation.y();
            lmTrans[2] = m_params.initialTranslation.z();
            transform->SetTranslation(lmTrans);
            Logger::instance().info("Init: LEGACY LANDMARK (ANS translation only)");
        } else {
            if (m_params.initMethod == InitMethod::Moments) {
                initializer->MomentsOn();
                Logger::instance().info("Init: MOMENTS "
                    "(intensity-weighted center of mass)");
            } else {
                initializer->GeometryOn();
                Logger::instance().info("Init: GEOMETRY (geometric center)");
            }
            initializer->InitializeTransform();
        }

        auto c = transform->GetCenter();
        auto t0 = transform->GetTranslation();
        Logger::instance().info(QString("  Center: [%1, %2, %3]")
            .arg(c[0], 0, 'f', 2).arg(c[1], 0, 'f', 2).arg(c[2], 0, 'f', 2));
        Logger::instance().info(QString("  Initial translation: [%1, %2, %3] mm")
            .arg(t0[0], 0, 'f', 3).arg(t0[1], 0, 'f', 3).arg(t0[2], 0, 'f', 3));


        using MetricType = itk::MattesMutualInformationImageToImageMetricv4<
            ImageType, ImageType>;
        auto metric = MetricType::New();
        metric->SetNumberOfHistogramBins(m_params.numberOfHistogramBins);


        MaskSpatialObjectType::Pointer maskSO;  // keep alive in scope
        if (externalFixedMask) {
            maskSO = MaskSpatialObjectType::New();
            maskSO->SetImage(externalFixedMask);
            maskSO->Update();
            metric->SetFixedImageMask(maskSO);

            int vIn = 0, vTot = 0;
            itk::ImageRegionConstIterator<MaskImageType> it(
                externalFixedMask, externalFixedMask->GetLargestPossibleRegion());
            for (it.GoToBegin(); !it.IsAtEnd(); ++it) {
                ++vTot;
                if (it.Get() != 0) ++vIn;
            }
            const double pct = (vTot > 0) ? (100.0 * vIn / vTot) : 0.0;
            Logger::instance().info(QString(
                "  Fixed mask: EXTERNAL STABLE ROI, %1/%2 voxels (%3%)")
                .arg(vIn).arg(vTot).arg(pct, 0, 'f', 3));
            emit maskComputed(vIn, vTot, -1.0f);
        } else if (m_params.useFixedImageMask) {
            Logger::instance().info("Building air exclusion mask on fixed image...");

            int vIn = 0, vTot = 0;
            float thrUsed = 0.0f;
            auto maskImg = buildAirExclusionMask(
                fixedImage, m_params.maskAirThreshold, vIn, vTot, thrUsed);

            maskSO = MaskSpatialObjectType::New();
            maskSO->SetImage(maskImg);
            maskSO->Update();
            metric->SetFixedImageMask(maskSO);

            double pct = (vTot > 0) ? (100.0 * vIn / vTot) : 0.0;
            Logger::instance().info(QString(
                "  Mask: %1/%2 voxels (%3%), threshold=%4")
                .arg(vIn).arg(vTot).arg(pct, 0, 'f', 1).arg(thrUsed, 0, 'f', 1));
            emit maskComputed(vIn, vTot, thrUsed);
        } else {
            Logger::instance().info("Fixed image mask: DISABLED");
        }


        using OptimizerType = itk::RegularStepGradientDescentOptimizerv4<double>;
        auto optimizer = OptimizerType::New();
        optimizer->SetLearningRate(m_params.maxStepLength);
        optimizer->SetMinimumStepLength(m_params.minStepLength);
        optimizer->SetRelaxationFactor(m_params.relaxationFactor);
        optimizer->SetNumberOfIterations(m_params.maxIterations);
        optimizer->SetGradientMagnitudeTolerance(m_params.convergenceThreshold);
        optimizer->SetDoEstimateLearningRateOnce(false);
        optimizer->SetDoEstimateLearningRateAtEachIteration(true);

        using ScalesEstimatorType =
            itk::RegistrationParameterScalesFromPhysicalShift<MetricType>;
        auto scalesEstimator = ScalesEstimatorType::New();
        scalesEstimator->SetMetric(metric);
        scalesEstimator->SetTransformForward(true);
        optimizer->SetScalesEstimator(scalesEstimator);


        using RegistrationType = itk::ImageRegistrationMethodv4<
            ImageType, ImageType, TransformType>;
        auto registration = RegistrationType::New();

        registration->SetFixedImage(fixedImage);
        registration->SetMovingImage(movingImage);
        registration->SetMetric(metric);
        registration->SetOptimizer(optimizer);
        registration->SetInitialTransform(transform);

        const unsigned int numberOfLevels = m_params.shrinkFactors.size();

        RegistrationType::ShrinkFactorsArrayType shrinkFactorsPerLevel;
        shrinkFactorsPerLevel.SetSize(numberOfLevels);
        for (unsigned int i = 0; i < numberOfLevels; ++i)
            shrinkFactorsPerLevel[i] = m_params.shrinkFactors[i];

        RegistrationType::SmoothingSigmasArrayType smoothingSigmasPerLevel;
        smoothingSigmasPerLevel.SetSize(numberOfLevels);
        for (unsigned int i = 0; i < numberOfLevels; ++i)
            smoothingSigmasPerLevel[i] = m_params.smoothingSigmas[i];

        registration->SetNumberOfLevels(numberOfLevels);
        registration->SetShrinkFactorsPerLevel(shrinkFactorsPerLevel);
        registration->SetSmoothingSigmasPerLevel(smoothingSigmasPerLevel);
        registration->SetSmoothingSigmasAreSpecifiedInPhysicalUnits(true);

        registration->SetMetricSamplingStrategy(RegistrationType::RANDOM);
        registration->SetMetricSamplingPercentage(m_params.samplingPercentage);


        registration->MetricSamplingReinitializeSeed(20260830);
        auto observer = RegistrationObserver::New();
        observer->SetRegistration(this);
        observer->SetOptimizer(optimizer);
        optimizer->AddObserver(itk::IterationEvent(), observer);


        registration->AddObserver(
            itk::MultiResolutionIterationEvent(), observer);


        Logger::instance().info(QString(
            "Params: bins=%1, sampling=%2%%, maxIter=%3, step=[%4,%5]")
            .arg(m_params.numberOfHistogramBins)
            .arg(m_params.samplingPercentage * 100, 0, 'f', 0)
            .arg(m_params.maxIterations)
            .arg(m_params.minStepLength, 0, 'f', 4)
            .arg(m_params.maxStepLength, 0, 'f', 1));

        QString levels;
        for (unsigned int i = 0; i < numberOfLevels; ++i) {
            levels += QString("(shrink=%1,sigma=%2)")
                .arg(m_params.shrinkFactors[i])
                .arg(m_params.smoothingSigmas[i], 0, 'f', 1);
            if (i+1 < numberOfLevels) levels += " → ";
        }
        Logger::instance().info(QString("Multi-resolution: %1").arg(levels));


        double initialMI = 0.0;
        if (m_params.computeInitialMetric) try {
            metric->SetFixedImage(fixedImage);
            metric->SetMovingImage(movingImage);
            metric->SetTransform(transform);
            metric->Initialize();
            initialMI = metric->GetValue();
            Logger::instance().info(QString("Initial MI = %1")
                .arg(initialMI, 0, 'f', 6));
        } catch (...) {
            Logger::instance().info("Initial MI evaluation skipped");
        }

        // ----------------------------------------------------------------
        // Run
        // ----------------------------------------------------------------
        Logger::instance().info("Running optimization...");
        registration->Update();

        // ----------------------------------------------------------------
        // Collect results
        // ----------------------------------------------------------------
        auto finalTransform = registration->GetModifiableTransform();

        result.transform = transformToMatrix(finalTransform);
        result.translation = Eigen::Vector3d(
            finalTransform->GetTranslation()[0],
            finalTransform->GetTranslation()[1],
            finalTransform->GetTranslation()[2]);
        result.rotationAngles = Eigen::Vector3d(
            finalTransform->GetAngleX(),
            finalTransform->GetAngleY(),
            finalTransform->GetAngleZ());
        result.finalMetric = optimizer->GetValue();
        result.iterations = optimizer->GetCurrentIteration();
        result.initialMetric = initialMI;
        result.metricImprovement = initialMI - result.finalMetric;
        result.numberOfLevelsCompleted = numberOfLevels;
        result.stopCondition = QString::fromStdString(
            optimizer->GetStopConditionDescription());

        // Update() completing without exception is necessary, but not sufficient.
        // Reaching the hard iteration limit is kept as non-converged so the caller
        // cannot silently accept an unfinished optimization.
        const QString stopLower = result.stopCondition.toLower();
        const bool hitIterationLimit =
            stopLower.contains("maximum number of iterations") ||
            stopLower.contains("maximum number of iteration");
        result.converged = std::isfinite(result.finalMetric)
            && !hitIterationLimit;

        // ----------------------------------------------------------------

        if (m_params.saveTransformTfm &&
            !m_params.transformOutputPath.isEmpty())
        {
            try {
                using TransformWriterType = itk::TransformFileWriterTemplate<double>;
                auto writer = TransformWriterType::New();
                writer->SetInput(finalTransform);
                writer->SetFileName(m_params.transformOutputPath.toStdString());
                writer->Update();
                Logger::instance().info(QString("Transform saved: %1")
                    .arg(m_params.transformOutputPath));
            } catch (const itk::ExceptionObject& ex) {
                Logger::instance().error(QString(
                    "Failed to save .tfm: %1").arg(ex.what()));
            }
        }


        Logger::instance().info("=== Registration DONE ===");
        Logger::instance().info(QString("  MI initial = %1")
            .arg(result.initialMetric, 0, 'f', 6));
        Logger::instance().info(QString("  MI final   = %1")
            .arg(result.finalMetric, 0, 'f', 6));
        Logger::instance().info(QString("  Improvement = %1")
            .arg(result.metricImprovement, 0, 'f', 6));
        Logger::instance().info(QString("  Iterations  = %1")
            .arg(result.iterations));
        Logger::instance().info(QString("  Stop condition = %1")
            .arg(result.stopCondition));
        Logger::instance().info(QString("  Translation = [%1, %2, %3] mm")
            .arg(result.translation.x(), 0, 'f', 3)
            .arg(result.translation.y(), 0, 'f', 3)
            .arg(result.translation.z(), 0, 'f', 3));
        Logger::instance().info(QString("  Rotation    = [%1, %2, %3] deg")
            .arg(result.rotationAngles.x() * 180.0 / M_PI, 0, 'f', 3)
            .arg(result.rotationAngles.y() * 180.0 / M_PI, 0, 'f', 3)
            .arg(result.rotationAngles.z() * 180.0 / M_PI, 0, 'f', 3));

        emit registrationFinished(true);

    } catch (const itk::ExceptionObject& ex) {
        result.errorMessage = QString::fromStdString(ex.what());
        Logger::instance().error(QString("Registration error: %1")
            .arg(result.errorMessage));
        emit registrationFinished(false);
    }

    return result;
}


std::shared_ptr<CBCTVolume> RigidRegistration::applyTransform(
    const CBCTVolume& vol, const Eigen::Matrix4d& transform)
{
    return applyTransform(vol, matrixToTransform(transform));
}

std::shared_ptr<CBCTVolume> RigidRegistration::applyTransform(
    const CBCTVolume& vol, TransformPointer transform)
{
    if (!vol.isLoaded()) return nullptr;
    Logger::instance().info("Apply transform (moving grid)...");

    using ResampleFilterType = itk::ResampleImageFilter<ImageType, ImageType>;
    auto resampler = ResampleFilterType::New();

    using InterpolatorType = itk::LinearInterpolateImageFunction<ImageType, double>;
    auto interpolator = InterpolatorType::New();

    ImagePointer inputImage = vol.getITKImage();
    resampler->SetInput(inputImage);
    resampler->SetInterpolator(interpolator);
    resampler->SetTransform(transform);
    resampler->SetReferenceImage(inputImage);
    resampler->UseReferenceImageOn();
    resampler->SetDefaultPixelValue(-1000);
    resampler->Update();

    auto result = std::make_shared<CBCTVolume>();
    result->setITKImage(resampler->GetOutput());
    result->setName(vol.getName() + "_aligned");
    Logger::instance().info("Transform applied (moving grid)");
    return result;
}


std::shared_ptr<CBCTVolume> RigidRegistration::applyTransform(
    const CBCTVolume& moving,
    const CBCTVolume& referenceVolume,
    const Eigen::Matrix4d& transform)
{
    return applyTransform(moving, referenceVolume, matrixToTransform(transform));
}

std::shared_ptr<CBCTVolume> RigidRegistration::applyTransform(
    const CBCTVolume& moving,
    const CBCTVolume& referenceVolume,
    TransformPointer transform)
{
    if (!moving.isLoaded() || !referenceVolume.isLoaded()) return nullptr;

    Logger::instance().info("Apply transform (REFERENCE grid = fixed)...");

    using ResampleFilterType = itk::ResampleImageFilter<ImageType, ImageType>;
    auto resampler = ResampleFilterType::New();

    using InterpolatorType = itk::LinearInterpolateImageFunction<ImageType, double>;
    auto interpolator = InterpolatorType::New();

    ImagePointer movingImage = moving.getITKImage();
    ImagePointer refImage = referenceVolume.getITKImage();

    resampler->SetInput(movingImage);
    resampler->SetInterpolator(interpolator);
    resampler->SetTransform(transform);
    resampler->SetReferenceImage(refImage);
    resampler->UseReferenceImageOn();
    resampler->SetDefaultPixelValue(-1000);
    resampler->Update();

    auto result = std::make_shared<CBCTVolume>();
    result->setITKImage(resampler->GetOutput());
    result->setName(moving.getName() + "_aligned");

    auto outSize = resampler->GetOutput()->GetLargestPossibleRegion().GetSize();
    auto outOrigin = resampler->GetOutput()->GetOrigin();
    Logger::instance().info(QString("  Output: %1x%2x%3, origin=[%4,%5,%6]")
        .arg(outSize[0]).arg(outSize[1]).arg(outSize[2])
        .arg(outOrigin[0], 0, 'f', 2)
        .arg(outOrigin[1], 0, 'f', 2)
        .arg(outOrigin[2], 0, 'f', 2));
    return result;
}


Eigen::Matrix4d RigidRegistration::transformToMatrix(
    TransformPointer transform) const
{
    Eigen::Matrix4d matrix = Eigen::Matrix4d::Identity();
    auto itkMatrix = transform->GetMatrix();
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            matrix(i, j) = itkMatrix(i, j);
    auto offset = transform->GetOffset();
    matrix(0, 3) = offset[0];
    matrix(1, 3) = offset[1];
    matrix(2, 3) = offset[2];
    return matrix;
}

RigidRegistration::TransformPointer RigidRegistration::matrixToTransform(
    const Eigen::Matrix4d& matrix) const
{
    auto transform = TransformType::New();
    TransformType::MatrixType rotation;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            rotation(i, j) = matrix(i, j);
    TransformType::OutputVectorType translation;
    translation[0] = matrix(0, 3);
    translation[1] = matrix(1, 3);
    translation[2] = matrix(2, 3);
    transform->SetMatrix(rotation);
    transform->SetTranslation(translation);
    return transform;
}


void RigidRegistration::RegistrationObserver::Execute(
    itk::Object* caller, const itk::EventObject& event)
{
    Execute(static_cast<const itk::Object*>(caller), event);
}

void RigidRegistration::RegistrationObserver::Execute(
    const itk::Object* caller, const itk::EventObject& event)
{

    if (itk::MultiResolutionIterationEvent().CheckEvent(&event)) {
        ++m_level;
        m_iteration = 0;  // reset iter counter per level
        Logger::instance().info(QString(
            "  --- Multi-resolution level %1 started ---").arg(m_level));
        if (m_registration) {
            emit m_registration->levelChanged(m_level);
        }
        return;
    }


    if (!itk::IterationEvent().CheckEvent(&event)) return;
    if (!m_optimizer) return;

    auto optimizer = dynamic_cast<
        const itk::RegularStepGradientDescentOptimizerv4<double>*>(m_optimizer);
    if (!optimizer) return;

    ++m_iteration;
    double metric = optimizer->GetValue();
    double stepLength = optimizer->GetCurrentStepLength();

    if (m_registration) {
        emit m_registration->progressUpdated(m_iteration, metric, m_level);
    }

    if (m_iteration % 10 == 0) {
        Logger::instance().info(QString(
            "  [L%1] Iter %2: MI = %3, step = %4")
            .arg(m_level).arg(m_iteration)
            .arg(metric, 0, 'f', 6).arg(stepLength, 0, 'f', 6));
    }
}

RegistrationMaskType::Pointer RigidRegistration::computeForegroundMask(
    const CBCTVolume& volume, float hardThreshold)
{
    if (!volume.isLoaded()) return nullptr;
    int vIn = 0, vTot = 0;
    float thr = 0.0f;
    return buildAirExclusionMask(volume.getITKImage(), hardThreshold, vIn, vTot, thr);
}

RigidRegistration::MetricEvaluation RigidRegistration::evaluateMetric(
    const CBCTVolume& fixed, const CBCTVolume& moving,
    RegistrationMaskType::Pointer fixedMask,
    const Eigen::Matrix4d& fixedToMoving,
    int strideVoxels, int histogramBins)
{
    MetricEvaluation ev;
    if (!fixed.isLoaded() || !moving.isLoaded()) {
        ev.errorMessage = "Volumes not loaded";
        return ev;
    }
    try {
        ImagePointer fixedImage = fixed.getITKImage();
        ImagePointer movingImage = moving.getITKImage();
        const auto region = fixedImage->GetLargestPossibleRegion();
        if (fixedMask && fixedMask->GetLargestPossibleRegion() != region) {
            ev.errorMessage = "fixedMask does not share the fixed image grid";
            return ev;
        }

        using MetricType = itk::MattesMutualInformationImageToImageMetricv4<
            ImageType, ImageType>;
        auto metric = MetricType::New();
        metric->SetNumberOfHistogramBins(histogramBins);
        metric->SetFixedImage(fixedImage);
        metric->SetMovingImage(movingImage);

        auto transform = TransformType::New();
        setEulerFromAffineMatrix(transform, fixedToMoving, imagePhysicalCenter(fixedImage));
        metric->SetMovingTransform(transform);

        using PointSetType = MetricType::FixedSampledPointSetType;
        auto points = PointSetType::New();
        points->Initialize();
        const auto start = region.GetIndex();
        const auto size = region.GetSize();
        const long s = std::max(1, strideVoxels);
        itk::SizeValueType id = 0;
        for (long z = 0; z < static_cast<long>(size[2]); z += s)
            for (long y = 0; y < static_cast<long>(size[1]); y += s)
                for (long x = 0; x < static_cast<long>(size[0]); x += s) {
                    ImageType::IndexType idx;
                    idx[0] = start[0] + x; idx[1] = start[1] + y; idx[2] = start[2] + z;
                    if (fixedMask && fixedMask->GetPixel(idx) == 0) continue;
                    ImageType::PointType p;
                    fixedImage->TransformIndexToPhysicalPoint(idx, p);
                    points->SetPoint(id++, p);
                }
        ev.totalPoints = static_cast<int>(id);
        if (id == 0) {
            ev.errorMessage = "empty evaluation point set";
            return ev;
        }
        metric->SetFixedSampledPointSet(points);
        metric->SetUseSampledPointSet(true);
        metric->Initialize();
        ev.value = metric->GetValue();
        ev.validPoints = static_cast<int>(metric->GetNumberOfValidPoints());
        ev.ok = std::isfinite(ev.value) && ev.validPoints > 0
                && ev.value < 0.5 * std::numeric_limits<double>::max();
    } catch (const itk::ExceptionObject& ex) {
        ev.errorMessage = QString::fromStdString(ex.what());
    }
    return ev;
}

} // namespace CBCTAlign
