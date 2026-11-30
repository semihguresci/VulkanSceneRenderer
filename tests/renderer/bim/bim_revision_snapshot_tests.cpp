#include "Container/renderer/bim/BimRevisionSnapshot.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>

#ifndef CONTAINER_SOURCE_DIR
#define CONTAINER_SOURCE_DIR "."
#endif

namespace {
using container::renderer::BimModelCompareChangeKind;
using container::renderer::BimModelCompareElement;
using container::renderer::BimModelCompareResult;
using container::renderer::BimRevisionSnapshot;
using container::renderer::LoadBimRevisionSnapshot;
using container::util::FingerprintFileContent;

const auto kFixtureDirectory = std::filesystem::path(CONTAINER_SOURCE_DIR) / "tests/fixtures/bim";
const auto kBefore = kFixtureDirectory / "revision-before-millimetres.ifc";
const auto kAfter = kFixtureDirectory / "revision-after-metres.ifc";
constexpr std::string_view kApertureWall = "3000000000000000000027";
constexpr std::string_view kMovedWall = "3000000000000000000047";
constexpr std::string_view kPropertyWall = "3000000000000000000067";
constexpr std::string_view kReordered = "3000000000000000000087";

BimRevisionSnapshot load(const std::filesystem::path& path) {
  return LoadBimRevisionSnapshot(path, FingerprintFileContent(path));
}

const BimModelCompareElement& element(const BimRevisionSnapshot& snapshot, std::string_view guid) {
  const auto found = std::ranges::find(snapshot.elements, guid, &BimModelCompareElement::guid);
  if (found == snapshot.elements.end())
    throw std::runtime_error("Expected IFC product missing from snapshot");
  return *found;
}

bool hasChange(const BimModelCompareResult& result, std::string_view guid,
               BimModelCompareChangeKind kind) {
  return std::ranges::any_of(result.changes, [&](const auto& change) {
    return change.identity == guid && change.kind == kind;
  });
}

class ScopedIfcSource {
public:
  explicit ScopedIfcSource(std::string_view step)
      : path(std::filesystem::temp_directory_path() / ("vsr-ifc-revision-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".ifc")) {
    std::ofstream output(path, std::ios::binary);
    output << step;
    if (!output)
      throw std::runtime_error("Cannot write derived IFC test fixture");
  }
  ~ScopedIfcSource() {
    std::error_code error;
    std::filesystem::remove(path, error);
  }
  ScopedIfcSource(const ScopedIfcSource&) = delete;
  ScopedIfcSource& operator=(const ScopedIfcSource&) = delete;

  const std::filesystem::path path;
};

std::string mappedFixture(std::string_view scale) {
  std::ifstream input(kBefore, std::ios::binary);
  std::string step(std::istreambuf_iterator<char>{input}, {});
  const auto context = step.find("3,1.E-5,#7,$)");
  const auto end = step.rfind("ENDSEC;");
  if (context == std::string::npos || end == std::string::npos)
    throw std::runtime_error("IFC fixture anchors are missing");
  std::string mapping = R"(#91=IFCSIUNIT(*,.LENGTHUNIT.,$,.METRE.);
#92=IFCPROJECTEDCRS('EPSG:25832',$,$,$,$,$,#91);
#94=IFCCARTESIANPOINT((2000.,3000.,4000.));
#95=IFCAXIS2PLACEMENT3D(#94,#5,#6);
#93=IFCMAPCONVERSION(#9,#92,100000.,200000.,30.,0.,1.,)";
  mapping += scale;
  mapping += ");\n";
  step.insert(end, mapping);
  step.replace(context, std::string_view("3,1.E-5,#7,$)").size(), "3,1.E-5,#95,$)");
  return step;
}

TEST(BimRevisionSnapshot, NativeIfcRevisionClassifiesIndependentFindings) {
  const auto before = load(kBefore);
  const auto after = load(kAfter);
  ASSERT_EQ(element(before, kApertureWall).sourceId, "#27");
  ASSERT_TRUE(element(before, kApertureWall).shapeAvailable);
  ASSERT_TRUE(element(after, kApertureWall).shapeAvailable);
  EXPECT_GT(element(after, kApertureWall).triangles.size(), element(before, kApertureWall).triangles.size());
  const auto result = container::renderer::compareBimModels(before.elements, after.elements,
      {.propertySet = "Pset_WallCommon", .allowSourceIdFallback = false, .reportUnavailableGeometry = true});
  using Kind = BimModelCompareChangeKind;
  EXPECT_TRUE(hasChange(result, kApertureWall, Kind::ChangedShape));
  EXPECT_FALSE(hasChange(result, kApertureWall, Kind::ChangedPlacement));
  EXPECT_FALSE(hasChange(result, kApertureWall, Kind::ChangedBounds));
  EXPECT_TRUE(hasChange(result, kMovedWall, Kind::ChangedPlacement));
  EXPECT_FALSE(hasChange(result, kMovedWall, Kind::ChangedShape));
  EXPECT_TRUE(hasChange(result, kPropertyWall, Kind::ChangedProperty));
  EXPECT_FALSE(hasChange(result, kPropertyWall, Kind::ChangedPlacement));
  EXPECT_FALSE(hasChange(result, kPropertyWall, Kind::ChangedShape));
  EXPECT_FALSE(std::ranges::any_of(result.changes, [](const auto& change) { return change.identity == kReordered; }));
  ASSERT_TRUE(element(after, kMovedWall).placementMeters);
  EXPECT_NEAR((*element(after, kMovedWall).placementMeters)[3].x, 7.25, 1e-10);
}

TEST(BimRevisionSnapshot, RequiresExactBytesAndHonorsCancellation) {
  auto fingerprint = FingerprintFileContent(kBefore);
  fingerprint.digest[0] = fingerprint.digest[0] == 'a' ? 'b' : 'a';
  EXPECT_THROW((void)LoadBimRevisionSnapshot(kBefore, fingerprint), std::runtime_error);
  std::stop_source cancel;
  cancel.request_stop();
  EXPECT_THROW((void)LoadBimRevisionSnapshot(kBefore, fingerprint, cancel.get_token()),
               container::util::ModelImportCancelled);
}

TEST(BimRevisionSnapshot, RenumberingStoreyReferencesDoesNotChangeNamedProperties) {
  std::ifstream input(kBefore, std::ios::binary);
  std::string variant(std::istreambuf_iterator<char>{input}, {});
  constexpr std::string_view oldReference = "#14", newReference = "#114";
  unsigned replacements = 0;
  for (size_t position = variant.find(oldReference); position != std::string::npos;
       position = variant.find(oldReference, position + newReference.size())) {
    variant.replace(position, oldReference.size(), newReference);
    ++replacements;
  }
  ASSERT_GE(replacements, 2u);
  const ScopedIfcSource source(variant);
  const auto original = load(kBefore), renumbered = load(source.path);
  const auto result = container::renderer::compareBimModels(original.elements, renumbered.elements,
      {.allowSourceIdFallback = false, .reportUnavailableGeometry = true});
  EXPECT_TRUE(result.changes.empty());
}

TEST(BimRevisionSnapshot, MapRotationWcsAndTargetLengthAreAppliedInMetres) {
  const ScopedIfcSource source(mappedFixture("0.001"));
  const auto snapshot = load(source.path);
  EXPECT_EQ(snapshot.coordinateReference, "EPSG:25832");
  const auto& wall = element(snapshot, kMovedWall);
  ASSERT_TRUE(wall.placementMeters);
  ASSERT_TRUE(wall.shapeAvailable);
  const auto common = (*wall.placementMeters)[3];
  EXPECT_NEAR(common.x, 100003.0, 1e-8);
  EXPECT_NEAR(common.y, 26.0, 1e-8);
  EXPECT_NEAR(common.z, -200004.0, 1e-8);
  const auto project = snapshot.projectMetersFromCommonWorld * common;
  EXPECT_NEAR(project.x, 6.0, 1e-8);
  EXPECT_NEAR(project.y, 0.0, 1e-8);
  EXPECT_NEAR(project.z, 0.0, 1e-8);
}

TEST(BimRevisionSnapshot, RejectsUnqualifiedMapScale) {
  const ScopedIfcSource source(mappedFixture("1."));
  EXPECT_THROW((void)load(source.path), std::runtime_error);
}

} // namespace
