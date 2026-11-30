#include "Container/utility/SurveyDeviation.h"

#include "Container/utility/ModelImportCancellation.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

namespace container::util {
namespace {

using Point = glm::dvec3;
constexpr double kMaxCoordinateMagnitude = 1e30;
constexpr double kMinRadiusMetres = 1e-9;
constexpr double kMaxRadiusMetres = 1e9;
constexpr uint32_t kNoNode = std::numeric_limits<uint32_t>::max();
constexpr uint32_t kLeafSize = 8;
constexpr size_t kMaximumDistanceTests = 250'000'000;
constexpr double kGoldenRatioConjugate = 0.61803398874989485;

Point ToPoint(const SitePoint& point) { return {point[0], point[1], point[2]}; }
SitePoint FromPoint(const Point& point) { return {point.x, point.y, point.z}; }

double SquaredLength(const Point& point) { return glm::dot(point, point); }

bool SupportedCoordinate(const SitePoint& point) {
  return std::ranges::all_of(point, [](double value) { return std::abs(value) <= kMaxCoordinateMagnitude; });
}

template <class T>
size_t ReservedBytes(const std::vector<T>& values) {
  return sizeof(T) * values.capacity();
}

struct Bounds {
  Point min{std::numeric_limits<double>::infinity()};
  Point max{-std::numeric_limits<double>::infinity()};

  void Include(const Bounds& other) {
    min = glm::min(min, other.min);
    max = glm::max(max, other.max);
  }

  [[nodiscard]] int LongestAxis() const {
    const auto extent = max - min;
    const int horizontal = extent.x >= extent.y ? 0 : 1;
    return extent[horizontal] >= extent.z ? horizontal : 2;
  }

  [[nodiscard]] double GapSquared(const Point& point) const {
    return SquaredLength(point - glm::clamp(point, min, max));
  }
};

struct TreeNode {
  Bounds bounds{};
  uint32_t begin{}, end{}, left{kNoNode}, right{kNoNode};
};

// A median-split tree for triangles and for per-occurrence measured points.
// The caller owns the compact leaf index ranges and the original geometry.
class SpatialTree {
public:
  template <class Box>
  uint32_t Build(std::span<uint32_t> order, uint32_t begin, uint32_t end, const Box& boxFor,
                 const std::stop_token& stop) {
    checkModelImportCancellation(stop);
    TreeNode node{.begin = begin, .end = end};
    for (uint32_t i = begin; i < end; ++i) {
      if ((i & 4095u) == 0) checkModelImportCancellation(stop);
      node.bounds.Include(boxFor(order[i]));
    }
    const auto index = static_cast<uint32_t>(nodes_.size());
    nodes_.push_back(node);
    if (end - begin > kLeafSize) {
      const auto middle = std::midpoint(begin, end);
      const auto axis = node.bounds.LongestAxis();
      const auto key = [&](uint32_t id) {
        const Bounds bounds = boxFor(id);
        return std::pair{std::midpoint(bounds.min[axis], bounds.max[axis]), id};
      };
      std::nth_element(order.begin() + begin, order.begin() + middle, order.begin() + end,
                       [&](uint32_t a, uint32_t b) { return key(a) < key(b); });
      const auto left = Build(order, begin, middle, boxFor, stop);
      const auto right = Build(order, middle, end, boxFor, stop);
      nodes_[index].left = left;
      nodes_[index].right = right;
    }
    return index;
  }

  template <class Visit>
  bool Search(uint32_t root, std::span<const uint32_t> order, const Point& point,
              const double& maximumSquared, const Visit& visit) const {
    return SearchNode(root, nodes_[root].bounds.GapSquared(point), order, point, maximumSquared, visit);
  }

  [[nodiscard]] size_t ReservedBytes() const { return nodes_.capacity() * sizeof(TreeNode); }

private:
  template <class Visit>
  bool SearchNode(uint32_t index, double lowerBound, std::span<const uint32_t> order, const Point& point,
                  const double& maximumSquared, const Visit& visit) const {
    if (lowerBound > maximumSquared) return false;
    const auto& node = nodes_[index];
    if (node.left == kNoNode) {
      for (uint32_t i = node.begin; i < node.end; ++i)
        if (visit(order[i])) return true;
      return false;
    }
    const double leftGap = nodes_[node.left].bounds.GapSquared(point);
    const double rightGap = nodes_[node.right].bounds.GapSquared(point);
    if (leftGap <= rightGap)
      return SearchNode(node.left, leftGap, order, point, maximumSquared, visit) ||
             SearchNode(node.right, rightGap, order, point, maximumSquared, visit);
    return SearchNode(node.right, rightGap, order, point, maximumSquared, visit) ||
           SearchNode(node.left, leftGap, order, point, maximumSquared, visit);
  }

  std::vector<TreeNode> nodes_;
};

struct TrianglePlan {
  Bounds bounds;
  Point normal;
  double area{};
  uint32_t inputIndex{}, probeCount{};
};

struct ClosestPoint {
  Point point;
  double distanceSquared{};
};

ClosestPoint ClosestOnSegment(const Point& p, const Point& a, const Point& b) {
  const Point edge = b - a;
  const double lengthSquared = SquaredLength(edge);
  const double fraction = lengthSquared > 0.0 ? std::clamp(glm::dot(p - a, edge) / lengthSquared, 0.0, 1.0) : 0.0;
  const Point q = a + edge * fraction;
  return {q, SquaredLength(p - q)};
}

ClosestPoint ClosestOnTriangle(const Point& query, const SurveyDeviationTriangle& triangle, const Point& normal) {
  // Work relative to the first vertex so the distance calculation does not
  // subtract large absolute coordinates after the face or edge projection.
  const Point a = ToPoint(triangle.vertices[0]);
  const Point ab = ToPoint(triangle.vertices[1]) - a;
  const Point ac = ToPoint(triangle.vertices[2]) - a;
  const Point p = query - a;
  const double signedPlaneDistance = glm::dot(p, normal);
  const Point q = p - signedPlaneDistance * normal;
  if (glm::dot(glm::cross(ab, q), normal) >= 0.0 &&
      glm::dot(glm::cross(ac - ab, q - ab), normal) >= 0.0 &&
      glm::dot(glm::cross(-ac, q - ac), normal) >= 0.0) {
    return {a + q, signedPlaneDistance * signedPlaneDistance};
  }
  const Point origin(0.0);
  auto closest = std::min({ClosestOnSegment(p, origin, ab), ClosestOnSegment(p, ab, ac),
                           ClosestOnSegment(p, ac, origin)},
                          [](const ClosestPoint& first, const ClosestPoint& second) {
                            return first.distanceSquared < second.distanceSquared;
                          });
  closest.point += a;
  return closest;
}

struct TriangleMatch {
  ClosestPoint point;
  uint32_t occurrenceIndex{}, inputIndex{};

  [[nodiscard]] auto SortKey() const {
    return std::tuple{point.distanceSquared, occurrenceIndex, inputIndex};
  }

  [[nodiscard]] SurveySurfaceMatch Surface() const {
    return {occurrenceIndex, FromPoint(point.point), std::sqrt(point.distanceSquared)};
  }
};

void CountDistanceTest(size_t& count, const std::stop_token& stop) {
  ++count;
  if ((count & 1023u) == 0) checkModelImportCancellation(stop);
  if (count > kMaximumDistanceTests)
    throw std::runtime_error("Survey comparison exceeded the distance-test budget. Reduce the search or coverage radius.");
}

SurveyDeviationSample MatchSample(SitePoint projectMetres, const SurveyDeviationSettings& settings,
    const SpatialTree& tree, std::span<const uint32_t> order, std::span<const TrianglePlan> plans,
    std::span<const SurveyDeviationTriangle> triangles, size_t& tests, const std::stop_token& stop) {
  SurveyDeviationSample result{.projectMetres = projectMetres};
  if (order.empty()) return result;
  const Point query = ToPoint(projectMetres);
  const double searchSquared = settings.searchRadiusMetres * settings.searchRadiusMetres;
  double maximumSquared = searchSquared;
  std::optional<TriangleMatch> best, competing;
  tree.Search(0, order, query, maximumSquared, [&](uint32_t index) {
    const auto& plan = plans[index];
    if (plan.bounds.GapSquared(query) > maximumSquared) return false;
    const auto& triangle = triangles[plan.inputIndex];
    CountDistanceTest(tests, stop);
    TriangleMatch candidate{ClosestOnTriangle(query, triangle, plan.normal), triangle.occurrenceIndex, plan.inputIndex};
    if (candidate.point.distanceSquared > maximumSquared) return false;
    if (!best || candidate.SortKey() < best->SortKey()) {
      if (best && candidate.occurrenceIndex != best->occurrenceIndex) competing = best;
      best = candidate;
      const double threshold = std::sqrt(best->point.distanceSquared) + settings.ambiguityMetres;
      maximumSquared = std::min(searchSquared, std::nextafter(threshold * threshold,
                                                             std::numeric_limits<double>::infinity()));
    } else if (candidate.occurrenceIndex != best->occurrenceIndex &&
               (!competing || candidate.SortKey() < competing->SortKey())) {
      competing = candidate;
    }
    return false;
  });
  if (best) result.match = best->Surface();
  if (competing && competing->point.distanceSquared <= maximumSquared) result.competingMatch = competing->Surface();
  return result;
}

Point ProbePosition(const SurveyDeviationTriangle& triangle, uint32_t index, uint32_t count) {
  const Point a = ToPoint(triangle.vertices[0]);
  const Point ab = ToPoint(triangle.vertices[1]) - a;
  const Point ac = ToPoint(triangle.vertices[2]) - a;
  if (count == 1) return a + (ab + ac) / 3.0;
  // Equal-area, deterministic samples of the reference triangle.
  const double radial = std::sqrt((static_cast<double>(index) + 0.5) / count);
  const double edge = std::fmod((static_cast<double>(index) + 0.5) * kGoldenRatioConjugate, 1.0);
  return a + radial * ((1.0 - edge) * ab + edge * ac);
}

size_t PlanCoverage(std::span<TrianglePlan> plans, double& areaPerProbe, const std::stop_token& stop) {
  const auto countProbes = [&]() {
    size_t count = 0;
    for (size_t i = 0; i < plans.size(); ++i) {
      if ((i & 4095u) == 0) checkModelImportCancellation(stop);
      auto& plan = plans[i];
      const double needed = std::max(1.0, std::ceil(plan.area / areaPerProbe));
      if (needed > static_cast<double>(kMaxSurveyCoverageProbes - count))
        return kMaxSurveyCoverageProbes + 1;
      plan.probeCount = static_cast<uint32_t>(needed);
      count += plan.probeCount;
    }
    return count;
  };
  auto count = countProbes();
  if (count <= kMaxSurveyCoverageProbes) return count;
  const auto area = std::accumulate(plans.begin(), plans.end(), 0.0,
      [](double sum, const TrianglePlan& plan) { return sum + plan.area; });
  // Allow one extra probe per triangle for rounding up. The measured
  // evidence radius remains exactly the requested value.
  const double available = static_cast<double>(kMaxSurveyCoverageProbes - plans.size());
  areaPerProbe = std::max(areaPerProbe, area / available);
  count = countProbes();
  if (count > kMaxSurveyCoverageProbes) {
    areaPerProbe *= 2.0;
    count = countProbes();
  }
  return count;
}

void AccumulateSample(SurveyDeviationResult& result, const SurveyDeviationSample& sample, uint32_t index) {
  if (!sample.match) {
    ++result.unmatchedSampleCount;
    return;
  }
  const auto& match = *sample.match;
  auto& element = result.elements[match.occurrenceIndex];
  if (sample.competingMatch) {
    ++result.ambiguousSampleCount;
    ++element.ambiguousCount;
    ++result.elements[sample.competingMatch->occurrenceIndex].ambiguousCount;
    return;
  }
  ++result.matchedSampleCount;
  ++element.sampleCount;
  if (match.distanceMetres > result.settings.toleranceMetres) ++element.aboveToleranceCount;
  if (!element.maximumMetres || match.distanceMetres > *element.maximumMetres) {
    element.maximumMetres = match.distanceMetres;
    element.representativeSampleIndex = index;
  }
}

double Quantile(std::span<const double> sorted, double fraction) {
  const double row = fraction * static_cast<double>(sorted.size() - 1);
  const auto lower = static_cast<size_t>(row);
  const auto upper = std::min(lower + 1, sorted.size() - 1);
  return std::lerp(sorted[lower], sorted[upper], row - static_cast<double>(lower));
}

size_t GroupAndSummarize(SurveyDeviationResult& result, const std::stop_token& stop) {
  std::vector<size_t> nextIndex;
  nextIndex.reserve(result.elements.size());
  size_t offset = 0;
  for (auto& element : result.elements) {
    element.sampleIndexOffset = offset;
    nextIndex.push_back(offset);
    offset += element.sampleCount;
  }
  result.elementSampleIndices.resize(result.matchedSampleCount);
  for (uint32_t i = 0; i < result.samples.size(); ++i) {
    if ((i & 4095u) == 0) checkModelImportCancellation(stop);
    const auto& sample = result.samples[i];
    if (sample.match && !sample.competingMatch)
      result.elementSampleIndices[nextIndex[sample.match->occurrenceIndex]++] = i;
  }

  std::vector<double> distances;
  for (auto& element : result.elements) {
    if (element.sampleCount == 0) continue;
    checkModelImportCancellation(stop);
    distances.clear();
    const auto samples = std::span(result.elementSampleIndices).subspan(element.sampleIndexOffset, element.sampleCount);
    for (uint32_t index : samples) distances.push_back(result.samples[index].match->distanceMetres);
    std::ranges::sort(distances);
    element.medianMetres = Quantile(distances, 0.5);
    element.p95Metres = Quantile(distances, 0.95);
  }
  return ReservedBytes(nextIndex) + ReservedBytes(distances);
}

size_t ComputeCoverage(SurveyDeviationResult& result, std::span<const TrianglePlan> plans,
    std::span<const SurveyDeviationTriangle> triangles, size_t count, const std::stop_token& stop) {
  const auto boxFor = [&](uint32_t index) {
    const Point point = ToPoint(result.samples[index].projectMetres);
    return Bounds{point, point};
  };
  SpatialTree pointTree;
  auto order = result.elementSampleIndices;
  std::vector<uint32_t> roots(result.elements.size(), kNoNode);
  for (size_t i = 0; i < result.elements.size(); ++i) {
    if ((i & 4095u) == 0) checkModelImportCancellation(stop);
    const auto& element = result.elements[i];
    if (element.sampleCount > kLeafSize) {
      const auto begin = static_cast<uint32_t>(element.sampleIndexOffset);
      const auto end = static_cast<uint32_t>(element.sampleIndexOffset + element.sampleCount);
      roots[i] = pointTree.Build(order, begin, end, boxFor, stop);
    }
  }
  const double radiusSquared = result.settings.coverageRadiusMetres * result.settings.coverageRadiusMetres;
  size_t tests = 0;
  result.coverage.reserve(count);
  for (const auto& plan : plans) {
    const auto& triangle = triangles[plan.inputIndex];
    const auto occurrenceIndex = triangle.occurrenceIndex;
    auto& element = result.elements[occurrenceIndex];
    const double areaPerProbe = plan.area / plan.probeCount;
    element.probeCount += plan.probeCount;
    element.totalAreaSquareMetres += plan.area;
    for (uint32_t i = 0; i < plan.probeCount; ++i) {
      if ((result.coverage.size() & 1023u) == 0) checkModelImportCancellation(stop);
      const Point point = ProbePosition(triangle, i, plan.probeCount);
      const auto within = [&](uint32_t sampleIndex) {
        CountDistanceTest(tests, stop);
        return SquaredLength(point - ToPoint(result.samples[sampleIndex].projectMetres)) <= radiusSquared;
      };
      const auto root = roots[occurrenceIndex];
      const bool observed = root != kNoNode ? pointTree.Search(root, order, point, radiusSquared, within) :
          std::ranges::any_of(std::span(order).subspan(element.sampleIndexOffset, element.sampleCount), within);
      result.coverage.push_back({FromPoint(point), occurrenceIndex, areaPerProbe, observed});
      if (observed) {
        ++element.observedProbeCount;
        element.observedAreaSquareMetres += areaPerProbe;
      }
    }
  }
  return ReservedBytes(order) + ReservedBytes(roots) + pointTree.ReservedBytes();
}

size_t RetainedBytes(const SurveyDeviationResult& result) {
  size_t strings = 0;
  for (const auto& element : result.elements)
    strings += element.occurrence.id.capacity() + element.occurrence.globalId.capacity() + element.occurrence.name.capacity();
  return strings + ReservedBytes(result.elements) + ReservedBytes(result.samples) +
      ReservedBytes(result.elementSampleIndices) + ReservedBytes(result.coverage);
}

} // namespace

void ValidateSurveyDeviationSettings(const SurveyDeviationSettings& settings) {
  const auto valid = [](double value, double minimum) { return value >= minimum && value <= kMaxRadiusMetres; };
  if (!valid(settings.toleranceMetres, 0.0) || !valid(settings.ambiguityMetres, 0.0) ||
      !valid(settings.coverageRadiusMetres, kMinRadiusMetres) || !valid(settings.searchRadiusMetres, kMinRadiusMetres))
    throw std::invalid_argument("Survey deviation settings require finite, non-negative thresholds and positive radii.");
}

SurveyDeviationResult BuildSurveyDeviation(const SurveyCloud& cloud, const SurveyRegistration& registration,
    std::vector<SurveyDeviationOccurrence> occurrences, std::span<const SurveyDeviationTriangle> triangles,
    SurveyDeviationSettings settings, std::stop_token stop) {
  const auto started = std::chrono::steady_clock::now();
  checkModelImportCancellation(stop);
  ValidateSurveyDeviationSettings(settings);
  if (registration.method == SurveyRegistrationMethod::Unregistered || cloud.samples.empty() ||
      cloud.samples.front().xyz != registration.origin || cloud.fingerprint != registration.surveyFingerprint ||
      !IsRigidSiteTransform(registration.projectFromRebasedMetres))
    throw std::invalid_argument("Survey comparison requires the source and accepted rigid registration to match.");
  if (cloud.samples.size() > kMaxSurveySamples || triangles.size() > kMaxSurveyDeviationTriangles ||
      occurrences.size() > kMaxSurveyDeviationTriangles)
    throw std::invalid_argument("Survey comparison exceeds its survey or IFC surface limits.");
  ValidateSurveyProfile(registration.profile);
  {
    std::vector<std::string_view> ids;
    ids.reserve(occurrences.size());
    for (const auto& occurrence : occurrences) ids.push_back(occurrence.id);
    std::ranges::sort(ids);
    if ((!ids.empty() && ids.front().empty()) || std::ranges::adjacent_find(ids) != ids.end())
      throw std::invalid_argument("Survey comparison requires distinct IFC occurrence identifiers.");
  }

  SurveyDeviationResult result;
  result.settings = settings;
  result.elements.reserve(occurrences.size());
  for (auto& occurrence : occurrences) result.elements.push_back({.occurrence = std::move(occurrence)});
  std::vector<SurveyDeviationOccurrence>().swap(occurrences);

  std::vector<TrianglePlan> plans;
  plans.reserve(triangles.size());
  result.coverageTargetAreaSquareMetres = 0.25 * settings.coverageRadiusMetres * settings.coverageRadiusMetres;
  for (uint32_t i = 0; i < triangles.size(); ++i) {
    if ((i & 4095u) == 0) checkModelImportCancellation(stop);
    const auto& triangle = triangles[i];
    if (triangle.occurrenceIndex >= result.elements.size() ||
        !std::ranges::all_of(triangle.vertices, SupportedCoordinate))
      throw std::invalid_argument("Survey comparison contains an invalid IFC surface triangle.");
    const Point a = ToPoint(triangle.vertices[0]);
    const Point b = ToPoint(triangle.vertices[1]);
    const Point c = ToPoint(triangle.vertices[2]);
    const Point normal = glm::cross(b - a, c - a);
    const double twiceArea = std::sqrt(SquaredLength(normal));
    if (twiceArea == 0.0) {
      ++result.degenerateTriangleCount;
      continue;
    }
    plans.push_back({{glm::min(a, glm::min(b, c)), glm::max(a, glm::max(b, c))},
                     normal / twiceArea, 0.5 * twiceArea, i});
  }
  if (plans.empty()) throw std::runtime_error("The registered IFC source has no comparable triangles.");
  result.triangleCount = plans.size();
  const size_t totalProbes = PlanCoverage(plans, result.coverageTargetAreaSquareMetres, stop);

  {
    std::vector<uint32_t> order(plans.size());
    std::iota(order.begin(), order.end(), uint32_t{0});
    SpatialTree trianglesTree;
    trianglesTree.Build(order, 0, static_cast<uint32_t>(order.size()),
                        [&](uint32_t i) { return plans[i].bounds; }, stop);
    size_t tests = 0;
    result.samples.reserve(cloud.samples.size());
    for (uint32_t i = 0; i < cloud.samples.size(); ++i) {
      if ((i & 1023u) == 0) checkModelImportCancellation(stop);
      const auto point = SurveyProjectPoint(registration, cloud.samples[i].xyz);
      if (!SupportedCoordinate(point))
        throw std::invalid_argument("Survey sample is outside the comparison coordinate range.");
      auto sample = MatchSample(point, settings, trianglesTree, order, plans, triangles, tests, stop);
      AccumulateSample(result, sample, i);
      result.samples.push_back(std::move(sample));
    }
    result.estimatedPeakBytes = RetainedBytes(result) + ReservedBytes(plans) +
        ReservedBytes(order) + trianglesTree.ReservedBytes();
  }
  const size_t statsBytes = GroupAndSummarize(result, stop);
  result.estimatedPeakBytes = std::max(result.estimatedPeakBytes, RetainedBytes(result) + ReservedBytes(plans) + statsBytes);
  const size_t coverageBytes = ComputeCoverage(result, plans, triangles, totalProbes, stop);
  result.estimatedPeakBytes = std::max(result.estimatedPeakBytes, RetainedBytes(result) + ReservedBytes(plans) + coverageBytes);
  checkModelImportCancellation(stop);
  result.elapsedMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  return result;
}

} // namespace container::util
