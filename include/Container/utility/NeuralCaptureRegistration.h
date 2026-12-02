#pragma once

#include "Container/utility/SiteReferenceFrame.h"

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace container::util {

struct NeuralCaptureTransform {
  // The origin and input points use the same canonical source XYZ units.
  // Subtract the origin in double precision before applying the similarity.
  SitePoint sourceOrigin{};
  SiteMatrix projectFromRebasedSource{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  bool operator==(const NeuralCaptureTransform&) const = default;
};

struct NeuralCaptureControl {
  SitePoint source{};
  SitePoint projectMetres{};
  bool checkOnly{};
  bool operator==(const NeuralCaptureControl&) const = default;
};

enum class NeuralCaptureHeightStatus { Compatible, Unknown, Mismatch };

struct NeuralCaptureControlResidual {
  double deltaXMetres{};
  double deltaZMetres{};
  double horizontalMetres{};
  std::optional<double> verticalMetres{};
};

struct NeuralCaptureResidualTotals {
  std::size_t count{};
  std::optional<double> horizontalRmsMetres{}, horizontalMaximumMetres{};
  std::optional<double> verticalRmsMetres{}, verticalMaximumMetres{};
};

struct NeuralCaptureFit {
  NeuralCaptureTransform transform;
  double scaleMetresPerUnit{};
  std::vector<NeuralCaptureControlResidual> residuals{};
  NeuralCaptureResidualTotals fit{}, check{};
  bool weakGeometry{};
  std::string geometryDiagnostic{};
  std::string verticalDiagnostic{};
};

// Throws for a nonfinite, projective, nonuniform, sheared or reflected pose.
void ValidateNeuralCaptureTransform(const NeuralCaptureTransform& transform);
[[nodiscard]] SitePoint NeuralCaptureProjectPoint(const NeuralCaptureTransform& transform, SitePoint source);

// Check-only pairs remain outside the solution and the geometry analysis.
[[nodiscard]] NeuralCaptureFit FitNeuralCaptureControls(std::span<const NeuralCaptureControl> controls,
    SitePoint sourceOrigin, NeuralCaptureHeightStatus heightStatus);
[[nodiscard]] NeuralCaptureFit EvaluateNeuralCaptureControls(std::span<const NeuralCaptureControl> controls,
    const NeuralCaptureTransform& transform, NeuralCaptureHeightStatus heightStatus);

} // namespace container::util
