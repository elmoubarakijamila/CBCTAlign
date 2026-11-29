# Standalone tests for CBCTALIGN_INIT=auto (no GUI, no VTK).
#   cmake -S tests/autoinit -B build-autoinit -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-autoinit -j$(nproc) && ./build-autoinit/test_autoinit   (--quick: skip slow sweeps)
cmake_minimum_required(VERSION 3.16)
project(CBCTAlignAutoInitTests C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
get_filename_component(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../.. ABSOLUTE)

find_package(Qt6 COMPONENTS Core QUIET)
if(Qt6_FOUND)
  set(QT_CORE Qt6::Core)
else()
  find_package(Qt5 COMPONENTS Core REQUIRED)
  set(QT_CORE Qt5::Core)
endif()
find_package(ITK REQUIRED COMPONENTS ITKCommon ITKIOImageBase ITKIONIFTI ITKIOMeta ITKIOGDCM
  ITKIOTransformBase ITKTransformIO ITKRegistrationMethodsv4 ITKMetricsv4 ITKOptimizersv4
  ITKImageGrid ITKThresholding ITKBinaryMathematicalMorphology ITKMathematicalMorphology
  ITKLabelMap ITKImageStatistics ITKSmoothing ITKImageIntensity ITKSpatialObjects
  ITKImageFilterBase ITKTransform ITKDistanceMap ITKConnectedComponents)
include(${ITK_USE_FILE})
find_package(Eigen3 REQUIRED)

add_executable(test_autoinit
  test_autoinit.cpp
  ${ROOT}/src/core/CBCTVolume.cpp
  ${ROOT}/src/core/CBCTVolume.h
  ${ROOT}/src/core/RigidRegistration.cpp
  ${ROOT}/src/core/RigidRegistration.h
  ${ROOT}/src/core/LandmarkRigidInitializer.cpp
  ${ROOT}/src/core/LandmarkQualityEvaluator.cpp
  ${ROOT}/src/core/RegistrationInitializerSelector.cpp
  ${ROOT}/src/core/StableRegionBuilder.cpp
  ${ROOT}/src/core/RegistrationQC.cpp)
target_include_directories(test_autoinit PRIVATE ${ROOT}/src ${ROOT}/src/core ${ROOT}/src/utils)
target_link_libraries(test_autoinit PRIVATE ${QT_CORE} ${ITK_LIBRARIES} Eigen3::Eigen)
