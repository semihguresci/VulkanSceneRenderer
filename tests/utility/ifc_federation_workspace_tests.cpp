#include "Container/utility/IfcFederationWorkspace.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <gtest/gtest.h>

#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace container::util {
namespace {

namespace fs = std::filesystem;

constexpr IfcFederationMatrix kIdentity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
constexpr IfcFederationMatrix kSurveyPlacement{
    0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 500000.000031, 3.250004, 190000.00871, 1};
constexpr std::string_view kGuid = "0gZ$YUCtW2OfOO$UlM7D0h";
constexpr std::string_view kFirstRevision = "IFC architecture revision A";
constexpr std::string_view kSecondRevision = "IFC services model revision";
constexpr std::string_view kRevisedServices = "IFC services model amended_";
static_assert(kSecondRevision.size() == kRevisedServices.size());

[[nodiscard]] std::string ReadText(const fs::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

class IfcFederationWorkspaceTests : public testing::Test {
 protected:
  void SetUp() override {
    fixture_ = fs::temp_directory_path() /
        ("container-ifc-federation-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ownsFixture_ = fs::create_directory(fixture_);
    ASSERT_TRUE(ownsFixture_);
    current_ = fixture_ / "original";
    manifest_ = current_ / "review" / "coordination.vsrfederation";
    architecture_ = current_ / "models" / pathFromUtf8("architecture-échelle.ifc");
    services_ = current_ / "models" / "services.ifc";
    fs::create_directories(manifest_.parent_path());
    fs::create_directories(architecture_.parent_path());
    writeFileAtomically(architecture_, kFirstRevision);
    writeFileAtomically(services_, kSecondRevision);
  }

  void TearDown() override {
    if (ownsFixture_) {
      std::error_code error;
      fs::remove_all(fixture_, error);
    }
  }

  [[nodiscard]] IfcFederationWorkspace workspace() const {
    return {
        .key = "federation-93320544",
        .sources = {
            {.key = "architecture", .name = "Architecture", .path = architecture_,
             .fingerprint = FingerprintFileContent(architecture_), .metresPerSourceUnit = 1.0,
             .unitEvidence = IfcFederationUnitEvidence::Ifc,
             .coordinateEvidence = IfcFederationCoordinateEvidence::SharedEngineering,
             .projectFromSourceMeters = kIdentity},
            {.key = "services", .name = "Services", .path = services_,
             .fingerprint = FingerprintFileContent(services_), .visible = false,
             .metresPerSourceUnit = 0.001, .unitEvidence = IfcFederationUnitEvidence::Manual,
             .coordinateEvidence = IfcFederationCoordinateEvidence::Manual,
             .coordinateReference = "EPSG:25832",
             .projectFromSourceMeters = kSurveyPlacement,
             .evidenceNote = "Aligned to the shared surveyed point"},
        },
        .selection = IfcFederationSelection{
            .sourceKey = "services", .fingerprint = FingerprintFileContent(services_),
            .ifcGuid = std::string(kGuid), .ifcSourceId = "#42"},
    };
  }

  fs::path fixture_, current_, manifest_, architecture_, services_;
  bool ownsFixture_{};
};

TEST_F(IfcFederationWorkspaceTests, RelocatesRelativeFilesWithDurableIdentityAndExactAlignment) {
  const auto original = workspace();
  SaveIfcFederationWorkspace(manifest_, original);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), original);

  const auto serialized = ReadText(manifest_);
  EXPECT_NE(serialized.find("../models/architecture-\xc3\xa9" "chelle.ifc"), std::string::npos);
  EXPECT_NE(serialized.find("../models/services.ifc"), std::string::npos);

  const auto relocated = fixture_ / "relocated";
  fs::rename(current_, relocated);
  const auto reopen = LoadIfcFederationWorkspace(relocated / "review" / manifest_.filename());
  auto expected = original;
  expected.sources[0].path = relocated / "models" / architecture_.filename();
  expected.sources[1].path = relocated / "models" / services_.filename();
  EXPECT_EQ(reopen, expected);
  ASSERT_TRUE(reopen.selection);
  EXPECT_EQ(reopen.selection->sourceKey, reopen.sources[1].key);
  EXPECT_EQ(reopen.selection->ifcGuid, kGuid);
  EXPECT_FALSE(reopen.sources[1].visible);
  EXPECT_EQ(InspectIfcFederationSource(reopen.sources[0]).status, IfcFederationSourceStatus::Identical);
  EXPECT_EQ(InspectIfcFederationSource(reopen.sources[1]).status, IfcFederationSourceStatus::Identical);

  // Column-major quarter turn about project +Y, after calibrating the source
  // point in millimetres. The fractional survey offset must survive JSON.
  const auto& placement = *reopen.sources[1].projectFromSourceMeters;
  const auto scale = *reopen.sources[1].metresPerSourceUnit;
  const std::array rawSourcePoint{1000.0, 2000.0, 3000.0};
  const auto easting = placement[12] + scale *
      (placement[0] * rawSourcePoint[0] + placement[4] * rawSourcePoint[1] +
       placement[8] * rawSourcePoint[2]);
  EXPECT_DOUBLE_EQ(easting, 500003.000031);
}

TEST_F(IfcFederationWorkspaceTests, KeepsUnknownEvidenceAndEmptyWorkspacePortable) {
  auto draft = workspace();
  auto& missing = draft.sources[0];
  missing.unitEvidence = IfcFederationUnitEvidence::Unknown;
  missing.metresPerSourceUnit.reset();
  missing.coordinateEvidence = IfcFederationCoordinateEvidence::Unknown;
  missing.projectFromSourceMeters.reset();
  missing.evidenceNote = "Authored source units and alignment are unavailable";
  fs::remove(architecture_);

  SaveIfcFederationWorkspace(manifest_, draft);
  const auto reopened = LoadIfcFederationWorkspace(manifest_);
  EXPECT_EQ(reopened, draft);
  EXPECT_EQ(InspectIfcFederationSource(reopened.sources[0]).status, IfcFederationSourceStatus::Missing);

  const IfcFederationWorkspace empty{.key = draft.key};
  SaveIfcFederationWorkspace(manifest_, empty);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), empty);
}

TEST_F(IfcFederationWorkspaceTests, ProbesChangedSourceWithoutChangingAnotherSourceOrItsSelection) {
  auto previous = workspace();
  previous.selection = IfcFederationSelection{
      .sourceKey = "architecture", .fingerprint = previous.sources[0].fingerprint,
      .ifcGuid = std::string(kGuid), .ifcSourceId = "#42"};
  SaveIfcFederationWorkspace(manifest_, previous);

  const auto alternate = current_ / "models" / "replacement.ifc";
  writeFileAtomically(alternate, kRevisedServices);
  const auto inspection = InspectIfcFederationSource(previous.sources[1], alternate);
  ASSERT_EQ(inspection.status, IfcFederationSourceStatus::Changed);
  ASSERT_TRUE(inspection.fingerprint);
  EXPECT_EQ(inspection.fingerprint->byteSize, previous.sources[1].fingerprint.byteSize);
  EXPECT_NE(inspection.fingerprint, previous.sources[1].fingerprint);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), previous);

  auto updated = previous;
  updated.sources[1].path = alternate;
  updated.sources[1].fingerprint = *inspection.fingerprint;
  SaveIfcFederationWorkspace(manifest_, updated);
  const auto reopened = LoadIfcFederationWorkspace(manifest_);
  EXPECT_EQ(reopened, updated);
  EXPECT_EQ(reopened.selection, previous.selection);
  EXPECT_EQ(reopened.sources[0], previous.sources[0]);
  EXPECT_EQ(InspectIfcFederationSource(reopened.sources[1]).status, IfcFederationSourceStatus::Identical);
  EXPECT_EQ(InspectIfcFederationSource(reopened.sources[1], current_).status,
            IfcFederationSourceStatus::Unreadable);

  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)InspectIfcFederationSource(reopened.sources[1], {}, stop.get_token()),
               ModelImportCancelled);
}

TEST_F(IfcFederationWorkspaceTests, PreservesStaleSelectionFingerprintAsEvidence) {
  auto captured = workspace();
  const auto selectedRevision = captured.selection->fingerprint;
  writeFileAtomically(services_, kRevisedServices);
  captured.sources[1].fingerprint = FingerprintFileContent(services_);
  ASSERT_NE(captured.sources[1].fingerprint, selectedRevision);

  SaveIfcFederationWorkspace(manifest_, captured);
  const auto reopened = LoadIfcFederationWorkspace(manifest_);
  EXPECT_EQ(reopened.selection, captured.selection);
  EXPECT_NE(reopened.selection->fingerprint, reopened.sources[1].fingerprint);
}

TEST_F(IfcFederationWorkspaceTests, RejectsInvalidSourceStateAndKeepsLastSave) {
  const auto good = workspace();
  SaveIfcFederationWorkspace(manifest_, good);
  const auto committed = ReadText(manifest_);

  auto invalid = good;
  invalid.sources[1].key = invalid.sources[0].key;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);

  invalid = good;
  invalid.sources[1].unitEvidence = IfcFederationUnitEvidence::Unknown;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);

  invalid = good;
  invalid.sources[1].metresPerSourceUnit = 0.0;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);

  invalid = good;
  invalid.sources[1].coordinateEvidence = IfcFederationCoordinateEvidence::Unknown;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);

  invalid = good;
  invalid.selection->sourceKey = "mystery-source";
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);

  invalid = good;
  while (invalid.sources.size() <= kMaxIfcFederationSources) {
    auto source = good.sources[0];
    source.key = "source-" + std::to_string(invalid.sources.size());
    invalid.sources.push_back(std::move(source));
  }
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest_), committed);
}

TEST(IfcFederationPlacementTests, AcceptsOnlyFiniteProperRigidPlacement) {
  EXPECT_TRUE(IsRigidIfcFederationPlacement(kIdentity));
  EXPECT_TRUE(IsRigidIfcFederationPlacement(kSurveyPlacement));

  auto invalid = kIdentity;
  invalid[0] = -1;
  EXPECT_FALSE(IsRigidIfcFederationPlacement(invalid));

  invalid = kIdentity;
  invalid[0] = 2;
  EXPECT_FALSE(IsRigidIfcFederationPlacement(invalid));

  invalid = kIdentity;
  invalid[4] = 0.13;
  EXPECT_FALSE(IsRigidIfcFederationPlacement(invalid));

  invalid = kIdentity;
  invalid[3] = 0.02;
  EXPECT_FALSE(IsRigidIfcFederationPlacement(invalid));

  invalid = kIdentity;
  invalid[12] = std::numeric_limits<double>::infinity();
  EXPECT_FALSE(IsRigidIfcFederationPlacement(invalid));
}

TEST_F(IfcFederationWorkspaceTests, RejectsDuplicateFieldsAndUnsupportedVersion) {
  const auto original = workspace();
  SaveIfcFederationWorkspace(manifest_, original);
  auto duplicate = ReadText(manifest_);
  ASSERT_EQ(duplicate.front(), '{');
  duplicate.insert(1, "\"key\":\"foreign-workspace\",");
  writeFileAtomically(manifest_, duplicate);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(manifest_), std::invalid_argument);

  SaveIfcFederationWorkspace(manifest_, original);
  auto version = ReadText(manifest_);
  const auto position = version.find("\"version\": 1");
  ASSERT_NE(position, std::string::npos);
  version.replace(position, std::string_view("\"version\": 1").size(), "\"version\": 2");
  writeFileAtomically(manifest_, version);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(manifest_), std::invalid_argument);
}

TEST_F(IfcFederationWorkspaceTests, CannotOverwriteAnIfcSourceThroughHardLink) {
  std::error_code error;
  fs::create_hard_link(architecture_, manifest_, error);
  if (error) GTEST_SKIP() << error.message();
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, workspace()), std::invalid_argument);
  EXPECT_EQ(ReadText(architecture_), kFirstRevision);
  EXPECT_TRUE(fs::equivalent(architecture_, manifest_));
}

} // namespace
} // namespace container::util
