#include <Container/ContainerCore.h>
#include <Container/robotics/DifferentialDrive.h>
#include <Container/robotics/SimClock.h>
#include <Container/utility/ContentFingerprint.h>
#include <Container/utility/ReviewProject.h>
#include <Container/utility/ReviewObjectSession.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

container::Version runtimeVersion(const container::ContainerCore& core) noexcept;

namespace {

void reviewCamera() {
  using namespace container::util;
  const std::filesystem::path directory = "cpu-sdk-data";
  const auto projectFile = directory / "inspection.vsrproject";
  // Persist the native glTF edit first. This example changes a camera in a
  // self-contained fixture and leaves the original source untouched.
  const auto original = directory / "inspection.gltf";
  const auto edited = directory / "raised-camera.gltf";
  const auto originalBytes = FingerprintFileContent(original);
  auto scene = nlohmann::json::parse(std::ifstream(original));
  scene.at("nodes").at(0).at("translation").at(1) = 2.25;
  {
    std::ofstream output(edited, std::ios::binary);
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output << scene.dump(2) << '\n';
    output.close();
  }
  ReviewProject project;
  project.sources.push_back({.key = "inspection", .path = edited.filename(),
      .fingerprint = FingerprintFileContent(edited), .gltfScene = 0});
  project.selection = ReviewProjectSelection{.sourceKey = "inspection",
      .fingerprint = ReviewProjectSourceRevision(project.sources.front()), .gltfSourceNode = 0, .gltfScene = 0};

  ReviewObjectSession objects;
  const auto note = objects.apply({.operation = ReviewObjectOperation::Create,
      .expectedRevision = objects.revision(),
      .node = {.name = "Camera review", .kind = ReviewSceneNodeKind::Note, .text = "Check overhead clearance"}});
  if (note.outcome != ReviewObjectOutcome::Applied || !objects.dirty())
    throw std::runtime_error("The review note was not committed");
  project.sceneObjects = objects.document();
  ContentFingerprint saved;
  SaveReviewProject(projectFile, project, &saved);
  objects.markSaved();
  const auto report = ValidateReviewProjectFile(projectFile, true);
  if (!report.manifestValid() || report.checks.size() != 1 ||
      report.checks.front().status != ReviewProjectLocalStatus::Identical)
    throw std::runtime_error("The project or its native file failed validation");
  const auto loaded = LoadReviewProject(projectFile);
  if (objects.dirty() || loaded.sceneObjects != objects.document())
    throw std::runtime_error("The review note did not round-trip");
  if (loaded.sources.size() != 1 || loaded.selection != project.selection ||
      InspectReviewProjectSource(loaded.sources.front()).status != ReviewProjectSourceStatus::Identical)
    throw std::runtime_error("The saved camera selection or source revision changed");
  const auto reopened = nlohmann::json::parse(std::ifstream(loaded.sources.front().path));
  if (reopened.at("nodes").at(0).at("translation").at(1) != 2.25 || FingerprintFileContent(original) != originalBytes)
    throw std::runtime_error("The native camera edit did not round-trip independently");

  // An invalid edit must leave the last successful save intact.
  project.sources.front().importScale = 0;
  try {
    SaveReviewProject(projectFile, project);
    throw std::runtime_error("An invalid import scale was accepted");
  } catch (const std::invalid_argument&) {
    if (FingerprintFileContent(projectFile) != saved)
      throw std::runtime_error("The rejected edit changed the project file");
  }
  std::cout << "Reopened the selected camera and rejected an invalid edit.\n";
}

void driveOneMetre() {
  using namespace container::robotics;
  SimClock clock(4);
  const DifferentialDriveSettings settings;
  const auto rates = differentialWheelRates(settings, {.linear = 1.0});
  DrivePose pose;
  clock.advance(std::chrono::seconds(1), [&](std::uint64_t, double seconds) {
    const double leftMetres = rates.left * settings.wheelRadius * seconds;
    const double rightMetres = rates.right * settings.wheelRadius * seconds;
    pose = integrateWheelTravel(pose, settings.trackWidth, {leftMetres, rightMetres});
  });
  if (clock.tick() != 4 || std::abs(pose.position.x - 1.0) > 1e-9)
    throw std::runtime_error("Unexpected simulated travel");
  std::cout << "Drove " << pose.position.x << " m in " << clock.tick() << " ticks.\n";
}

} // namespace

int main() try {
  const auto version = runtimeVersion(container::ContainerCore{});
  constexpr auto expected = container::kLibraryVersion;
  if (version.major != expected.major || version.minor != expected.minor || version.patch != expected.patch)
    throw std::runtime_error("Version mismatch between translation units");
  std::cout << version.major << '.' << version.minor << '.' << version.patch << '\n';
  reviewCamera();
  driveOneMetre();
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
