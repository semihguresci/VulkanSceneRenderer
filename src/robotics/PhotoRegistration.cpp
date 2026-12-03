#include "Container/robotics/PhotoRegistration.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/mat2x2.hpp>
#include <glm/mat3x3.hpp>
#include <glm/matrix.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace container::robotics {
namespace {

constexpr double kProjectCoordinateLimit = 1e12;
constexpr double kMinimumDepth = 1e-10;
constexpr auto kSampleSize = kPhotoRegistrationMinFitPoints;

[[noreturn]] void fail(std::string_view message) {
  throw std::invalid_argument("Photo registration: " + std::string(message));
}

template<glm::length_t Count>
bool finite(const glm::vec<Count, double>& vector) {
  for (glm::length_t i = 0; i < Count; ++i)
    if (!std::isfinite(vector[i])) return false;
  return true;
}

double squaredNorm(glm::dvec2 value) { return glm::dot(value, value); }
double squaredNorm(glm::dvec3 value) { return glm::dot(value, value); }

double median(std::vector<double>& values) {
  std::ranges::sort(values);
  return std::midpoint(values[(values.size() - 1) / 2], values[values.size() / 2]);
}

struct DistortionSample {
  glm::dvec2 point;
  glm::dmat2 jacobian;
};

DistortionSample distort(const SensorCameraSettings& settings, glm::dvec2 point) {
  if (!settings.distortion) return {point, glm::dmat2(1.0)};
  const auto [k1, k2, p1, p2, k3] = *settings.distortion;
  const double x = point.x, y = point.y;
  const double r2 = squaredNorm(point);
  const double radial = 1.0 + r2 * (k1 + r2 * (k2 + r2 * k3));
  const double derivative = 2.0 * (k1 + r2 * (2.0 * k2 + 3.0 * r2 * k3));
  const glm::dvec2 tangential{2.0 * p1 * x * y + p2 * (r2 + 2.0 * x * x),
                             p1 * (r2 + 2.0 * y * y) + 2.0 * p2 * x * y};
  const double cross = derivative * x * y + 2.0 * (p1 * x + p2 * y);
  return {point * radial + tangential,
          glm::dmat2(radial + derivative * x * x + 2.0 * p1 * y + 6.0 * p2 * x, cross,
                     cross, radial + derivative * y * y + 6.0 * p1 * y + 2.0 * p2 * x)};
}

bool validDistortion(const DistortionSample& sample) {
  const double determinant = glm::determinant(sample.jacobian);
  return finite(sample.point) && std::isfinite(determinant) && determinant > 1e-12 &&
      sample.jacobian[0][0] > 0.0 && sample.jacobian[1][1] > 0.0;
}

glm::dvec2 toNormalized(const SensorCameraSettings& settings, glm::dvec2 pixel) {
  return (pixel - glm::dvec2(settings.cx, settings.cy)) / glm::dvec2(settings.fx, settings.fy);
}

glm::dvec2 toPixel(const SensorCameraSettings& settings, glm::dvec2 normalized) {
  return normalized * glm::dvec2(settings.fx, settings.fy) + glm::dvec2(settings.cx, settings.cy);
}

std::optional<glm::dvec2> invertLens(const SensorCameraSettings& settings, glm::dvec2 target) {
  if (!finite(target)) return std::nullopt;
  if (!settings.distortion) return target;
  glm::dvec2 estimate = target;
  for (int iteration = 0; iteration < 30; ++iteration) {
    const auto sample = distort(settings, estimate);
    if (!validDistortion(sample)) return std::nullopt;
    const glm::dvec2 error = sample.point - target;
    if (squaredNorm(error) <= 1e-24) return estimate;
    const glm::dvec2 delta = glm::inverse(sample.jacobian) * error;
    bool improved = false;
    for (double fraction = 1.0; fraction >= 1.0 / 128.0; fraction *= 0.5) {
      const glm::dvec2 candidate = estimate - fraction * delta;
      const auto next = distort(settings, candidate);
      if (validDistortion(next) && squaredNorm(next.point - target) < squaredNorm(error)) {
        estimate = candidate;
        improved = true;
        break;
      }
    }
    if (!improved) break;
  }
  const auto sample = distort(settings, estimate);
  if (validDistortion(sample) && squaredNorm(sample.point - target) <= 1e-20) return estimate;
  return std::nullopt;
}

template<size_t Size> using Vector = std::array<double, Size>;
template<size_t Size> using Matrix = std::array<Vector<Size>, Size>;

// Small, fixed-size symmetric eigensystems for the covariance and DLT normal
// matrix. A cyclic Jacobi sweep retains the eigenvectors, including the null
// direction required by homogeneous DLT.
template<size_t Size>
std::pair<Vector<Size>, Matrix<Size>> symmetricEigen(Matrix<Size> matrix) {
  Matrix<Size> vectors{};
  double magnitude = 0.0;
  for (size_t i = 0; i < Size; ++i) {
    vectors[i][i] = 1.0;
    for (const double value : matrix[i]) magnitude = (std::max)(magnitude, std::abs(value));
  }
  const double roundoff = magnitude * std::numeric_limits<double>::epsilon() * 8.0;
  for (int sweep = 0; sweep < 48; ++sweep) {
    bool changed = false;
    for (size_t p = 0; p < Size; ++p) {
      for (size_t q = p + 1; q < Size; ++q) {
        const double off = matrix[p][q];
        if (std::abs(off) <= roundoff) continue;
        changed = true;
        const double tau = (matrix[q][q] - matrix[p][p]) / (2.0 * off);
        const double tangent = std::copysign(1.0 / (std::abs(tau) + std::hypot(1.0, tau)), tau);
        const double cosine = 1.0 / std::hypot(1.0, tangent);
        const double sine = tangent * cosine;
        matrix[p][p] -= tangent * off;
        matrix[q][q] += tangent * off;
        matrix[p][q] = matrix[q][p] = 0.0;
        for (size_t k = 0; k < Size; ++k) {
          if (k != p && k != q) {
            const double kp = matrix[p][k], kq = matrix[q][k];
            matrix[p][k] = matrix[k][p] = cosine * kp - sine * kq;
            matrix[q][k] = matrix[k][q] = sine * kp + cosine * kq;
          }
          const double vp = vectors[k][p], vq = vectors[k][q];
          vectors[k][p] = cosine * vp - sine * vq;
          vectors[k][q] = sine * vp + cosine * vq;
        }
      }
    }
    if (!changed) break;
  }
  Vector<Size> values{};
  for (size_t i = 0; i < Size; ++i) values[i] = matrix[i][i];
  return {values, vectors};
}

template<size_t Size>
void addRow(Matrix<Size>& matrix, const Vector<Size>& row) {
  for (size_t p = 0; p < Size; ++p) {
    matrix[p][p] += row[p] * row[p];
    for (size_t q = p + 1; q < Size; ++q) {
      matrix[p][q] += row[p] * row[q];
      matrix[q][p] = matrix[p][q];
    }
  }
}

template<size_t Size>
std::optional<Vector<Size>> solveLinear(Matrix<Size> matrix, Vector<Size> rhs) {
  for (size_t column = 0; column < Size; ++column) {
    size_t pivot = column;
    for (size_t row = column + 1; row < Size; ++row)
      if (std::abs(matrix[row][column]) > std::abs(matrix[pivot][column])) pivot = row;
    if (std::abs(matrix[pivot][column]) <= 1e-15) return std::nullopt;
    std::swap(matrix[column], matrix[pivot]);
    std::swap(rhs[column], rhs[pivot]);
    for (size_t row = column + 1; row < Size; ++row) {
      const double scale = matrix[row][column] / matrix[column][column];
      for (size_t j = column + 1; j < Size; ++j) matrix[row][j] -= scale * matrix[column][j];
      rhs[row] -= scale * rhs[column];
    }
  }
  Vector<Size> answer{};
  for (size_t offset = 0; offset < Size; ++offset) {
    const size_t row = Size - 1 - offset;
    double divisor = rhs[row];
    for (size_t j = row + 1; j < Size; ++j) divisor -= matrix[row][j] * answer[j];
    answer[row] = divisor / matrix[row][row];
    if (!std::isfinite(answer[row])) return std::nullopt;
  }
  return answer;
}

struct Observation {
  glm::dvec3 world;
  glm::dvec2 pixel;
  glm::dvec2 ideal;
};

struct CameraPose {
  glm::dmat3 rotation{1.0};
  glm::dvec3 translation{};
};

struct Projection {
  glm::dvec2 pixel;
  glm::dvec3 gradientX, gradientY;
};

std::optional<Projection> project(const SensorCameraSettings& settings, glm::dvec3 camera) {
  if (!finite(camera) || camera.z <= kMinimumDepth) return std::nullopt;
  const glm::dvec2 normalized = glm::dvec2(camera) / camera.z;
  const auto lens = distort(settings, normalized);
  if (!validDistortion(lens)) return std::nullopt;
  const glm::dvec2 pixel = toPixel(settings, lens.point);
  if (!std::isfinite(squaredNorm(pixel))) return std::nullopt;
  const glm::dvec2 dx{lens.jacobian[0][0], lens.jacobian[1][0]};
  const glm::dvec2 dy{lens.jacobian[0][1], lens.jacobian[1][1]};
  return Projection{pixel,
                    glm::dvec3(dx, -glm::dot(dx, normalized)) * (settings.fx / camera.z),
                    glm::dvec3(dy, -glm::dot(dy, normalized)) * (settings.fy / camera.z)};
}

bool wellDistributed(const SensorCameraSettings& settings, std::span<const Observation> points) {
  auto low = points.front().pixel, high = low;
  glm::dvec3 mean(0.0);
  for (const auto& point : points) {
    low = glm::min(low, point.pixel);
    high = glm::max(high, point.pixel);
    mean += point.world / static_cast<double>(points.size());
  }
  const auto span = high - low;
  if (span.x < (std::max)(2.0, settings.width / 200.0) ||
      span.y < (std::max)(2.0, settings.height / 200.0)) return false;
  Matrix<3> covariance{};
  for (const auto& point : points) {
    const auto centred = point.world - mean;
    addRow<3>(covariance, {centred.x, centred.y, centred.z});
  }
  const auto [values, vectors] = symmetricEigen(covariance);
  const auto [minimum, maximum] = std::ranges::minmax(values);
  return maximum > 1e-12 && minimum > maximum * 1e-6;
}

std::optional<CameraPose> initializePose(std::span<const Observation> points) {
  // The world landmarks are already centred and scaled. Hartley-style 2D
  // centring and scaling keep DLT conditioned even for narrow fields of view.
  glm::dvec2 centre(0.0);
  for (const auto& point : points) centre += point.ideal / static_cast<double>(points.size());
  double radiusSquared = 0.0;
  for (const auto& point : points) radiusSquared += squaredNorm(point.ideal - centre);
  if (!std::isfinite(radiusSquared) || radiusSquared <= 1e-20) return std::nullopt;
  const double scale = std::sqrt(2.0 * static_cast<double>(points.size()) / radiusSquared);
  Matrix<12> normal{};
  for (const auto& point : points) {
    const auto world = point.world;
    const double x = world.x, y = world.y, z = world.z;
    const auto image = (point.ideal - centre) * scale;
    const double u = image.x, v = image.y;
    addRow<12>(normal, {x, y, z, 1.0, 0.0, 0.0, 0.0, 0.0, -u*x, -u*y, -u*z, -u});
    addRow<12>(normal, {0.0, 0.0, 0.0, 0.0, x, y, z, 1.0, -v*x, -v*y, -v*z, -v});
  }
  const auto [values, vectors] = symmetricEigen(normal);
  std::array<size_t, 12> order{};
  std::iota(order.begin(), order.end(), 0);
  std::ranges::sort(order, {}, [&](size_t index) { return values[index]; });
  if (values[order[1]] - values[order[0]] <= values[order.back()] * 1e-9) return std::nullopt;

  std::array<glm::dvec4, 3> rows{};
  for (size_t row = 0; row < rows.size(); ++row)
    for (glm::length_t column = 0; column < 4; ++column)
      rows[row][column] = vectors[4 * row + column][order[0]];
  rows[0] = rows[0] / scale + centre.x * rows[2];
  rows[1] = rows[1] / scale + centre.y * rows[2];
  const glm::dmat3 linear = glm::transpose(glm::dmat3(glm::dvec3(rows[0]), glm::dvec3(rows[1]), glm::dvec3(rows[2])));
  const double determinant = glm::determinant(linear);
  const double norm = std::sqrt((squaredNorm(linear[0]) + squaredNorm(linear[1]) + squaredNorm(linear[2])) / 3.0);
  if (!(norm > 0.0) || std::abs(determinant) <= 1e-6 * norm * norm * norm) return std::nullopt;
  glm::dmat3 rotation = linear / std::copysign(norm, determinant);
  // Polar iteration projects the free DLT matrix to its closest rotation.
  for (int iteration = 0; iteration < 16; ++iteration)
    rotation = 0.5 * (rotation + glm::transpose(glm::inverse(rotation)));
  rotation = glm::mat3_cast(glm::normalize(glm::quat_cast(rotation)));
  if (!finite(rotation[0]) || !finite(rotation[1]) || !finite(rotation[2])) return std::nullopt;

  // Re-estimate translation after imposing rigidity. Each pinhole ray gives
  // tx - u*tz and ty - v*tz as known functions of the rotated point.
  Matrix<3> translationNormal{};
  Vector<3> translationRhs{};
  for (const auto& point : points) {
    const glm::dvec3 camera = rotation * point.world;
    const double u = point.ideal.x, v = point.ideal.y;
    const double rhsX = u * camera.z - camera.x, rhsY = v * camera.z - camera.y;
    addRow<3>(translationNormal, {1, 0, -u});
    addRow<3>(translationNormal, {0, 1, -v});
    translationRhs[0] += rhsX;
    translationRhs[1] += rhsY;
    translationRhs[2] -= u * rhsX + v * rhsY;
  }
  const auto translation = solveLinear(translationNormal, translationRhs);
  if (!translation) return std::nullopt;
  return CameraPose{rotation, {(*translation)[0], (*translation)[1], (*translation)[2]}};
}

struct NormalEquations {
  double loss{};
  Matrix<6> matrix{};
  Vector<6> rhs{};
};

NormalEquations evaluate(const SensorCameraSettings& settings, const CameraPose& pose,
                         std::span<const Observation> points, bool differentiate) {
  NormalEquations result;
  for (const auto& point : points) {
    const glm::dvec3 rotated = pose.rotation * point.world;
    const auto projected = project(settings, rotated + pose.translation);
    if (!projected) {
      result.loss = std::numeric_limits<double>::infinity();
      break;
    }
    const glm::dvec2 error = projected->pixel - point.pixel;
    result.loss += squaredNorm(error);
    if (!differentiate) continue;
    const auto accumulate = [&](glm::dvec3 gradient, double residual) {
      const glm::dvec3 rotation = glm::cross(rotated, gradient);
      const Vector<6> row{rotation.x, rotation.y, rotation.z, gradient.x, gradient.y, gradient.z};
      addRow<6>(result.matrix, row);
      for (size_t column = 0; column < row.size(); ++column)
        result.rhs[column] -= row[column] * residual;
    };
    accumulate(projected->gradientX, error.x);
    accumulate(projected->gradientY, error.y);
  }
  return result;
}

CameraPose refine(const SensorCameraSettings& settings, CameraPose pose,
                  std::span<const Observation> points, int maxIterations) {
  double damping = 1e-3;
  auto equations = evaluate(settings, pose, points, true);
  for (int iteration = 0; iteration < maxIterations; ++iteration) {
    if (!std::isfinite(equations.loss) || equations.loss < 1e-18) break;
    auto system = equations.matrix;
    for (size_t i = 0; i < system.size(); ++i)
      system[i][i] += damping * (std::max)(system[i][i], 1e-9);
    const auto delta = solveLinear(system, equations.rhs);
    if (!delta) break;
    const glm::dvec3 rotation{(*delta)[0], (*delta)[1], (*delta)[2]};
    const glm::dvec3 translation{(*delta)[3], (*delta)[4], (*delta)[5]};
    const double angle = glm::length(rotation);
    if (angle + glm::length(translation) <= 1e-13) break;
    auto candidate = pose;
    if (angle > 0.0) candidate.rotation = glm::mat3_cast(glm::angleAxis(angle, rotation / angle)) * pose.rotation;
    candidate.translation += translation;
    const double loss = evaluate(settings, candidate, points, false).loss;
    if (loss < equations.loss) {
      pose = candidate;
      equations = evaluate(settings, pose, points, true);
      damping = (std::max)(1e-9, damping * 0.25);
    } else {
      damping *= 8.0;
      if (damping > 1e8) break;
    }
  }
  return pose;
}

struct Consensus {
  CameraPose pose;
  std::vector<Observation> inliers;
  double loss{std::numeric_limits<double>::infinity()};
};

Consensus score(const SensorCameraSettings& settings, const CameraPose& pose,
                 std::span<const Observation> points, double thresholdSquared) {
  Consensus result{.pose = pose, .loss = 0.0};
  result.inliers.reserve(points.size());
  for (const auto& point : points) {
    const auto projected = project(settings, pose.rotation * point.world + pose.translation);
    const double error = projected ? squaredNorm(projected->pixel - point.pixel) : thresholdSquared;
    if (projected && error <= thresholdSquared) result.inliers.push_back(point);
    result.loss += (std::min)(error, thresholdSquared);
  }
  return result;
}

bool better(const Consensus& candidate, const Consensus& current) {
  if (candidate.inliers.size() != current.inliers.size()) return candidate.inliers.size() > current.inliers.size();
  return candidate.loss < current.loss;
}

Consensus fitInliers(const SensorCameraSettings& settings, std::span<const Observation> points,
                      double thresholdSquared) {
  Consensus best;
  const auto consider = [&](std::span<const Observation> sample) {
    if (!wellDistributed(settings, sample)) return;
    const auto initial = initializePose(sample);
    if (!initial) return;
    auto candidate = score(settings, refine(settings, *initial, sample, 20), points, thresholdSquared);
    if (candidate.inliers.size() >= kSampleSize && better(candidate, best) &&
        wellDistributed(settings, candidate.inliers)) best = std::move(candidate);
  };
  consider(points);
  if (best.inliers.size() == points.size()) return best;

  std::array<size_t, kSampleSize> indices{};
  std::array<Observation, kSampleSize> sample{};
  const auto considerIndices = [&] {
    for (size_t i = 0; i < sample.size(); ++i) sample[i] = points[indices[i]];
    consider(sample);
  };
  if (points.size() <= 10) {
    // Enumerate all minimum sets for the common handful of clicked landmarks.
    std::iota(indices.begin(), indices.end(), 0);
    while (true) {
      considerIndices();
      size_t position = indices.size();
      while (position > 0 && indices[position - 1] == points.size() - indices.size() + position - 1) --position;
      if (position == 0 || best.inliers.size() == points.size()) break;
      ++indices[position - 1];
      for (size_t i = position; i < indices.size(); ++i) indices[i] = indices[i - 1] + 1;
    }
  } else {
    std::minstd_rand random(0x526u);
    for (int attempt = 0; attempt < 384 && best.inliers.size() < points.size(); ++attempt) {
      for (size_t i = 0; i < indices.size(); ++i) {
        const auto previous = std::span(indices).first(i);
        do indices[i] = random() % points.size();
        while (std::ranges::find(previous, indices[i]) != previous.end());
      }
      considerIndices();
    }
  }
  return best;
}

glm::dmat4 toProjectFromCamera(const CameraPose& pose, glm::dvec3 centre, double scale) {
  // RDF and the renderer's right/up/back convention differ by a proper
  // half-turn about X. Translation is first unnormalized in project space.
  const glm::dmat3 projectFromOptical = glm::transpose(pose.rotation);
  const glm::dvec3 eye = centre - scale * (projectFromOptical * pose.translation);
  return glm::dmat4{glm::dvec4(projectFromOptical[0], 0.0), glm::dvec4(-projectFromOptical[1], 0.0),
                    glm::dvec4(-projectFromOptical[2], 0.0), glm::dvec4(eye, 1.0)};
}

} // namespace

void validatePhotoRegistrationCalibration(const SensorCameraSettings& settings) {
  if (settings.width == 0 || settings.width > 8192 || settings.height == 0 || settings.height > 8192)
    fail("photo calibration dimensions must be in [1, 8192] pixels.");
  const glm::dvec2 focal(settings.fx, settings.fy), centre(settings.cx, settings.cy);
  if (!finite(focal) || focal.x <= 0.0 || focal.y <= 0.0 || !finite(centre))
    fail("focal lengths must be positive and all intrinsics must be finite.");
  const glm::dvec2 grid(settings.width, settings.height);
  const glm::vec2 ratio = glm::vec2(2.0 * (focal / grid));
  const glm::vec2 offset = glm::vec2(2.0 * (centre / grid) - 1.0);
  if (ratio.x <= 0.0f || ratio.y <= 0.0f || !std::isfinite(ratio.x) || !std::isfinite(ratio.y) ||
      !std::isfinite(offset.x) || !std::isfinite(offset.y))
    fail("intrinsics exceed renderer projection precision.");
  if (settings.distortion) {
    const auto [k1, k2, p1, p2, k3] = *settings.distortion;
    if (!std::ranges::all_of(std::array{k1, k2, p1, p2, k3}, [](double value) { return std::isfinite(value); }))
      fail("Brown-Conrady distortion coefficients must be finite.");
  }
}

std::optional<glm::dvec2> distortPhotoPixel(const SensorCameraSettings& settings, glm::dvec2 idealPixel) {
  const auto sample = distort(settings, toNormalized(settings, idealPixel));
  if (!validDistortion(sample)) return std::nullopt;
  const auto result = toPixel(settings, sample.point);
  return finite(result) ? std::optional(result) : std::nullopt;
}

std::optional<glm::dvec2> undistortPhotoPixel(const SensorCameraSettings& settings, glm::dvec2 distortedPixel) {
  const auto ideal = invertLens(settings, toNormalized(settings, distortedPixel));
  if (!ideal) return std::nullopt;
  const auto result = toPixel(settings, *ideal);
  return finite(result) ? std::optional(result) : std::nullopt;
}

std::optional<glm::dvec2> projectPhotoLandmark(const SensorCameraSettings& settings,
                                              const glm::dmat4& projectFromCamera,
                                              const glm::dvec3& projectMetres) {
  const glm::dvec3 local = glm::transpose(glm::dmat3(projectFromCamera)) *
      (projectMetres - glm::dvec3(projectFromCamera[3]));
  const auto projected = project(settings, {local.x, -local.y, -local.z});
  return projected ? std::optional(projected->pixel) : std::nullopt;
}

PhotoRegistrationFit solvePhotoRegistration(const SensorCameraSettings& settings,
                                            std::span<const PhotoRegistrationPoint> points,
                                            double inlierThresholdPixels) {
  validatePhotoRegistrationCalibration(settings);
  if (!(inlierThresholdPixels > 0.0 && inlierThresholdPixels <= 100.0))
    fail("the inlier threshold must lie in (0, 100] pixels.");
  if (points.size() > kPhotoRegistrationMaxPoints) fail("too many landmark pairs.");
  const auto isFit = [](const PhotoRegistrationPoint& point) { return !point.checkOnly; };
  const auto fitCount = static_cast<size_t>(std::ranges::count_if(points, isFit));
  if (fitCount < kSampleSize) fail("pick at least six fit landmarks on different surfaces or depths.");
  std::array<std::vector<double>, 3> coordinates;
  for (auto& axis : coordinates) axis.reserve(fitCount);
  for (const auto& point : points) {
    const auto project = point.projectMetres;
    const auto pixel = point.imagePixel;
    if (!finite(project) || (std::max)({std::abs(project.x), std::abs(project.y), std::abs(project.z)}) > kProjectCoordinateLimit ||
        !finite(pixel) ||
        pixel.x < 0.0 || pixel.x >= settings.width || pixel.y < 0.0 || pixel.y >= settings.height)
      fail("a landmark is outside the recorded image or project coordinate range.");
    if (!point.checkOnly)
      for (glm::length_t axis = 0; axis < 3; ++axis) coordinates[axis].push_back(project[axis]);
  }
  // An incorrectly paired model point may be far from the site. Keep it
  // from shrinking the remaining sample's effective baseline in DLT.
  const glm::dvec3 centre(median(coordinates[0]), median(coordinates[1]), median(coordinates[2]));
  std::vector<double> distances;
  distances.reserve(fitCount);
  for (const auto& point : points)
    if (!point.checkOnly) distances.push_back(glm::length(point.projectMetres - centre));
  const double scale = median(distances);
  if (scale <= 1e-9) fail("fit landmarks do not span a measurable project volume.");

  std::vector<Observation> fitPoints;
  fitPoints.reserve(fitCount);
  for (size_t i = 0; i < points.size(); ++i) {
    const auto& point = points[i];
    for (const auto& prior : points.first(i)) {
      if (squaredNorm((point.projectMetres - prior.projectMetres) / scale) < 1e-16 ||
          squaredNorm(point.imagePixel - prior.imagePixel) < 0.0025)
        fail("repeated model landmarks or image pixels must be removed.");
    }
    if (point.checkOnly) continue;
    const auto ideal = invertLens(settings, toNormalized(settings, point.imagePixel));
    if (!ideal) fail("the recorded lens is not invertible at a fit landmark.");
    fitPoints.push_back({(point.projectMetres - centre) / scale, point.imagePixel, *ideal});
  }
  const double thresholdSquared = inlierThresholdPixels * inlierThresholdPixels;
  auto best = fitInliers(settings, fitPoints, thresholdSquared);
  if (best.inliers.size() < kSampleSize || best.inliers.size() <= fitCount / 2) {
    if (!wellDistributed(settings, fitPoints))
      fail("fit landmarks are coplanar, collinear or too concentrated in the photo.");
    fail("could not find a unique camera with six distributed inliers. Review the landmark pairs.");
  }
  for (int attempt = 0; attempt < 3; ++attempt) {
    auto updated = score(settings, refine(settings, best.pose, best.inliers, 60), fitPoints, thresholdSquared);
    if (!better(updated, best) || !wellDistributed(settings, updated.inliers)) break;
    best = std::move(updated);
  }

  PhotoRegistrationFit result{.projectFromCamera = toProjectFromCamera(best.pose, centre, scale)};
  result.residuals.reserve(points.size());
  size_t checkCount = 0;
  double fitSquared = 0.0, checkSquared = 0.0;
  for (const auto& point : points) {
    const auto projection = projectPhotoLandmark(settings, result.projectFromCamera, point.projectMetres);
    auto& residual = result.residuals.emplace_back();
    if (!projection) continue;
    residual.projectable = true;
    residual.projectedPixel = *projection;
    residual.errorPixels = glm::length(*projection - point.imagePixel);
    residual.inlier = !point.checkOnly && residual.errorPixels <= inlierThresholdPixels;
    if (residual.inlier) {
      fitSquared += residual.errorPixels * residual.errorPixels;
      ++result.inlierCount;
    } else if (point.checkOnly) {
      checkSquared += residual.errorPixels * residual.errorPixels;
      ++checkCount;
    }
  }
  if (result.inlierCount < kSampleSize || result.inlierCount <= fitCount / 2)
    fail("project coordinates lose the precision needed by the solved camera.");
  result.inlierRmsPixels = std::sqrt(fitSquared / static_cast<double>(result.inlierCount));
  if (checkCount) result.checkRmsPixels = std::sqrt(checkSquared / static_cast<double>(checkCount));
  return result;
}

} // namespace container::robotics
