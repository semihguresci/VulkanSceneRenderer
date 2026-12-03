#include "Container/robotics/BimAssetCache.h"
#include "Container/robotics/BimCollisionWorld.h"
#include "Container/robotics/BimFleetMission.h"
#include "Container/robotics/BimInspectionRoute.h"
#include "Container/robotics/BimInspectionVision.h"
#include "Container/robotics/BimSceneSourceManifest.h"
#include "Container/robotics/CollisionSensorCamera.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <linux/fs.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <stdio.h>
#endif

namespace {

namespace fs = std::filesystem;
namespace robotics = container::robotics;
using Json = nlohmann::json;

constexpr std::string_view usage =
    "Usage: BimRoboticsFleet MODEL.ifc|MODEL.ifcx MISSION.json OUTPUT_DIRECTORY SOURCE_NAMESPACE\n"
    "       BimRoboticsFleet plan-inspection MODEL.ifc|MODEL.ifcx REQUEST.json OUTPUT_DIRECTORY SOURCE_NAMESPACE\n";
constexpr std::string_view scenarioSchema = "container.bim-fleet-mission";
constexpr std::string_view inspectionRequestSchema = "container.bim-inspection-request";
constexpr std::streamoff maxScenarioBytes = 1024 * 1024;
constexpr size_t maxInspectionTargets = 32;
constexpr size_t maxInspectionStops = 32;
constexpr char reportFilename[] = "report.json";
constexpr char recordingFilename[] = "telemetry.json";
constexpr char inspectionMissionFilename[] = "mission.json";
constexpr char inspectionPlanFilename[] = "plan.json";

struct InspectionCamera {
  double heightMeters{};
  robotics::SensorCameraSettings intrinsics;
};

struct InspectionTarget {
  std::string entityId;
  double weight{1};
  double minimumVisibleFraction{0.1};
  double minimumPixelsPerMetre{};
  std::string plannedStatus;
};

struct InspectionRun {
  InspectionCamera camera;
  std::vector<InspectionTarget> targets;
  std::vector<size_t> stopWaypointIndices;
  std::string sourceNamespace;
  Json sceneSource;
  double plannedTravelDistanceMeters{};
};

struct Scenario {
  robotics::BimFleetMissionOptions mission;
  std::optional<double> metersPerRendererUnit;
  std::optional<InspectionRun> inspection;
};

struct InspectionRequest {
  Scenario scenario;
  robotics::BimInspectionRouteOptions options;
  InspectionCamera camera;
  std::vector<InspectionTarget> targets;
};

void checkKeys(const Json& object, std::string_view context, std::initializer_list<std::string_view> required,
               std::initializer_list<std::string_view> optional = {}) {
  if (!object.is_object()) throw std::invalid_argument(std::string(context) + " must be an object");
  for (const auto& entry : object.items()) {
    if (std::ranges::find(required, entry.key()) == required.end() &&
        std::ranges::find(optional, entry.key()) == optional.end())
      throw std::invalid_argument(std::string(context) + ": unknown field " + entry.key());
  }
  for (const auto key : required)
    if (!object.contains(key)) throw std::invalid_argument(std::string(context) + " requires " + std::string(key));
}

uint32_t natural(const Json& value, std::string_view field) {
  if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<int64_t>() < 0) ||
      value.get<uint64_t>() > std::numeric_limits<uint32_t>::max())
    throw std::invalid_argument(std::string(field) + " must be a nonnegative 32-bit integer");
  return value.get<uint32_t>();
}

uint64_t unsignedValue(const Json& value, std::string_view field) {
  if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<int64_t>() < 0))
    throw std::invalid_argument(std::string(field) + " must be a nonnegative integer");
  return value.get<uint64_t>();
}

double real(const Json& value, std::string_view field) {
  if (!value.is_number() || !std::isfinite(value.get<double>()))
    throw std::invalid_argument(std::string(field) + " must be a finite number");
  return value.get<double>();
}

void readReal(const Json& value, const char* field, double& destination) {
  if (const auto entry = value.find(field); entry != value.end()) destination = real(*entry, field);
}

glm::dvec3 point(const Json& value, std::string_view field) {
  if (!value.is_array() || value.size() != 3)
    throw std::invalid_argument(std::string(field) + " must contain three REP-103 coordinates in metres");
  return {real(value[0], field), real(value[1], field), real(value[2], field)};
}

void validateCapsule(const robotics::BimWalkabilitySettings& capsule) {
  if (capsule.radius <= 0 || capsule.height < 2 * capsule.radius || capsule.height > 10)
    throw std::invalid_argument("Robot height must be at least twice the positive radius and at most ten metres");
}

InspectionCamera readInspectionCamera(const Json& value) {
  checkKeys(value, "inspection camera", {"heightMeters", "intrinsics"});
  const auto& input = value.at("intrinsics");
  checkKeys(input, "inspection camera intrinsics", {"width", "height", "fx", "fy", "cx", "cy",
                                                   "nearMeters", "farMeters"});
  InspectionCamera camera;
  camera.heightMeters = real(value.at("heightMeters"), "camera heightMeters");
  if (camera.heightMeters <= 0)
    throw std::invalid_argument("Camera height must be positive");
  auto& lens = camera.intrinsics;
  lens.width = natural(input.at("width"), "camera width");
  lens.height = natural(input.at("height"), "camera height");
  for (const auto& [key, output] : {std::pair{"fx", &lens.fx}, {"fy", &lens.fy}, {"cx", &lens.cx}, {"cy", &lens.cy},
                                    {"nearMeters", &lens.nearMeters}, {"farMeters", &lens.farMeters}})
    *output = real(input.at(key), key);
  robotics::validateCollisionSensorCameraSettings(lens);
  return camera;
}

std::string_view routeTargetReason(std::string_view status) {
  if (status == "planned") return "A reachable stop meets the requested sampled visibility.";
  if (status == "unreachable") return "Only sampled viewpoints outside the start's reachable floor area meet visibility.";
  if (status == "occluded") return "Closer geometry blocks the sampled views below the required visibility.";
  if (status == "insufficient-evidence") return "Target geometry or sightline evidence is insufficient to confirm visibility.";
  if (status == "outside-view") return "Sampled viewpoints fail the calibrated image, range, or density requirements.";
  if (status == "budget") return "The selected stop or travel budget leaves this target uncovered.";
  throw std::invalid_argument("Unrecognized inspection target status");
}

std::vector<InspectionTarget> readInspectionTargets(const Json& value, bool planned) {
  if (!value.is_array() || value.empty() || value.size() > maxInspectionTargets)
    throw std::invalid_argument("Select between one and 32 inspection targets");
  std::set<std::string> ids;
  std::vector<InspectionTarget> targets;
  targets.reserve(value.size());
  for (const auto& row : value) {
    if (planned)
      checkKeys(row, "planned inspection target", {"entityId", "weight", "minimumVisibleFraction",
                                                   "minimumPixelsPerMetre", "plannedStatus"});
    else
      checkKeys(row, "inspection target", {"entityId"}, {"weight", "minimumVisibleFraction", "minimumPixelsPerMetre"});
    InspectionTarget target{.entityId = row.at("entityId").get<std::string>()};
    if (target.entityId.empty() || target.entityId.size() > 2048 || target.entityId.find('\0') != std::string::npos ||
        !ids.insert(target.entityId).second)
      throw std::invalid_argument("Inspection target IDs must be unique nonempty canonical BIM IDs");
    readReal(row, "weight", target.weight);
    readReal(row, "minimumVisibleFraction", target.minimumVisibleFraction);
    readReal(row, "minimumPixelsPerMetre", target.minimumPixelsPerMetre);
    if (target.weight <= 0 || target.weight > 1e6 || target.minimumVisibleFraction <= 0 ||
        target.minimumVisibleFraction > 1 || target.minimumPixelsPerMetre < 0 || target.minimumPixelsPerMetre > 1e6)
      throw std::invalid_argument("Inspection targets require a positive weight, fraction in (0,1], and nonnegative density");
    if (planned) {
      target.plannedStatus = row.at("plannedStatus").get<std::string>();
      (void)routeTargetReason(target.plannedStatus);
    }
    targets.push_back(std::move(target));
  }
  return targets;
}

robotics::BimFleetRobotMission readRobot(const Json& value) {
  checkKeys(value, "robot", {"robotId", "taskId", "initialFeet", "waypoints"},
            {"initialYaw", "maxLinearMetersPerSecond", "maxAngularRadiansPerSecond", "waypointHeadings",
             "robotRadiusMeters", "robotHeightMeters", "floorToleranceMeters", "seed", "alignBeforeMoving"});
  robotics::BimFleetRobotMission robot;
  robot.robotId = value.at("robotId").get<std::string>();
  robot.taskId = value.at("taskId").get<std::string>();
  robot.spawn.position = point(value.at("initialFeet"), "initialFeet");
  readReal(value, "initialYaw", robot.spawn.yaw);
  readReal(value, "maxLinearMetersPerSecond", robot.maxLinearMetersPerSecond);
  readReal(value, "maxAngularRadiansPerSecond", robot.maxAngularRadiansPerSecond);
  readReal(value, "robotRadiusMeters", robot.capsule.radius);
  readReal(value, "robotHeightMeters", robot.capsule.height);
  readReal(value, "floorToleranceMeters", robot.capsule.elevationTolerance);
  validateCapsule(robot.capsule);
  if (value.contains("seed")) robot.seed = unsignedValue(value.at("seed"), "seed");
  if (value.contains("alignBeforeMoving")) robot.alignBeforeMoving = value.at("alignBeforeMoving").get<bool>();
  const auto& waypoints = value.at("waypoints");
  if (!waypoints.is_array() || waypoints.empty())
    throw std::invalid_argument("waypoints must be a nonempty array");
  robot.waypoints.reserve(waypoints.size());
  for (const auto& waypoint : waypoints) robot.waypoints.push_back(point(waypoint, "waypoint"));
  if (const auto headings = value.find("waypointHeadings"); headings != value.end()) {
    if (!headings->is_array() || headings->size() != waypoints.size())
      throw std::invalid_argument("waypointHeadings must contain one nullable yaw per waypoint");
    for (const auto& heading : *headings)
      robot.waypointHeadings.push_back(heading.is_null() ? std::nullopt :
                                        std::optional(real(heading, "waypoint heading")));
  }
  return robot;
}

Json readDocument(const fs::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) throw std::runtime_error("Could not open the fleet mission scenario");
  const auto size = input.tellg();
  if (size <= 0 || size > maxScenarioBytes)
    throw std::invalid_argument("Fleet mission scenario must contain at most 1 MiB of JSON");
  input.seekg(0);
  std::string contents(static_cast<size_t>(size), '\0');
  if (!input.read(contents.data(), static_cast<std::streamsize>(contents.size())) ||
      input.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("Could not read a complete fleet mission scenario");
  if (contents.find('\0') != std::string::npos)
    throw std::invalid_argument("Fleet mission scenario contains a raw NUL byte");

  std::vector<std::set<std::string>> objectKeys;
  return Json::parse(contents, [&](int depth, Json::parse_event_t event, Json& parsed) {
    if (depth > 8) throw std::invalid_argument("Fleet mission scenario JSON nesting exceeds its limit");
    using enum Json::parse_event_t;
    if (event == object_start) objectKeys.emplace_back();
    if (event == object_end) objectKeys.pop_back();
    if (event == key && !objectKeys.back().insert(parsed.get_ref<const std::string&>()).second)
      throw std::invalid_argument("Fleet mission scenario contains a duplicate JSON field");
    return true;
  });
}

void readMissionSettings(const Json& value, Scenario& scenario) {
  auto& mission = scenario.mission;
  if (value.contains("ticksPerSecond")) mission.ticksPerSecond = natural(value.at("ticksPerSecond"), "ticksPerSecond");
  if (value.contains("maxTicks")) mission.maxTicks = natural(value.at("maxTicks"), "maxTicks");
  readReal(value, "waypointToleranceMeters", mission.waypointToleranceMeters);
  if (value.contains("openDoorIds")) mission.openDoorIds = value.at("openDoorIds").get<std::vector<std::string>>();
  if (value.contains("metersPerRendererUnit")) {
    scenario.metersPerRendererUnit = real(value.at("metersPerRendererUnit"), "metersPerRendererUnit");
    if (*scenario.metersPerRendererUnit <= 0)
      throw std::invalid_argument("metersPerRendererUnit must be positive");
  }
}

InspectionRun readInspectionRun(const Json& value, const robotics::BimFleetMissionOptions& mission) {
  checkKeys(value, "inspection mission", {"camera", "targets", "sourceNamespace", "sceneSource",
      "plannedTravelDistanceMeters", "stopWaypointIndices"});
  if (mission.robots.size() != 1)
    throw std::invalid_argument("Inspection capture requires exactly one robot");
  const auto& robot = mission.robots.front();
  InspectionRun inspection;
  inspection.camera = readInspectionCamera(value.at("camera"));
  if (inspection.camera.heightMeters > robot.capsule.height)
    throw std::invalid_argument("Camera height exceeds the robot footprint height");
  inspection.targets = readInspectionTargets(value.at("targets"), true);
  inspection.sourceNamespace = value.at("sourceNamespace").get<std::string>();
  inspection.sceneSource = value.at("sceneSource");
  inspection.plannedTravelDistanceMeters = real(value.at("plannedTravelDistanceMeters"), "plannedTravelDistanceMeters");
  if (inspection.plannedTravelDistanceMeters < 0)
    throw std::invalid_argument("Planned travel distance must be nonnegative");
  const auto& indices = value.at("stopWaypointIndices");
  if (!indices.is_array() || indices.size() > maxInspectionStops)
    throw std::invalid_argument("Inspection missions support at most 32 stops");
  for (const auto& entry : indices) {
    const auto index = natural(entry, "stop waypoint index");
    if (index >= robot.waypointHeadings.size() || !robot.waypointHeadings[index] ||
        (!inspection.stopWaypointIndices.empty() && index <= inspection.stopWaypointIndices.back()))
      throw std::invalid_argument("Inspection stops must identify ordered waypoints with explicit headings");
    inspection.stopWaypointIndices.push_back(index);
  }
  return inspection;
}

Scenario readScenario(const fs::path& path) {
  const auto value = readDocument(path);
  checkKeys(value, "mission", {"schema", "version", "robots"},
            {"ticksPerSecond", "maxTicks", "waypointToleranceMeters", "openDoorIds", "metersPerRendererUnit", "inspection"});
  const auto& schema = value.at("schema");
  if (!schema.is_string() || schema.get_ref<const std::string&>() != scenarioSchema ||
      natural(value.at("version"), "version") != 1)
    throw std::invalid_argument("Unsupported fleet mission schema or version");
  Scenario scenario;
  readMissionSettings(value, scenario);
  auto& mission = scenario.mission;
  const auto& robots = value.at("robots");
  if (!robots.is_array() || robots.empty()) throw std::invalid_argument("robots must be a nonempty array");
  mission.robots.reserve(robots.size());
  for (const auto& robot : robots) mission.robots.push_back(readRobot(robot));
  if (value.contains("inspection")) scenario.inspection = readInspectionRun(value.at("inspection"), mission);
  return scenario;
}

InspectionRequest readInspectionRequest(const fs::path& path) {
  const auto value = readDocument(path);
  checkKeys(value, "inspection request",
      {"schema", "version", "robotId", "taskId", "startFeet", "robotRadiusMeters", "robotHeightMeters",
       "map", "camera", "targets"},
      {"startYaw", "candidateSpacingMeters", "maxTravelMeters", "distancePenaltyPerMetre", "maxStops",
       "openDoorIds", "seed", "ticksPerSecond", "maxTicks", "waypointToleranceMeters",
       "maxLinearMetersPerSecond", "maxAngularRadiansPerSecond", "metersPerRendererUnit"});
  const auto& schema = value.at("schema");
  if (!schema.is_string() || schema.get_ref<const std::string&>() != inspectionRequestSchema ||
      natural(value.at("version"), "version") != 1)
    throw std::invalid_argument("Unsupported inspection request schema or version");

  InspectionRequest request;
  auto& mission = request.scenario.mission;
  mission.maxTicks = 8191;
  mission.waypointToleranceMeters = 0.02;
  readMissionSettings(value, request.scenario);
  auto& robot = mission.robots.emplace_back();
  robot.robotId = value.at("robotId").get<std::string>();
  robot.taskId = value.at("taskId").get<std::string>();
  robot.spawn.position = point(value.at("startFeet"), "startFeet");
  readReal(value, "startYaw", robot.spawn.yaw);
  robot.capsule.radius = real(value.at("robotRadiusMeters"), "robotRadiusMeters");
  robot.capsule.height = real(value.at("robotHeightMeters"), "robotHeightMeters");
  validateCapsule(robot.capsule);
  readReal(value, "maxLinearMetersPerSecond", robot.maxLinearMetersPerSecond);
  readReal(value, "maxAngularRadiansPerSecond", robot.maxAngularRadiansPerSecond);
  robot.alignBeforeMoving = true;
  if (value.contains("seed")) robot.seed = unsignedValue(value.at("seed"), "seed");
  if (robot.robotId.empty() || robot.taskId.empty() || !mission.ticksPerSecond || mission.ticksPerSecond > 10000 ||
      !mission.maxTicks || mission.maxTicks > 8191 || mission.waypointToleranceMeters <= 0 ||
      mission.waypointToleranceMeters > 0.1 || robot.maxLinearMetersPerSecond <= 0 ||
      robot.maxLinearMetersPerSecond > 2 || robot.maxAngularRadiansPerSecond <= 0 ||
      robot.maxAngularRadiansPerSecond > 10)
    throw std::invalid_argument("Set valid robot IDs, fleet timing, speed and waypoint tolerance for inspection");

  auto& options = request.options;
  options.start = robot.spawn;
  options.openDoorIds = mission.openDoorIds;
  options.waypointToleranceMeters = mission.waypointToleranceMeters;
  readReal(value, "candidateSpacingMeters", options.candidateSpacingMeters);
  readReal(value, "maxTravelMeters", options.maxTravelMeters);
  readReal(value, "distancePenaltyPerMetre", options.distancePenaltyPerMetre);
  if (value.contains("maxStops")) options.maxStops = natural(value.at("maxStops"), "maxStops");
  if (!options.maxStops || options.maxStops > maxInspectionStops)
    throw std::invalid_argument("Inspection planning requires a stop budget from one to 32");

  const auto& map = value.at("map");
  checkKeys(map, "inspection map", {"originMeters", "width", "height", "resolutionMeters"}, {"floorToleranceMeters"});
  const auto& origin = map.at("originMeters");
  if (!origin.is_array() || origin.size() != 2)
    throw std::invalid_argument("Inspection map originMeters must contain two REP-103 coordinates");
  options.map.originMeters = {real(origin[0], "map origin x"), real(origin[1], "map origin y")};
  options.map.width = natural(map.at("width"), "map width");
  options.map.height = natural(map.at("height"), "map height");
  options.map.resolutionMeters = real(map.at("resolutionMeters"), "map resolutionMeters");
  readReal(map, "floorToleranceMeters", options.map.floorToleranceMeters);
  options.map.robotRadiusMeters = robot.capsule.radius;
  options.map.robotHeightMeters = robot.capsule.height;
  options.map.floorMeters = robot.spawn.position.z;
  robot.capsule.elevationTolerance = options.map.floorToleranceMeters;

  request.camera = readInspectionCamera(value.at("camera"));
  if (request.camera.heightMeters > robot.capsule.height)
    throw std::invalid_argument("Camera height exceeds the robot footprint height");
  request.targets = readInspectionTargets(value.at("targets"), false);
  return request;
}

std::string_view failureName(robotics::BimWalkabilityFailure failure) {
  using enum robotics::BimWalkabilityFailure;
  switch (failure) {
  case None: return "none";
  case MissingSupport: return "missing-support";
  case UnsupportedSurface: return "unsupported-surface";
  case SteepSurface: return "steep-surface";
  case StepTooHigh: return "step-too-high";
  case DropTooFar: return "drop-too-far";
  case Blocked: return "blocked";
  case WrongElevation: return "wrong-elevation";
  case SampleLimit: return "sample-limit";
  }
  throw std::logic_error("Unknown fleet walkability failure");
}

Json xyz(const glm::dvec3& position) {
  return Json::array({position.x, position.y, position.z});
}

Json cameraJson(const InspectionCamera& camera) {
  const auto& lens = camera.intrinsics;
  return {{"heightMeters", camera.heightMeters},
          {"intrinsics", {{"width", lens.width}, {"height", lens.height},
                          {"fx", lens.fx}, {"fy", lens.fy}, {"cx", lens.cx}, {"cy", lens.cy},
                          {"nearMeters", lens.nearMeters}, {"farMeters", lens.farMeters}}}};
}

std::string_view routeTargetStatus(robotics::BimInspectionRouteTargetStatus status) {
  using enum robotics::BimInspectionRouteTargetStatus;
  switch (status) {
  case Planned: return "planned";
  case Unreachable: return "unreachable";
  case Occluded: return "occluded";
  case InsufficientEvidence: return "insufficient-evidence";
  case OutsideView: return "outside-view";
  case Budget: return "budget";
  }
  throw std::logic_error("Unknown inspection target status");
}

Json inspectionTargetsJson(const std::vector<InspectionTarget>& targets) {
  Json rows = Json::array();
  for (const auto& target : targets)
    rows.push_back({{"entityId", target.entityId}, {"weight", target.weight},
                    {"minimumVisibleFraction", target.minimumVisibleFraction},
                    {"minimumPixelsPerMetre", target.minimumPixelsPerMetre}, {"plannedStatus", target.plannedStatus}});
  return rows;
}

robotics::BimSceneSource sourceEvidence(const robotics::BimPreprocessedAssets& assets) {
  std::vector<container::util::ContentFingerprint> layers;
  layers.reserve(assets.sourceLayers.size());
  for (const auto& layer : assets.sourceLayers) layers.push_back(layer.fingerprint);
  return robotics::makeBimSceneSource(std::move(layers), assets.scene.frame);
}

struct InspectionAssessment {
  robotics::BimInspectionVisibility visibility;
  double visibleFraction{};
};

InspectionAssessment assessTarget(const robotics::BimInspectionTargetGeometry& geometry, const InspectionTarget& target,
                                  const robotics::CameraPlacementCandidate& camera, const robotics::LidarCast& cast) {
  using enum robotics::BimInspectionVisibility;
  using Sample = robotics::CameraLayoutSampleState;
  if (geometry.samples.empty()) return {InsufficientEvidence};
  const auto evidence = robotics::evaluateCameraLayoutRaycastSurface(
      camera, geometry.samples, target.entityId, target.minimumPixelsPerMetre, cast);
  const auto visible = std::ranges::count(evidence.samples, Sample::Covered);
  const auto unknown = std::ranges::count_if(evidence.samples, [](Sample sample) {
    return sample == Sample::Unknown || sample == Sample::Disagrees;
  });
  const auto ratio = double(visible) / double(geometry.samples.size());
  if (ratio >= target.minimumVisibleFraction) return {Visible, ratio};
  if (double(visible + unknown) / double(geometry.samples.size()) >= target.minimumVisibleFraction)
    return {InsufficientEvidence, ratio};
  if (std::ranges::find(evidence.samples, Sample::Occluded) != evidence.samples.end())
    return {Occluded, ratio};
  return {OutsideView, ratio};
}

std::vector<robotics::BimInspectionTargetGeometry> targetGeometry(
    const robotics::CookedBimCollision& optical, const std::vector<InspectionTarget>& targets) {
  std::vector<robotics::BimInspectionTargetGeometry> result;
  result.reserve(targets.size());
  for (const auto& target : targets)
    result.push_back(robotics::inspectBimTargetGeometry(optical, target.entityId));
  return result;
}

robotics::BimCollisionWorld inspectionOptics(const robotics::BimPreprocessedAssets& assets,
                                             std::span<const std::string> openDoorIds) {
  auto geometry = robotics::cookBimInspectionOpticalGeometry(assets.renderModel, assets.scene);
  std::set<std::string_view, std::less<>> opticalDoors;
  for (const auto& collider : geometry.colliders) {
    if (collider.kind == robotics::BimColliderKind::DoorMesh) opticalDoors.insert(collider.entityId);
  }
  std::vector<std::string> openOpticalDoors;
  for (const auto& id : openDoorIds) {
    if (opticalDoors.contains(id)) openOpticalDoors.push_back(id);
  }
  return robotics::BimCollisionWorld(std::move(geometry), openOpticalDoors, 1);
}

Json opticalDiagnostics(const robotics::CookedBimCollision& geometry) {
  std::map<std::string, size_t, std::less<>> counts;
  for (const auto& diagnostic : geometry.diagnostics) ++counts[diagnostic.code];
  return counts;
}

Json fleetInspectionMissionJson(const InspectionRequest& request, const robotics::BimInspectionRoute& route,
                                std::string_view sourceNamespace, const Json& source) {
  const auto& mission = request.scenario.mission;
  const auto& robot = mission.robots.front();
  Json waypoints = Json::array();
  for (const auto& waypoint : route.waypoints) waypoints.push_back(xyz(waypoint));
  if (waypoints.empty()) waypoints.push_back(xyz(robot.spawn.position));
  Json headings = Json::array();
  for (size_t index = 0; index < waypoints.size(); ++index) headings.push_back(nullptr);
  Json stopIndices = Json::array();
  for (const auto& stop : route.stops) {
    headings.at(stop.waypointIndex) = stop.pose.yaw;
    stopIndices.push_back(stop.waypointIndex);
  }
  Json result{{"schema", scenarioSchema}, {"version", 1}, {"ticksPerSecond", mission.ticksPerSecond},
      {"maxTicks", mission.maxTicks}, {"waypointToleranceMeters", mission.waypointToleranceMeters},
      {"openDoorIds", mission.openDoorIds},
      {"robots", Json::array({{{"robotId", robot.robotId}, {"taskId", robot.taskId},
        {"initialFeet", xyz(robot.spawn.position)}, {"initialYaw", robot.spawn.yaw},
        {"robotRadiusMeters", robot.capsule.radius}, {"robotHeightMeters", robot.capsule.height},
        {"floorToleranceMeters", robot.capsule.elevationTolerance},
        {"seed", robot.seed}, {"alignBeforeMoving", robot.alignBeforeMoving},
        {"maxLinearMetersPerSecond", robot.maxLinearMetersPerSecond},
        {"maxAngularRadiansPerSecond", robot.maxAngularRadiansPerSecond},
        {"waypoints", std::move(waypoints)}, {"waypointHeadings", std::move(headings)}}})},
      {"inspection", {{"camera", cameraJson(request.camera)}, {"targets", inspectionTargetsJson(request.targets)},
        {"sourceNamespace", sourceNamespace}, {"sceneSource", source}, {"plannedTravelDistanceMeters", route.travelDistanceMeters},
        {"stopWaypointIndices", std::move(stopIndices)}}}};
  if (request.scenario.metersPerRendererUnit)
    result["metersPerRendererUnit"] = *request.scenario.metersPerRendererUnit;
  return result;
}

Json inspectionPlanJson(const InspectionRequest& request, const robotics::BimInspectionRoute& route,
                        std::string_view sourceNamespace, const Json& source, const Json& diagnostics) {
  Json stops = Json::array(), waypoints = Json::array(), targets = Json::array();
  for (const auto& waypoint : route.waypoints) waypoints.push_back(xyz(waypoint));
  for (const auto& stop : route.stops) {
    Json covered = Json::array();
    for (const auto index : stop.coveredTargets) covered.push_back(request.targets.at(index).entityId);
    stops.push_back({{"waypointIndex", stop.waypointIndex}, {"feet", xyz(stop.pose.position)},
                     {"headingRadians", stop.pose.yaw}, {"targetEntityIds", std::move(covered)},
                     {"legDistanceMeters", stop.legDistanceMeters}});
  }
  for (const auto& target : request.targets)
    targets.push_back({{"entityId", target.entityId}, {"status", target.plannedStatus},
                       {"reason", routeTargetReason(target.plannedStatus)}, {"weight", target.weight},
                       {"minimumVisibleFraction", target.minimumVisibleFraction},
                       {"minimumPixelsPerMetre", target.minimumPixelsPerMetre}});
  return {{"schema", "container.bim-inspection-plan"}, {"version", 1}, {"coordinateConvention", "ROS REP-103"},
          {"sourceNamespace", sourceNamespace}, {"sceneSource", source}, {"camera", cameraJson(request.camera)},
          {"opticalDiagnostics", diagnostics},
          {"tradeoffs", {{"candidateSpacingMeters", request.options.candidateSpacingMeters},
                        {"maxTravelMeters", request.options.maxTravelMeters}, {"maxStops", request.options.maxStops},
                        {"distancePenaltyPerMetre", request.options.distancePenaltyPerMetre}}},
          {"travelDistanceMeters", route.travelDistanceMeters}, {"sampledStopCount", route.sampledStopCount},
          {"startFeet", xyz(request.options.start.position)}, {"waypoints", std::move(waypoints)},
          {"stops", std::move(stops)}, {"targets", std::move(targets)}};
}

Json reportJson(const robotics::BimFleetMissionResult& result, const robotics::BimFleetMissionOptions& options,
                bool inspection) {
  Json robots = Json::array();
  for (const auto& robot : result.robots) {
    Json arrivals = Json::array();
    for (const auto& arrival : robot.arrivals) {
      arrivals.push_back({{"waypointIndex", arrival.waypointIndex}, {"tick", arrival.tick},
                          {"position", xyz(arrival.position)}});
      if (inspection) arrivals.back()["yaw"] = arrival.yaw;
    }
    robots.push_back({{"robotId", robot.robotId}, {"taskId", robot.taskId},
                      {"finalPose", {{"position", xyz(robot.finalPose.position)}, {"yaw", robot.finalPose.yaw}}},
                      {"completionTick", robot.completionTick ? Json(*robot.completionTick) : Json(nullptr)},
                      {"arrivals", std::move(arrivals)}, {"blockedTicks", robot.blockedTicks},
                      {"lastObstruction", failureName(robot.lastObstruction)}, {"blockingEntityId", robot.blockingEntityId}});
  }
  return {{"schema", "container.bim-fleet-report"}, {"version", 1}, {"coordinateConvention", "ROS REP-103"},
          {"sourceNamespace", result.recording.sourceNamespace}, {"sceneSource", robotics::bimSceneSourceJson(result.recording.sceneSource)},
          {"clockId", result.recording.clockId}, {"ticksPerSecond", options.ticksPerSecond}, {"ticks", result.ticks},
          {"waypointToleranceMeters", options.waypointToleranceMeters}, {"completed", result.completed}, {"robots", std::move(robots)}};
}

class StagedOutput {
public:
  explicit StagedOutput(const fs::path& parent) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
      const auto candidate = parent / (".bim-fleet-staging-" + std::to_string(stamp) + "-" + std::to_string(attempt));
      std::error_code error;
      if (fs::create_directory(candidate, error)) {
        path = candidate;
        return;
      }
      if (error && error != std::errc::file_exists)
        throw fs::filesystem_error("Could not create the fleet output staging directory", candidate, error);
    }
    throw std::runtime_error("Could not create a unique fleet output staging directory");
  }

  ~StagedOutput() {
    if (path.empty()) return;
    std::error_code ignored;
    for (const auto& file : files) fs::remove(file, ignored);
    fs::remove(path, ignored);
  }

  StagedOutput(const StagedOutput&) = delete;
  StagedOutput& operator=(const StagedOutput&) = delete;

  void write(std::string_view filename, std::string_view contents) {
    const auto& file = files.emplace_back(path / filename);
    container::util::writeFileAtomically(file, contents, container::util::AtomicFilePublication::CreateNew);
  }

  void publish(const fs::path& destination) {
    std::error_code error;
#ifdef _WIN32
    if (!MoveFileExW(path.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH))
      error = {static_cast<int>(GetLastError()), std::system_category()};
#elif defined(__linux__) && defined(SYS_renameat2)
    if (::syscall(SYS_renameat2, AT_FDCWD, path.c_str(), AT_FDCWD, destination.c_str(), RENAME_NOREPLACE) != 0)
      error = {errno, std::generic_category()};
#elif defined(__APPLE__)
    if (::renamex_np(path.c_str(), destination.c_str(), RENAME_EXCL) != 0)
      error = {errno, std::generic_category()};
#else
    error = std::make_error_code(std::errc::operation_not_supported);
#endif
    if (error)
      throw fs::filesystem_error("Could not atomically publish the fresh fleet output directory", destination, error);
    path.clear();
  }

private:
  fs::path path;
  std::vector<fs::path> files;
};

template<class Scalar>
std::string littleEndianPlane(std::span<const Scalar> values) {
  std::string result(values.size() * sizeof(uint32_t), '\0');
  for (size_t index = 0; index < values.size(); ++index) {
    const auto bits = std::bit_cast<uint32_t>(values[index]);
    for (unsigned byte = 0; byte < sizeof(bits); ++byte)
      result[index * sizeof(bits) + byte] = static_cast<char>((bits >> (byte * 8)) & 0xff);
  }
  return result;
}

Json inspectionReport(const InspectionRun& inspection, const robotics::BimPreprocessedAssets& assets,
                      const robotics::BimFleetMissionOptions& mission, const robotics::BimFleetRobotResult& robot,
                      StagedOutput& output) {
  const auto optics = inspectionOptics(assets, mission.openDoorIds);
  const auto geometry = targetGeometry(optics.geometry(), inspection.targets);
  std::map<std::string, uint32_t, std::less<>> labels;
  for (const auto& collider : optics.geometry().colliders) labels.try_emplace(collider.entityId);
  Json labelRows = Json::array();
  uint32_t nextLabel = 1;
  for (auto& [entityId, label] : labels) {
    label = nextLabel++;
    labelRows.push_back({{"entityId", entityId}, {"instanceId", label}});
  }
  const auto lookup = [&](std::string_view entityId) -> uint32_t {
    const auto found = labels.find(entityId);
    return found == labels.end() ? 0u : found->second;
  };
  const auto cast = optics.lidarRaycasts();
  std::vector<bool> achieved(inspection.targets.size());
  Json captures = Json::array();
  const auto& camera = inspection.camera;
  for (const auto& arrival : robot.arrivals) {
    if (!std::ranges::binary_search(inspection.stopWaypointIndices, arrival.waypointIndex)) continue;
    auto placement = robotics::makeBimInspectionCamera({arrival.position, arrival.yaw}, camera.heightMeters, camera.intrinsics);
    const uint64_t timeNs = arrival.tick * 1'000'000'000 / mission.ticksPerSecond;
    placement.frame.tick = arrival.tick;
    placement.frame.seconds = double(arrival.tick) / mission.ticksPerSecond;
    const auto image = robotics::captureCollisionSensorCamera(camera.intrinsics, placement.frame, cast, {}, lookup);
    std::vector<uint32_t> histogram(labels.size() + 1);
    for (const auto id : image.instanceIds) ++histogram.at(id);
    Json observations = Json::array();
    for (size_t index = 0; index < inspection.targets.size(); ++index) {
      const auto& target = inspection.targets[index];
      const auto assessment = assessTarget(geometry[index], target, placement, cast);
      const auto label = lookup(target.entityId);
      const uint32_t pixels = label ? histogram[label] : 0u;
      const bool observed = pixels > 0 && assessment.visibility == robotics::BimInspectionVisibility::Visible;
      if (observed) achieved[index] = true;
      observations.push_back({{"entityId", target.entityId}, {"instanceId", label}, {"pixelCount", pixels},
                              {"sampledVisibleFraction", assessment.visibleFraction}, {"achieved", observed}});
    }
    Json worldFromCamera = Json::array();
    for (int column = 0; column < 4; ++column)
      for (int row = 0; row < 4; ++row) worldFromCamera.push_back(placement.frame.worldFromCamera[column][row]);
    const auto prefix = "stop-" + std::to_string(captures.size() + 1);
    const auto ids = prefix + ".ids.u32le";
    const auto depth = prefix + ".depth.f32le";
    const auto rgb = prefix + ".rgb.ppm";
    output.write(ids, littleEndianPlane<uint32_t>(image.instanceIds));
    output.write(depth, littleEndianPlane<float>(image.depth32fc1));
    std::string ppm = "P6\n" + std::to_string(camera.intrinsics.width) + " " +
        std::to_string(camera.intrinsics.height) + "\n255\n";
    ppm.append(reinterpret_cast<const char*>(image.rgb8.data()), image.rgb8.size());
    output.write(rgb, ppm);
    captures.push_back({{"waypointIndex", arrival.waypointIndex}, {"tick", arrival.tick}, {"timeNs", timeNs},
        {"feet", xyz(arrival.position)}, {"headingRadians", arrival.yaw}, {"worldFromCamera", std::move(worldFromCamera)},
        {"instanceIds", ids}, {"depth", depth}, {"rgb", rgb}, {"targets", std::move(observations)}});
  }
  Json outcomes = Json::array();
  for (size_t index = 0; index < inspection.targets.size(); ++index) {
    const auto& target = inspection.targets[index];
    const bool seen = achieved[index];
    const auto reason = seen ? "A committed camera pose met sampled visibility and recorded target ID pixels." :
        target.plannedStatus == "planned" ? "No recorded stop met sampled visibility and captured target ID evidence." :
        routeTargetReason(target.plannedStatus);
    outcomes.push_back({{"entityId", target.entityId}, {"plannedStatus", target.plannedStatus},
                        {"achieved", seen}, {"reason", reason}});
  }
  return {{"plannedTravelDistanceMeters", inspection.plannedTravelDistanceMeters},
          {"achievedTravelDistanceMeters", robot.travelDistanceMeters}, {"camera", cameraJson(camera)},
          {"cameraBackend", "bim-optical-mesh-raycast"}, {"instanceLabels", std::move(labelRows)},
          {"opticalDiagnostics", opticalDiagnostics(optics.geometry())},
          {"targets", std::move(outcomes)}, {"captures", std::move(captures)}};
}

void planInspection(const fs::path& model, const fs::path& requestPath, const fs::path& destination,
                    const std::string& sourceNamespace) {
  auto request = readInspectionRequest(requestPath);
  const auto assets = robotics::loadBimPreprocessedAssets(model, {},
      {.scene = {.sourceNamespace = sourceNamespace, .metersPerRendererUnit = request.scenario.metersPerRendererUnit}});
  if (!assets.scene.frame.metersPerRendererUnit)
    throw std::invalid_argument("Inspection planning requires known metric units. Supply metersPerRendererUnit if needed");
  const auto source = robotics::bimSceneSourceJson(sourceEvidence(assets));
  const auto optics = inspectionOptics(assets, request.options.openDoorIds);
  const auto geometry = targetGeometry(optics.geometry(), request.targets);
  for (size_t index = 0; index < request.targets.size(); ++index) {
    const auto& target = request.targets[index];
    request.options.targets.push_back({target.entityId, geometry[index].lookAt, target.weight});
  }
  const auto cast = optics.lidarRaycasts();
  const auto route = robotics::planBimInspectionRoute(assets.collision, assets.walkableSurfaces, request.options,
      [&](size_t index, const robotics::DrivePose& pose) {
        const auto candidate = robotics::makeBimInspectionCamera(pose, request.camera.heightMeters, request.camera.intrinsics);
        return assessTarget(geometry.at(index), request.targets.at(index), candidate, cast).visibility;
      });
  for (auto& target : request.targets) {
    const auto matched = std::ranges::find(route.targets, target.entityId, &robotics::BimInspectionRouteTargetResult::entityId);
    if (matched == route.targets.end()) throw std::logic_error("The planner returned no outcome for an inspection target");
    target.plannedStatus = routeTargetStatus(matched->status);
  }
  StagedOutput output(destination.parent_path());
  output.write(inspectionMissionFilename, fleetInspectionMissionJson(request, route, sourceNamespace, source).dump(2) + '\n');
  output.write(inspectionPlanFilename,
               inspectionPlanJson(request, route, sourceNamespace, source, opticalDiagnostics(optics.geometry())).dump(2) + '\n');
  output.publish(destination);
  std::cout << "Planned " << route.stops.size() << " inspection stops over "
            << route.travelDistanceMeters << " metres\n";
}

template<class Char>
int run(int count, Char** args) {
  if (count == 2 && fs::path(args[1]) == "--help") {
    std::cout << usage;
    return 0;
  }
  const bool plan = count == 6 && fs::path(args[1]) == "plan-inspection";
  if (!plan && count != 5) {
    std::cerr << usage;
    return 1;
  }
  try {
    const int offset = plan ? 1 : 0;
    const fs::path model(args[1 + offset]), missionFile(args[2 + offset]);
    auto destination = fs::absolute(fs::path(args[3 + offset]));
    if (!destination.has_filename() && destination.has_relative_path()) destination = destination.parent_path();
    if (fs::exists(fs::symlink_status(destination)))
      throw std::invalid_argument("Output must be a fresh directory");
    if (!fs::is_directory(destination.parent_path()))
      throw std::invalid_argument("The parent of the output directory must already exist");
    const auto sourceNamespace = container::util::pathToUtf8(fs::path(args[4 + offset]));
    if (plan) {
      planInspection(model, missionFile, destination, sourceNamespace);
      return 0;
    }
    const auto scenario = readScenario(missionFile);
    auto assets = robotics::loadBimPreprocessedAssets(model, {},
        {.scene = {.sourceNamespace = sourceNamespace, .metersPerRendererUnit = scenario.metersPerRendererUnit}});
    if (!assets.scene.frame.metersPerRendererUnit)
      throw std::invalid_argument("Fleet missions require known metric units. Supply metersPerRendererUnit if needed");
    auto source = sourceEvidence(assets);
    if (scenario.inspection && (scenario.inspection->sourceNamespace != sourceNamespace ||
        scenario.inspection->sceneSource != robotics::bimSceneSourceJson(source)))
      throw std::invalid_argument("The inspection mission refers to a different BIM source revision or namespace");
    const auto result = robotics::runBimFleetMission(
        std::move(assets.collision), sourceNamespace, std::move(source), scenario.mission);
    auto report = reportJson(result, scenario.mission, scenario.inspection.has_value());
    const auto recording = robotics::serializeTwinRecording(result.recording);
    StagedOutput output(destination.parent_path());
    if (scenario.inspection)
      report["inspection"] = inspectionReport(*scenario.inspection, assets, scenario.mission, result.robots.front(), output);
    output.write(reportFilename, report.dump(2) + '\n');
    output.write(recordingFilename, recording);
    output.publish(destination);
    std::cout << (result.completed ? "Fleet mission completed" : "Fleet mission timed out")
              << " after " << result.ticks << " ticks\n";
    return result.completed ? 0 : 2;
  } catch (const std::exception& error) {
    std::cerr << "BimRoboticsFleet: " << error.what() << '\n';
    return 1;
  }
}

} // namespace

#ifdef _WIN32
int wmain(int count, wchar_t** args) { return run(count, args); }
#else
int main(int count, char** args) { return run(count, args); }
#endif
