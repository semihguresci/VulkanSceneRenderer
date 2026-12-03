#pragma once

#include "Container/robotics/BimNavigationMap.h"
#include "Container/robotics/DifferentialDrive.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace container::robotics {

struct BimInspectionRouteTarget {
  std::string entityId;
  std::optional<glm::dvec3> lookAt;
  double weight{1};
};

enum class BimInspectionVisibility { Visible, Occluded, InsufficientEvidence, OutsideView };
using BimInspectionVisibilityQuery =
    std::function<BimInspectionVisibility(size_t targetIndex, const DrivePose&)>;

struct BimInspectionRouteOptions {
  DrivePose start;
  BimNavigationMapSettings map;
  double candidateSpacingMeters{0.5};
  double maxTravelMeters{20};
  double distancePenaltyPerMetre{0.5};
  size_t maxStops{8};
  double waypointToleranceMeters{0.02};
  std::vector<std::string> openDoorIds;
  std::vector<BimInspectionRouteTarget> targets;
};

enum class BimInspectionRouteTargetStatus {
  Planned, Unreachable, Occluded, InsufficientEvidence, OutsideView, Budget
};

struct BimInspectionRouteTargetResult {
  std::string entityId;
  BimInspectionRouteTargetStatus status{BimInspectionRouteTargetStatus::InsufficientEvidence};
};

struct BimInspectionRouteStop {
  size_t waypointIndex{};
  DrivePose pose;
  std::vector<size_t> coveredTargets;
  double legDistanceMeters{};
};

struct BimInspectionRoute {
  std::vector<glm::dvec3> waypoints;
  std::vector<BimInspectionRouteStop> stops;
  std::vector<BimInspectionRouteTargetResult> targets;
  double travelDistanceMeters{};
  size_t sampledStopCount{};
};

// Plan in the selected REP-103 floor band. The starting pose and grid edges
// require capsule support and clearance. Visit the eligible candidate with
// greatest new target weight / (1 + distance penalty * leg metres), preserving
// candidate order for ties. Evidence is queried even across disconnected floor
// regions, so a target visible there can be distinguished from an occluded one.
[[nodiscard]] BimInspectionRoute planBimInspectionRoute(
    const CookedBimCollision& geometry, std::span<const BimWalkableSurface> support,
    const BimInspectionRouteOptions& options, const BimInspectionVisibilityQuery& visibility);

} // namespace container::robotics
