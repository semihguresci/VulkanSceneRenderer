#include "Container/robotics/BimInspectionRoute.h"

#include "Container/robotics/BimCollisionWorld.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <queue>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace container::robotics {
namespace {

using Cell = uint32_t;
constexpr Cell noCell = std::numeric_limits<Cell>::max();
constexpr double infinity = std::numeric_limits<double>::infinity();
constexpr size_t maxGridCells = 262'144;
constexpr size_t maxTargets = 64;
constexpr size_t maxStops = 32;
constexpr size_t maxFleetWaypoints = 256;
constexpr size_t maxVisibilityQueries = 500'000;
constexpr double cornerMarginMeters = .005;
constexpr double pointToleranceMeters = 1e-8;

struct GridOffset { int column, row; };
constexpr std::array<GridOffset, 8> neighbours{{
    {-1, -1}, {0, -1}, {1, -1}, {-1, 0}, {1, 0}, {-1, 1}, {0, 1}, {1, 1}}};

bool finite(glm::dvec3 value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool within(double value, double minimum, double maximum) {
  return value >= minimum && value <= maximum;
}

double planarDistance(glm::dvec3 from, glm::dvec3 to) {
  const auto delta = to - from;
  return std::hypot(delta.x, delta.y);
}

void validate(const BimInspectionRouteOptions& options, const BimInspectionVisibilityQuery& visibility) {
  if (!visibility || !finite(options.start.position) || !std::isfinite(options.start.yaw))
    throw std::invalid_argument("Inspection planning requires a finite start pose and a visibility query");
  if (!options.map.width || !options.map.height ||
      uint64_t(options.map.width) * options.map.height > maxGridCells)
    throw std::invalid_argument("Inspection planning requires a map with at most 262144 cells");
  if (!std::isfinite(options.map.robotRadiusMeters) || options.map.robotRadiusMeters <= 0 ||
      !std::isfinite(options.map.robotHeightMeters) || options.map.robotHeightMeters < 2 * options.map.robotRadiusMeters)
    throw std::invalid_argument("Inspection planning requires a positive radius and a capsule height of at least two radii");
  if (!std::isfinite(options.candidateSpacingMeters) || options.candidateSpacingMeters <= 0 ||
      !std::isfinite(options.maxTravelMeters) || options.maxTravelMeters < 0 ||
      !std::isfinite(options.distancePenaltyPerMetre) || options.distancePenaltyPerMetre < 0 ||
      !within(options.waypointToleranceMeters, .001, 1) ||
      !options.maxStops || options.maxStops > maxStops)
    throw std::invalid_argument("Invalid inspection spacing, travel budget, distance penalty, stop limit or waypoint tolerance");
  if (options.targets.empty() || options.targets.size() > maxTargets)
    throw std::invalid_argument("Inspection planning requires 1 to 64 targets");
  std::unordered_set<std::string_view> ids;
  for (const auto& target : options.targets) {
    if (target.entityId.empty() || !ids.insert(target.entityId).second ||
        !std::isfinite(target.weight) || target.weight <= 0 || target.weight > 1e6 ||
        (target.lookAt && !finite(*target.lookAt)))
      throw std::invalid_argument("Inspection targets require unique IDs, finite positions and positive weights up to 1000000");
  }
}

enum class Edge : uint8_t { Untested, Blocked, Clear };

struct GridNode {
  bool measured{};
  std::optional<glm::dvec3> position;
  std::array<Edge, neighbours.size()> edges{};
};

struct DistanceTree {
  std::vector<double> distance;
  std::vector<Cell> parent;

  bool reaches(Cell cell) const { return cell != noCell && std::isfinite(distance[cell]); }
};

class SupportedGrid {
public:
  SupportedGrid(const BimNavigationMapSettings& settings, std::vector<BimNavigationCell> cells,
                BimWalkabilityQueries queries, BimWalkabilitySettings capsule)
      : settings_(settings), cells_(std::move(cells)), queries_(std::move(queries)), capsule_(capsule),
        nodes_(cells_.size()) {}

  [[nodiscard]] bool free(Cell cell) const { return cells_[cell] == BimNavigationCell::Free; }

  [[nodiscard]] Cell containingCell(glm::dvec3 point) const {
    const auto offset = (glm::dvec2(point) - settings_.originMeters) / settings_.resolutionMeters;
    if (offset.x < 0 || offset.y < 0 || offset.x >= settings_.width || offset.y >= settings_.height)
      return noCell;
    return index(static_cast<Cell>(offset.x), static_cast<Cell>(offset.y));
  }

  [[nodiscard]] Cell index(Cell column, Cell row) const { return row * settings_.width + column; }

  [[nodiscard]] bool verifies(glm::dvec3 from, glm::dvec3 to) const {
    return traceWalkablePath(from, to, queries_, capsule_).reachable;
  }

  [[nodiscard]] std::optional<glm::dvec3> supportedPoint(glm::dvec3 point) const {
    const auto trace = traceWalkablePath(point, point, queries_, capsule_);
    return trace.reachable ? std::optional(trace.reachedFeet) : std::nullopt;
  }

  [[nodiscard]] const std::optional<glm::dvec3>& position(Cell cell) {
    auto& node = nodes_[cell];
    if (node.measured) return node.position;
    node.measured = true;
    if (free(cell)) {
      const auto xy = settings_.originMeters + settings_.resolutionMeters *
          (glm::dvec2(cell % settings_.width, cell / settings_.width) + glm::dvec2(.5));
      node.position = supportedPoint({xy, settings_.floorMeters});
    }
    return node.position;
  }

  [[nodiscard]] DistanceTree fromStart(glm::dvec3 start) {
    return shortestDistances(connectors(start, true));
  }

  [[nodiscard]] DistanceTree fromCell(Cell cell) {
    const std::array<Root, 1> roots{{{0, cell}}};
    return shortestDistances(roots);
  }

  [[nodiscard]] std::vector<glm::dvec3> returnLeg(
      glm::dvec3 departure, glm::dvec3 start, const DistanceTree& tree) {
    auto distance = infinity;
    Cell nearest = noCell;
    for (const auto& [cost, cell] : connectors(start, false)) {
      if (!tree.reaches(cell) || tree.distance[cell] + cost >= distance) continue;
      distance = tree.distance[cell] + cost;
      nearest = cell;
    }
    if (nearest == noCell) return {};
    auto leg = buildLeg(departure, *position(nearest), nearest, tree);
    if (glm::length(leg.back() - start) > pointToleranceMeters) leg.push_back(start);
    else leg.back() = start;
    return leg;
  }

  [[nodiscard]] std::vector<glm::dvec3> buildLeg(
      glm::dvec3 departure, glm::dvec3 arrival, Cell goal, const DistanceTree& tree) {
    if (goal == noCell) return {arrival};
    std::vector<glm::dvec3> reverse;
    for (auto current = goal; current != noCell; current = tree.parent[current])
      reverse.push_back(*position(current));
    std::ranges::reverse(reverse);
    if (glm::length(reverse.front() - departure) <= pointToleranceMeters)
      reverse.erase(reverse.begin());
    if (reverse.empty()) return {arrival};

    // Keep an explicit connector between an off-centre start and its first
    // grid point, followed by checked straight runs through the grid.
    std::vector<glm::dvec3> result{reverse.front()};
    size_t anchor = 0;
    while (anchor + 1 < reverse.size()) {
      const auto first = reverse[anchor + 1] - reverse[anchor];
      size_t end = anchor + 1;
      while (end + 1 < reverse.size()) {
        const auto delta = reverse[end + 1] - reverse[end];
        if (glm::dot(first, delta) <= 0 || glm::length(glm::cross(first, delta)) > 1e-10) break;
        ++end;
      }
      if (end > anchor + 1 && !verifies(reverse[anchor], reverse[end])) end = anchor + 1;
      result.push_back(reverse[end]);
      anchor = end;
    }
    return result;
  }

private:
  using Root = std::pair<double, Cell>;
  const BimNavigationMapSettings& settings_;
  std::vector<BimNavigationCell> cells_;
  BimWalkabilityQueries queries_;
  BimWalkabilitySettings capsule_;
  std::vector<GridNode> nodes_;

  [[nodiscard]] Cell validIndex(int column, int row) const {
    if (column < 0 || row < 0 || static_cast<Cell>(column) >= settings_.width ||
        static_cast<Cell>(row) >= settings_.height)
      return noCell;
    return index(static_cast<Cell>(column), static_cast<Cell>(row));
  }

  [[nodiscard]] std::vector<Root> connectors(glm::dvec3 start, bool outbound) {
    const Cell cell = containingCell(start);
    if (cell == noCell)
      throw std::invalid_argument("Inspection start must lie inside the selected floor map");
    const auto column = static_cast<int>(cell % settings_.width);
    const auto row = static_cast<int>(cell / settings_.width);
    std::vector<Root> result;
    for (int dy = -1; dy <= 1; ++dy) {
      for (int dx = -1; dx <= 1; ++dx) {
        const auto candidate = validIndex(column + dx, row + dy);
        if (candidate == noCell) continue;
        const auto& point = position(candidate);
        if (point && (outbound ? verifies(start, *point) : verifies(*point, start)))
          result.emplace_back(planarDistance(*point, start), candidate);
      }
    }
    return result;
  }

  [[nodiscard]] Cell connectedNeighbour(Cell current, size_t direction) {
    auto& status = nodes_[current].edges[direction];
    if (status == Edge::Blocked) return noCell;
    const auto [dx, dy] = neighbours[direction];
    const auto column = static_cast<int>(current % settings_.width);
    const auto row = static_cast<int>(current / settings_.width);
    const auto next = validIndex(column + dx, row + dy);
    if (status == Edge::Clear) return next;
    status = Edge::Blocked;
    if (next == noCell || !position(next)) return noCell;
    // Clear both cardinal cells before attempting a diagonal across the
    // shared corner. The capsule sweep then validates the actual segment.
    if (dx && dy && (!position(validIndex(column + dx, row)) ||
                    !position(validIndex(column, row + dy))))
      return noCell;
    if (!verifies(*position(current), *position(next))) return noCell;
    status = Edge::Clear;
    return next;
  }

  [[nodiscard]] DistanceTree shortestDistances(std::span<const Root> roots) {
    DistanceTree tree{std::vector<double>(cells_.size(), infinity),
                      std::vector<Cell>(cells_.size(), noCell)};
    std::priority_queue<Root, std::vector<Root>, std::greater<>> queue;
    for (const auto& [cost, cell] : roots) {
      tree.distance[cell] = cost;
      queue.emplace(cost, cell);
    }
    while (!queue.empty()) {
      const auto [cost, current] = queue.top();
      queue.pop();
      if (cost != tree.distance[current]) continue;
      for (size_t direction = 0; direction < neighbours.size(); ++direction) {
        const auto next = connectedNeighbour(current, direction);
        if (next == noCell) continue;
        const auto distance = cost + planarDistance(*position(next), *position(current));
        if (distance >= tree.distance[next]) continue;
        tree.distance[next] = distance;
        tree.parent[next] = current;
        queue.emplace(distance, next);
      }
    }
    return tree;
  }
};

struct Candidate {
  Cell cell{noCell};
  DrivePose pose;
  std::vector<size_t> visibleTargets;
};

struct TargetEvidence {
  bool reachableVisible{}, disconnectedVisible{}, occluded{}, outside{}, visited{};

  void observe(BimInspectionVisibility result, bool reachable) {
    using enum BimInspectionVisibility;
    switch (result) {
    case Visible: (reachable ? reachableVisible : disconnectedVisible) = true; break;
    case Occluded: occluded |= reachable; break;
    case OutsideView: outside |= reachable; break;
    case InsufficientEvidence: break;
    }
  }

  [[nodiscard]] BimInspectionRouteTargetStatus status() const {
    using enum BimInspectionRouteTargetStatus;
    if (visited) return Planned;
    if (reachableVisible) return Budget;
    if (disconnectedVisible) return Unreachable;
    if (occluded) return Occluded;
    if (outside) return OutsideView;
    return InsufficientEvidence;
  }
};

std::vector<double> candidateHeadings(glm::dvec3 position, const BimInspectionRouteOptions& options,
                                      bool includeStartHeading) {
  std::vector<double> headings;
  if (includeStartHeading)
    headings.push_back(std::remainder(options.start.yaw, 2 * std::numbers::pi));
  for (const auto& target : options.targets) {
    if (!target.lookAt) continue;
    const auto delta = *target.lookAt - position;
    if (std::hypot(delta.x, delta.y) <= pointToleranceMeters) continue;
    const auto heading = std::atan2(delta.y, delta.x);
    if (std::ranges::none_of(headings, [heading](double candidate) {
          return std::abs(std::remainder(heading - candidate, 2 * std::numbers::pi)) < 1e-9;
        }))
      headings.push_back(heading);
  }
  return headings;
}

double polylineLength(glm::dvec3 start, std::span<const glm::dvec3> points) {
  double distance = 0;
  for (const auto point : points) {
    distance += planarDistance(start, point);
    start = point;
  }
  return distance;
}

} // namespace

BimInspectionRoute planBimInspectionRoute(
    const CookedBimCollision& geometry, std::span<const BimWalkableSurface> support,
    const BimInspectionRouteOptions& options, const BimInspectionVisibilityQuery& visibility) {
  validate(options, visibility);
  auto map = options.map;
  // Keep the entire footprint clear even if the simulator accepts a point
  // just inside its waypoint tolerance and turns toward the next waypoint.
  map.robotRadiusMeters += options.waypointToleranceMeters + cornerMarginMeters;
  map.robotHeightMeters = std::max(map.robotHeightMeters, 2 * map.robotRadiusMeters);
  const BimWalkabilitySettings capsule{.radius = map.robotRadiusMeters,
                                      .height = map.robotHeightMeters,
                                      .elevationTolerance = map.floorToleranceMeters};
  auto cells = rasterizeBimNavigationMap(geometry, support, options.openDoorIds, map);
  BimCollisionWorld world(geometry, options.openDoorIds, 1);
  SupportedGrid grid(map, std::move(cells), world.walkabilityQueries(), capsule);
  if (grid.containingCell(options.start.position) == noCell ||
      std::abs(options.start.position.z - map.floorMeters) > map.floorToleranceMeters)
    throw std::invalid_argument("Inspection start must lie inside the map on the selected floor elevation");
  const auto start = grid.supportedPoint(options.start.position);
  if (!start)
    throw std::invalid_argument("Inspection start has no verified support or footprint clearance");
  auto tree = grid.fromStart(*start);

  BimInspectionRoute result;
  std::vector<Candidate> candidates;
  std::vector<TargetEvidence> evidence(options.targets.size());
  size_t queryCount = 0;
  const auto addSite = [&](Cell cell, glm::dvec3 position) {
    const bool reachable = cell == noCell || tree.reaches(cell);
    for (const auto heading : candidateHeadings(position, options, cell == noCell)) {
      Candidate candidate{.cell = cell, .pose = {position, heading}};
      ++result.sampledStopCount;
      for (size_t target = 0; target < options.targets.size(); ++target) {
        if (!options.targets[target].lookAt) continue;
        if (++queryCount > maxVisibilityQueries)
          throw std::length_error("Inspection visibility exceeds 500000 queries. Increase candidate spacing or reduce the planning area.");
        const auto observation = visibility(target, candidate.pose);
        evidence[target].observe(observation, reachable);
        if (observation == BimInspectionVisibility::Visible)
          candidate.visibleTargets.push_back(target);
      }
      if (reachable && !candidate.visibleTargets.empty())
        candidates.push_back(std::move(candidate));
    }
  };
  addSite(noCell, *start);

  const auto stride = static_cast<Cell>(std::clamp(std::ceil(options.candidateSpacingMeters / map.resolutionMeters),
      1.0, double(std::max(map.width, map.height))));
  for (Cell top = 0; top < map.height; top += stride) {
    const auto bottom = std::min(top + stride, map.height);
    for (Cell left = 0; left < map.width; left += stride) {
      const auto right = std::min(left + stride, map.width);
      // Take one supported point nearest the centre of each block for both
      // the start's connected region and its disconnected neighbours.
      const glm::dvec2 centre((double(left) + right - 1) * .5, (double(top) + bottom - 1) * .5);
      std::array<Cell, 2> selected{noCell, noCell};
      std::array<double, 2> distance{infinity, infinity};
      for (Cell row = top; row < bottom; ++row) {
        for (Cell column = left; column < right; ++column) {
          const Cell cell = grid.index(column, row);
          if (!grid.free(cell)) continue;
          const size_t group = tree.reaches(cell) ? 0 : 1;
          const auto offset = glm::dvec2(column, row) - centre;
          const auto squared = glm::dot(offset, offset);
          if (squared >= distance[group] || !grid.position(cell) ||
              glm::length(*grid.position(cell) - *start) <= pointToleranceMeters)
            continue;
          selected[group] = cell;
          distance[group] = squared;
        }
      }
      for (const auto cell : selected)
        if (cell != noCell) addSite(cell, *grid.position(cell));
    }
  }

  auto departure = *start;
  Cell departureCell = noCell;
  while (result.stops.size() < options.maxStops) {
    size_t best = candidates.size();
    double bestScore = 0;
    std::vector<glm::dvec3> bestLeg;
    double bestDistance = 0;
    const auto remainingMeters = options.maxTravelMeters - result.travelDistanceMeters;
    std::optional<std::vector<glm::dvec3>> returnLeg;
    for (size_t index = 0; index < candidates.size(); ++index) {
      const auto& candidate = candidates[index];
      const auto goal = candidate.cell;
      double gain = 0;
      for (const auto target : candidate.visibleTargets)
        if (!evidence[target].visited) gain += options.targets[target].weight;
      if (gain <= 0) continue;

      // An inspection at the supplied start is a valid zero-distance first
      // stop. Return there through the original verified start connector.
      std::vector<glm::dvec3> leg;
      if (goal == noCell && departureCell == noCell) {
        leg.push_back(candidate.pose.position);
      } else if (goal == noCell) {
        if (!returnLeg) returnLeg = grid.returnLeg(departure, *start, tree);
        leg = *returnLeg;
      } else if (tree.reaches(goal) &&
                 planarDistance(departure, candidate.pose.position) <= remainingMeters + pointToleranceMeters) {
        leg = grid.buildLeg(departure, candidate.pose.position, goal, tree);
      }
      if (leg.empty() || leg.size() > maxFleetWaypoints - result.waypoints.size()) continue;
      const auto distance = polylineLength(departure, leg);
      if (distance > remainingMeters + pointToleranceMeters) continue;
      const auto score = gain / (1 + options.distancePenaltyPerMetre * distance);
      if (score <= bestScore) continue;
      best = index;
      bestScore = score;
      bestDistance = distance;
      bestLeg = std::move(leg);
    }
    if (best == candidates.size()) break;
    const auto& candidate = candidates[best];
    for (const auto target : candidate.visibleTargets)
      evidence[target].visited = true;
    result.waypoints.insert(result.waypoints.end(), bestLeg.begin(), bestLeg.end());
    result.stops.push_back({result.waypoints.size() - 1, candidate.pose, candidate.visibleTargets, bestDistance});
    result.travelDistanceMeters += bestDistance;
    departure = candidate.pose.position;
    if (departureCell != candidate.cell) {
      departureCell = candidate.cell;
      tree = departureCell == noCell ? grid.fromStart(departure) : grid.fromCell(departureCell);
    }
  }
  for (size_t target = 0; target < options.targets.size(); ++target)
    result.targets.push_back({options.targets[target].entityId, evidence[target].status()});
  return result;
}

} // namespace container::robotics
