#include "Container/utility/IfcFederationWorkspace.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/BimCoordinationReport.h"
#include "Container/utility/GaussianTileManifest.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/NeuralCaptureSiteLayer.h"
#include "Container/utility/Platform.h"

#include <gtest/gtest.h>

#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <utility>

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
  EXPECT_NE(serialized.find("\"version\": 1"), std::string::npos);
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

TEST_F(IfcFederationWorkspaceTests, ReopensTwoSourceCoordinationAndComparesOnlyCoveredPairs) {
  auto document = workspace();
  const BimCoordinationOccurrence wall{"architecture", "#42", std::string(kGuid)};
  BimCoordinationOccurrence pipe{"services", "#42", std::string(kGuid)};
  const BimCoordinationOccurrence fixed{"services", "#43", "fixed"}, unsupported{"services", "#44", "unsupported"},
      added{"services", "#45", "added"};
  auto &original = CreateBimCoordinationCheck(document.coordinationChecks, "Walls versus services",
      {.first = {.members = {wall}}, .second = {.category = "Pipe", .sourceKeys = {"services"}}});
  BimCoordinationRun run{.sources = {{"architecture", document.sources[0].fingerprint, std::string(64, 'a')},
                                    {"services", document.sources[1].fingerprint, std::string(64, 'b')}},
      .first = {wall}, .second = {pipe, fixed, unsupported},
      .hits = {{{wall, pipe}, .001}, {{wall, fixed}, .002}, {{wall, unsupported}, .003}},
      .checkedPairs = 3};
  RecordBimCoordinationRun(original, run);
  ASSERT_EQ(original.findings.size(), 3u);
  for (auto& row : original.findings) {
    if (row.pair().second == pipe) {
      ReviewBimCoordinationFinding(row, BimCoordinationDisposition::Accepted, "Check sleeve on site");
      row.topicGuid = "4fa7020b-9aac-4382-93e1-ae8a3766d167";
    }
  }
  SaveIfcFederationWorkspace(manifest_, document);
  EXPECT_NE(ReadText(manifest_).find("\"version\":14"), std::string::npos);
  auto reopened = LoadIfcFederationWorkspace(manifest_);
  ASSERT_EQ(reopened, document);
  writeFileAtomically(services_, kRevisedServices);
  reopened.sources[1].fingerprint = FingerprintFileContent(services_);
  run.sources[1].fingerprint = reopened.sources[1].fingerprint;
  run.sources[1].placementRevision = std::string(64, 'c');
  pipe.sourceId = "#103";
  run.second = {added, unsupported, fixed, pipe};
  run.hits = {{{added, wall}, .004}, {{pipe, wall}, .005}};
  run.skipped = {unsupported};
  run.diagnostics = {"Unsupported mesh for #44"};
  auto& next = reopened.coordinationChecks.front();
  RecordBimCoordinationRun(next, run);
  ASSERT_EQ(next.findings.size(), 4u);
  const auto* persistent = FindBimCoordinationFinding(next, {pipe, wall});
  ASSERT_NE(persistent, nullptr);
  ASSERT_TRUE(persistent->before && persistent->current);
  EXPECT_EQ(persistent->lifecycle, BimCoordinationLifecycle::Persistent);
  EXPECT_EQ(persistent->before->hit.pair.second.sourceId, "#42");
  EXPECT_EQ(persistent->current->hit.pair.second.sourceId, "#103");
  EXPECT_TRUE(persistent->needsReview);
  EXPECT_EQ(persistent->disposition(), BimCoordinationDisposition::Accepted);
  EXPECT_EQ(persistent->topicGuid, "4fa7020b-9aac-4382-93e1-ae8a3766d167");
  EXPECT_EQ(next.lastComplete, original.latest);
  const auto report = ExportBimCoordinationJson(next);
  for (auto token : {"\"complete\": false", "\"new\": 1", "\"persistent\": 1", "\"resolved\": 1",
                     "\"notRechecked\": 1", "\"checkedPairs\": 3", "Unsupported mesh for #44", "Check sleeve on site"})
    EXPECT_NE(report.find(token), std::string::npos) << token;
  SaveIfcFederationWorkspace(manifest_, reopened);
  auto partial = LoadIfcFederationWorkspace(manifest_);
  ASSERT_EQ(partial, reopened);
  EXPECT_EQ(ExportBimCoordinationJson(partial.coordinationChecks.front()), report);

  partial.selection.reset();
  partial.sources.pop_back();
  auto& check = partial.coordinationChecks.front();
  BimCoordinationRun missing{.sources = {run.sources.front()}};
  ResolveBimCoordinationGroups(check.definition, std::array{BimCoordinationProduct{wall, "Wall"}}, missing);
  ASSERT_FALSE(missing.diagnostics.empty());
  RecordBimCoordinationRun(check, missing);
  SaveIfcFederationWorkspace(manifest_, partial);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), partial);
  for (const auto& attempt : {BimCoordinationRun{.cancelled = true}, BimCoordinationRun{.limited = true}}) {
    RecordBimCoordinationRun(check, attempt);
    SaveIfcFederationWorkspace(manifest_, partial);
    const auto interrupted = LoadIfcFederationWorkspace(manifest_);
    ASSERT_EQ(interrupted, partial);
    const auto& saved = interrupted.coordinationChecks.front();
    ASSERT_EQ(saved.lastComplete, original.latest);
    EXPECT_NE(ExportBimCoordinationJson(saved).find("\"notRechecked\": 4"), std::string::npos);
    const auto* finding = FindBimCoordinationFinding(saved, {wall, pipe});
    ASSERT_NE(finding, nullptr);
    EXPECT_EQ(finding->reviews, persistent->reviews);
    EXPECT_EQ(finding->topicGuid, persistent->topicGuid);
  }
  partial.coordinationChecks.clear();
  SaveIfcFederationWorkspace(manifest_, partial);
  EXPECT_NE(ReadText(manifest_).find("\"version\": 1"), std::string::npos);
}

TEST_F(IfcFederationWorkspaceTests, TakeoffKeepsSameGuidProductsAndUnresolvedEvidenceAcrossRelinks) {
  auto document = workspace();
  const BimTakeoffRecord saved{
      .definition = {.set = "Qto_WallBaseQuantities", .name = "NetVolume", .kind = BimQuantityKind::Volume,
                     .grouping = BimTakeoffGrouping::Class, .filter = "wall"},
      .revisions = {{"architecture", document.sources[0].fingerprint}, {"services", document.sources[1].fingerprint}},
      .occurrences = {{"architecture", "#40", std::string(kGuid)}, {"services", "#40", std::string(kGuid)}},
      .unresolved = {{"old-discipline", "#60", ""}, {"services", "#40", std::string(kGuid)}}};
  document.takeoff = saved;
  SaveIfcFederationWorkspace(manifest_, document);
  const auto bytes = ReadText(manifest_);
  EXPECT_NE(bytes.find("\"version\":13"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), document);
  // Large takeoffs use the project budget, even in a workspace without site layers.
  constexpr auto beyondLegacyLimit = 2 * 1024 * 1024 + 1;
  auto padded = bytes;
  padded.resize(beyondLegacyLimit, ' ');
  writeFileAtomically(manifest_, padded);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), document);
  document.takeoff->revisions.push_back(saved.revisions[0]);
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, document), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest_), padded);
  const auto reject = [&](std::string_view token, std::string_view replacement) {
    auto invalid = bytes;
    const auto offset = invalid.find(token);
    ASSERT_NE(offset, std::string::npos);
    invalid.replace(offset, token.size(), replacement);
    writeFileAtomically(manifest_, invalid);
    EXPECT_THROW((void)LoadIfcFederationWorkspace(manifest_), std::invalid_argument);
  };
  reject("\"version\":13", "\"version\":12");
  reject("\"version\":13", "\"version\":14");
  reject("\"takeoff\":", "\"unknown\":");
  reject("\"kind\":\"volume\"", "\"kind\":\"weight\"");
  reject("\"definition\":", "\"extra\":true,\"definition\":");
  reject("\"sourceId\":\"#40\"", "\"sourceId\":\"#40\",\"sourceId\":\"#41\"");

  document.takeoff = saved;
  document.sources.erase(document.sources.begin());
  writeFileAtomically(services_, kRevisedServices);
  document.sources.front().fingerprint = FingerprintFileContent(services_);
  SaveIfcFederationWorkspace(manifest_, document);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_).takeoff, saved);
  document.takeoff.reset();
  SaveIfcFederationWorkspace(manifest_, document);
  EXPECT_FALSE(LoadIfcFederationWorkspace(manifest_).takeoff);
  padded = ReadText(manifest_);
  padded.resize(beyondLegacyLimit, ' ');
  writeFileAtomically(manifest_, padded);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(manifest_), std::invalid_argument);
}

TEST_F(IfcFederationWorkspaceTests, ReopensSiteRegistrationAndExactResidualsAfterRelocation) {
  auto captured = workspace();
  captured.sources[0].horizontalReference = "EPSG:25832";
  captured.sources[0].verticalReference = "DHHN2016";
  captured.sources[0].mapMetresPerUnit = 1.0;
  captured.sources[1].horizontalReference = "EPSG:25832";
  const auto surveyFile = current_ / "models" / pathFromUtf8("contrôle.csv");
  writeFileAtomically(surveyFile, "northing,easting,height");

  SiteFrame frame{.horizontalReference = "EPSG:25832", .verticalReference = "DHHN2016",
                  .originMetres = {512345.000023, 5789012.000045, 72.25},
                  .projectXAngleDegrees = 21.1375};
  SiteLayer layer{.key = "site-survey", .name = "Survey control", .path = surveyFile,
      .fingerprint = FingerprintFileContent(surveyFile), .horizontalReference = "EPSG:25832",
      .verticalReference = "LOCAL BENCHMARK", .axisOrder = SiteAxisOrder::NorthingEastingHeight,
      .metresPerUnit = 0.001, .heightConversion = SiteVerticalConversion{1.5, "Benchmark A offset"}};
  layer.projectFromSource = BuildSiteLayerTransform(frame, layer);
  const SitePoint local{3.14, 8.7, -5.2};
  const auto tie = SiteCoordinates(frame, local);
  const SiteCheckPoint check{.name = "Benchmark A", .layerKey = layer.key,
      .layerFingerprint = layer.fingerprint, .ifcSourceKey = captured.sources[0].key,
      .ifcFingerprint = captured.sources[0].fingerprint, .projectMetres = local,
      .layerCoordinates = {(tie[1] - 0.16) * 1000, (tie[0] + 0.12) * 1000, (tie[2] - 1.56) * 1000},
      .ifcProjectFromSourceMetres = kSurveyPlacement};
  captured.site = SiteWorkspace{.frame = frame, .layers = {layer}, .checks = {check}};
  const auto initial = CompareSitePoint(frame, layer, local, check.layerCoordinates,
                                        captured.sources[0].verticalReference);
  ASSERT_TRUE(initial.verticalMetres);
  EXPECT_NEAR(initial.horizontalMetres, 0.20, 2e-9);
  EXPECT_NEAR(*initial.verticalMetres, -0.06, 1e-12);
  EXPECT_FALSE(CompareSitePoint(frame, layer, local, check.layerCoordinates,
                               captured.sources[1].verticalReference).verticalMetres);

  SaveIfcFederationWorkspace(manifest_, captured);
  const auto bytes = ReadText(manifest_);
  EXPECT_NE(bytes.find("\"version\": 2"), std::string::npos);
  EXPECT_NE(bytes.find("\"axisOrder\": \"ifcEngineeringXYZ\""), std::string::npos);
  EXPECT_NE(bytes.find("\"mapAxisOrder\": \"eastingNorthingHeight\""), std::string::npos);
  EXPECT_NE(bytes.find("../models/contr\xc3\xb4" "le.csv"), std::string::npos);

  const auto moved = fixture_ / "moved-site";
  fs::rename(current_, moved);
  const auto opened = LoadIfcFederationWorkspace(moved / "review" / manifest_.filename());
  ASSERT_TRUE(opened.site);
  const auto& reopenedSite = *opened.site;
  ASSERT_EQ(reopenedSite.layers.size(), 1u);
  ASSERT_EQ(reopenedSite.checks.size(), 1u);
  EXPECT_EQ(reopenedSite.layers[0].path, moved / "models" / surveyFile.filename());
  EXPECT_EQ(reopenedSite.layers[0].fingerprint, layer.fingerprint);
  EXPECT_EQ(reopenedSite.layers[0].projectFromSource, layer.projectFromSource);
  EXPECT_EQ(reopenedSite.checks[0], check);
  EXPECT_EQ(reopenedSite.frame, frame);
  EXPECT_EQ(opened.sources[0].horizontalReference, captured.sources[0].horizontalReference);
  EXPECT_EQ(opened.sources[0].verticalReference, captured.sources[0].verticalReference);
  EXPECT_EQ(opened.sources[0].mapMetresPerUnit, captured.sources[0].mapMetresPerUnit);
  EXPECT_TRUE(opened.sources[1].verticalReference.empty());
  EXPECT_FALSE(opened.sources[1].mapMetresPerUnit);
  EXPECT_EQ(CompareSitePoint(reopenedSite.frame, reopenedSite.layers[0], reopenedSite.checks[0].projectMetres,
                            reopenedSite.checks[0].layerCoordinates, opened.sources[0].verticalReference),
            initial);
}

TEST_F(IfcFederationWorkspaceTests, SavesIfcReferenceEvidenceWithoutASiteAndRejectsOtherAxisOrders) {
  auto captured = workspace();
  captured.sources[0].horizontalReference = "EPSG:25832";
  captured.sources[0].mapMetresPerUnit = 0.3048;
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  auto corrupt = ReadText(manifest_);
  const auto axis = corrupt.find("ifcEngineeringXYZ");
  ASSERT_NE(axis, std::string::npos);
  corrupt.replace(axis, std::string_view("ifcEngineeringXYZ").size(), "northingEastingHeight");
  writeFileAtomically(manifest_, corrupt);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(manifest_), std::invalid_argument);
}

TEST_F(IfcFederationWorkspaceTests, RegistersNeuralCaptureFromSurveyControlsOrSuppliedTransform) {
  const auto assets = current_ / "models";
  const auto source = assets / "registered.ply";
  const auto image = assets / "camera.png";
  const auto sidecar = assets / "registered.vsrneuralcapture";
  writeFileAtomically(source, "capture revision witness");
  writeFileAtomically(image, "camera revision witness");
  const auto fileRecord = [](std::string_view filename, const ContentFingerprint& fingerprint) {
    return "{\"path\":\"" + std::string(filename) + "\",\"fingerprint\":{\"sha256\":\"" +
        fingerprint.digest + "\",\"byteSize\":" + std::to_string(fingerprint.byteSize) + "}}";
  };
  const auto assetRecord = fileRecord("registered.ply", FingerprintFileContent(source));
  const auto cameraRecord = fileRecord("camera.png", FingerprintFileContent(image));
  constexpr std::string_view controls = R"([
    {"source":[1000,2000,3000],"surveyTarget":[5789012.5,512345.25,72.25],"checkOnly":false},
    {"source":[1002,2000,3000],"surveyTarget":[5789016.5,512345.25,72.25],"checkOnly":false},
    {"source":[1000,2003,3000],"surveyTarget":[5789012.5,512339.25,72.25],"checkOnly":false},
    {"source":[1000,2000,3001],"surveyTarget":[5789012.5,512345.25,74.25],"checkOnly":false},
    {"source":[1001,2001,3001],"surveyTarget":[5789014.5,512343.25,74.26],"checkOnly":true}])";
  constexpr std::string_view supplied = R"({"origin":[5789012.5,512345.25,72.25],
    "surveyFromRebasedSource":[0,0,-2,0,0,2,0,0,2,0,0,0,0,0,0,1]})";
  const auto manifest = [&](std::string_view transform, std::string_view controlList, std::string_view height) {
    return std::string(R"({"format":"VulkanSceneRendererNeuralCapture","version":1,"key":"registered",
      "name":"Registered capture","representation":"gaussianSplats","sourceAxes":"zUp",
      "sourceUnits":"reconstructionUnits","sourceOrigin":[1000,3000,-2000],
      "horizontalReference":"EPSG:25832","axisOrder":"northingEastingHeight","metresPerSurveyUnit":1,
      "provenance":{"captureId":"known-scan","method":"photogrammetry","capturedAt":"2026-11-20",
        "producer":"Surveyor","notes":"Site capture"},"cameras":[{"id":"camera-1","image":"camera.png",
        "sourceFromCamera":[1,0,0,0,0,1,0,0,0,0,1,0,1001,3000,-2000,1],
        "width":640,"height":480,"fx":500,"fy":501,"cx":320,"cy":240,"distortion":[0.1,0,0,0,0]}],
      "source":)") + assetRecord + ",\"dependencies\":[" + cameraRecord + "],\"verticalReference\":" +
        std::string(height) + ",\"surveyTransform\":" + std::string(transform) + ",\"controls\":" +
        std::string(controlList) + '}';
  };
  const SiteFrame frame{.horizontalReference = "EPSG:25832", .verticalReference = "DHHN2016",
      .originMetres = {512345, 5789012, 72}, .projectXAngleDegrees = 90};
  writeFileAtomically(sidecar, manifest("null", controls, R"("DHHN2016")"));
  auto layer = LoadNeuralCaptureSiteLayer(sidecar, frame);
  ASSERT_TRUE(layer.neuralCapture);
  EXPECT_FALSE(layer.neuralCapture->surveyTransform);
  EXPECT_EQ(layer.neuralCapture->provenance.captureId, "known-scan");
  ASSERT_EQ(layer.neuralCapture->cameras.size(), 1u);
  EXPECT_DOUBLE_EQ(layer.neuralCapture->cameras.front().fy, 501.0);
  EXPECT_EQ(layer.neuralCapture->cameras.front().image, fs::path("camera.png"));
  const auto fitted = EvaluateSiteNeuralCapture(frame, layer);
  EXPECT_NEAR(fitted.scaleMetresPerUnit, 2.0, 1e-10);
  EXPECT_EQ(fitted.fit.count, 4u);
  ASSERT_TRUE(fitted.fit.horizontalMaximumMetres);
  EXPECT_NEAR(*fitted.fit.horizontalMaximumMetres, 0.0, 1e-10);
  ASSERT_TRUE(fitted.residuals.back().verticalMetres);
  EXPECT_NEAR(*fitted.residuals.back().verticalMetres, -0.01, 1e-10);

  writeFileAtomically(sidecar, manifest(supplied, controls, R"("DHHN2016")"));
  const auto survey = LoadNeuralCaptureSiteLayer(sidecar, frame);
  for (size_t i = 0; i < layer.projectFromSource.size(); ++i)
    EXPECT_NEAR(survey.projectFromSource[i], layer.projectFromSource[i], 1e-10);
  const auto project = NeuralCaptureProjectPoint(SiteNeuralCaptureTransform(survey), {1001, 3001, -2001});
  EXPECT_EQ(project, (SitePoint{2.5, 2.25, -1.75}));
  writeFileAtomically(sidecar, manifest(supplied, "[]", R"("DHHN2016")"));
  const auto suppliedOnly = EvaluateSiteNeuralCapture(frame, LoadNeuralCaptureSiteLayer(sidecar, frame));
  EXPECT_FALSE(suppliedOnly.weakGeometry);
  EXPECT_TRUE(suppliedOnly.geometryDiagnostic.empty());
  EXPECT_EQ(suppliedOnly.check.count, 0u);
  auto rebased = survey;
  const SiteFrame shifted{.horizontalReference = frame.horizontalReference, .verticalReference = frame.verticalReference,
      .originMetres = {512340, 5789000, 70}, .projectXAngleDegrees = -30};
  RebuildSiteNeuralCaptureLayer(shifted, rebased);
  auto originalWorld = SiteCoordinates(frame, project);
  auto shiftedWorld = SiteCoordinates(shifted,
      NeuralCaptureProjectPoint(SiteNeuralCaptureTransform(rebased), {1001, 3001, -2001}));
  for (size_t i = 0; i < originalWorld.size(); ++i) EXPECT_NEAR(originalWorld[i], shiftedWorld[i], 1e-9);

  writeFileAtomically(sidecar, manifest("null", "[]", R"("DHHN2016")"));
  EXPECT_THROW((void)LoadNeuralCaptureSiteLayer(sidecar, frame), std::invalid_argument);
  writeFileAtomically(sidecar, manifest(supplied, controls, R"("Other survey datum")"));
  const auto mismatch = LoadNeuralCaptureSiteLayer(sidecar, frame);
  EXPECT_EQ(SiteNeuralCaptureHeightStatus(frame, mismatch), NeuralCaptureHeightStatus::Mismatch);
  EXPECT_FALSE(EvaluateSiteNeuralCapture(frame, mismatch).residuals.back().verticalMetres);
  writeFileAtomically(sidecar, manifest("null", controls, "null"));
  layer = LoadNeuralCaptureSiteLayer(sidecar, frame);
  EXPECT_EQ(SiteNeuralCaptureHeightStatus(frame, layer), NeuralCaptureHeightStatus::Unknown);
  EXPECT_FALSE(EvaluateSiteNeuralCapture(frame, layer).residuals.back().verticalMetres);

  auto captured = workspace();
  layer.neuralCapture->visible = false;
  captured.site = SiteWorkspace{.frame = frame, .layers = {layer}};
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_NE(ReadText(manifest_).find("\"version\":7"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
  auto tampered = captured;
  tampered.site->layers.front().projectFromSource[12] += 0.1;
  EXPECT_THROW(ValidateIfcFederationWorkspace(tampered), std::invalid_argument);

  auto foreign = captured;
#ifdef _WIN32
  const fs::path foreignPath("/survey/archive/registered.ply");
#else
  const fs::path foreignPath("R:/survey/archive/registered.ply");
#endif
  ASSERT_FALSE(foreignPath.is_absolute());
  foreign.site->layers.front().path = foreignPath;
  const auto foreignWorkspace = manifest_.parent_path() / "foreign.vsrfederation";
  SaveIfcFederationWorkspace(foreignWorkspace, foreign);
  const auto foreignReopened = LoadIfcFederationWorkspace(foreignWorkspace);
  ASSERT_TRUE(foreignReopened.site);
  const auto& foreignLayer = foreignReopened.site->layers.front();
  EXPECT_EQ(foreignLayer.path, foreignPath);
  try {
    InspectSiteNeuralCaptureAssets(foreignLayer);
    ADD_FAILURE() << "Inspection accepted a foreign-root path";
  } catch (const std::invalid_argument& error) {
    EXPECT_NE(std::string_view(error.what()).find("path is unavailable on this computer"), std::string_view::npos);
  }

  const auto moved = fixture_ / "moved-neural-capture";
  fs::rename(current_, moved);
  const auto movedSidecar = moved / "models" / sidecar.filename();
  fs::remove(movedSidecar);
  const auto reopened = LoadIfcFederationWorkspace(moved / "review" / manifest_.filename());
  ASSERT_TRUE(reopened.site);
  const auto& reopenedLayer = reopened.site->layers.front();
  EXPECT_EQ(reopenedLayer.path, moved / "models" / source.filename());
  EXPECT_EQ(reopenedLayer.neuralCapture, layer.neuralCapture);
  EXPECT_EQ(reopenedLayer.projectFromSource, layer.projectFromSource);
  EXPECT_NO_THROW(InspectSiteNeuralCaptureAssets(reopenedLayer));
  writeFileAtomically(moved / "models" / image.filename(), "different camera revision");
  EXPECT_THROW(InspectSiteNeuralCaptureAssets(reopenedLayer), std::invalid_argument);
}

TEST_F(IfcFederationWorkspaceTests, BoundsVersionSevenCaptureMetadataAndKeepsLegacyByteLimit) {
  constexpr auto legacyLimit = 2 * 1024 * 1024;
  auto captured = workspace();
  SaveIfcFederationWorkspace(manifest_, captured);
  auto oversizedLegacy = ReadText(manifest_);
  oversizedLegacy.resize(legacyLimit + 1, ' ');
  writeFileAtomically(manifest_, oversizedLegacy);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(manifest_), std::invalid_argument);

  captured.site = SiteWorkspace{.frame = {.horizontalReference = "EPSG:25832", .verticalReference = "DHHN2016",
      .originMetres = {512345, 5789012, 72}}};
  const auto source = current_ / "models" / "capture.ply";
  writeFileAtomically(source, "capture revision witness");
  const auto fingerprint = FingerprintFileContent(source);
  auto image = fs::path("calibration");
  for (int level = 0; level < 11; ++level) image /= std::string(200, 'a');
  image /= "panorama.png";
  SiteLayer layer{.key = "capture", .name = "Large camera catalogue", .kind = SiteLayerKind::NeuralCapture,
      .path = source, .fingerprint = fingerprint, .horizontalReference = captured.site->frame.horizontalReference,
      .verticalReference = captured.site->frame.verticalReference,
      .neuralCapture = SiteNeuralCapture{.sourceUnits = "reconstructionUnits",
          .surveyTransform = SiteNeuralCaptureSurveyTransform{captured.site->frame.originMetres, kIdentity},
          .provenance = {.captureId = "panorama", .method = "photogrammetry"},
          .dependencies = {{image, fingerprint}}}};
  for (int index = 0; index < 1024; ++index)
    layer.neuralCapture->cameras.push_back({.id = "camera-" + std::to_string(index), .image = image,
        .sourceFromCamera = kIdentity, .width = 640, .height = 480, .fx = 500, .fy = 500, .cx = 320, .cy = 240});
  RebuildSiteNeuralCaptureLayer(captured.site->frame, layer);
  captured.site->layers.push_back(layer);
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_GT(fs::file_size(manifest_), legacyLimit);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  auto oversized = captured;
  for (int index = 1; index < 3; ++index) {
    layer.key = "capture-" + std::to_string(index);
    oversized.site->layers.push_back(layer);
  }
  EXPECT_NO_THROW(ValidateIfcFederationWorkspace(oversized));
  layer.key = "capture-3";
  oversized.site->layers.push_back(layer);
  EXPECT_THROW(ValidateIfcFederationWorkspace(oversized), std::invalid_argument);
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, oversized), std::invalid_argument);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
}

TEST_F(IfcFederationWorkspaceTests, PreservesSurveyEvidenceWithVersionEightRadiancePreviewPlacement) {
  const auto source = current_ / "models" / "entrance.vsrnerf";
  writeFileAtomically(source, "radiance field revision witness");
  const SiteFrame frame{.horizontalReference = "EPSG:25832", .verticalReference = "DHHN2016",
      .originMetres = {512345, 5789012, 72}, .projectXAngleDegrees = 21.5};
  SiteLayer layer{.key = "entrance", .name = "Entrance radiance field", .kind = SiteLayerKind::NeuralCapture,
      .path = source, .fingerprint = FingerprintFileContent(source), .horizontalReference = frame.horizontalReference,
      .verticalReference = frame.verticalReference,
      .neuralCapture = SiteNeuralCapture{.representation = NeuralCaptureRepresentation::NeRF,
          .sourceUnits = "reconstructionUnits", .sourceOrigin = {100, 200, 300},
          .surveyTransform = SiteNeuralCaptureSurveyTransform{{512347, 5789016, 73}, kIdentity},
          .controls = {{{101, 200, 300}, {512348, 5789016, 73.1}, true}},
          .provenance = {.captureId = "entrance-survey", .method = "radiance-field bake"}}};
  RebuildSiteNeuralCaptureLayer(frame, layer);
  auto captured = workspace();
  captured.site = SiteWorkspace{.frame = frame, .layers = {layer}};
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_NE(ReadText(manifest_).find("\"version\":7"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  const SiteNeuralCapturePlacement placement{.translationMetres = {1.25, -0.5, 2.0},
      .rotationDegrees = {5.0, -15.0, 2.5}, .scale = 0.8};
  captured.site->layers.front().neuralCapture->placement = placement;
  SaveIfcFederationWorkspace(manifest_, captured);
  const auto bytes = ReadText(manifest_);
  constexpr std::string_view version = "\"version\":8";
  const auto versionOffset = bytes.rfind(version);
  ASSERT_NE(versionOffset, std::string::npos);
  auto reopened = LoadIfcFederationWorkspace(manifest_);
  EXPECT_EQ(reopened, captured);
  ASSERT_TRUE(reopened.site && reopened.site->layers.front().neuralCapture);
  auto& reopenedLayer = reopened.site->layers.front();
  EXPECT_EQ(reopenedLayer.neuralCapture->placement, placement);
  const auto originalFit = EvaluateSiteNeuralCapture(frame, layer);
  const auto reopenedFit = EvaluateSiteNeuralCapture(frame, reopenedLayer);
  EXPECT_EQ(reopenedFit.transform, originalFit.transform);
  ASSERT_EQ(reopenedFit.residuals.size(), 1u);
  EXPECT_EQ(reopenedFit.residuals.front().verticalMetres, originalFit.residuals.front().verticalMetres);
  reopenedLayer.neuralCapture->placement = {};
  EXPECT_EQ(reopenedLayer, layer);

  auto invalid = captured;
  for (const double scale : {0.0, -1.0}) {
    invalid.site->layers.front().neuralCapture->placement.scale = scale;
    EXPECT_THROW(ValidateIfcFederationWorkspace(invalid), std::invalid_argument);
  }
  invalid = captured;
  invalid.site->layers.front().path.replace_extension(".ply");
  invalid.site->layers.front().neuralCapture->representation = NeuralCaptureRepresentation::GaussianSplats;
  EXPECT_THROW(ValidateIfcFederationWorkspace(invalid), std::invalid_argument);

  auto downgraded = bytes;
  downgraded[versionOffset + version.size() - 1] = '7';
  const auto downgradedPath = manifest_.parent_path() / "wrong-version.vsrfederation";
  writeFileAtomically(downgradedPath, downgraded);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(downgradedPath), std::invalid_argument);
}

TEST_F(IfcFederationWorkspaceTests, PreservesPerCaptureExclusionRegionsInVersionTen) {
  const auto source = current_ / "models" / "entrance.vsrnerf";
  writeFileAtomically(source, "entrance radiance field");
  const SiteFrame frame{.horizontalReference = "EPSG:25832", .verticalReference = "DHHN2016",
      .originMetres = {512345, 5789012, 72}, .projectXAngleDegrees = 21.5};
  SiteLayer layer{.key = "entrance", .name = "Entrance", .kind = SiteLayerKind::NeuralCapture,
      .path = source, .fingerprint = FingerprintFileContent(source), .horizontalReference = frame.horizontalReference,
      .verticalReference = frame.verticalReference,
      .neuralCapture = SiteNeuralCapture{.representation = NeuralCaptureRepresentation::NeRF,
          .sourceUnits = "metres", .surveyTransform = SiteNeuralCaptureSurveyTransform{frame.originMetres, kIdentity},
          .provenance = {.captureId = "entrance", .method = "survey"},
          .placement = {.translationMetres = {1, 0, 0}}}};
  RebuildSiteNeuralCaptureLayer(frame, layer);
  auto gaussian = layer;
  gaussian.key = "foreground";
  gaussian.path.replace_extension(".ply");
  writeFileAtomically(gaussian.path, "foreground Gaussian capture");
  gaussian.fingerprint = FingerprintFileContent(gaussian.path);
  gaussian.neuralCapture->representation = NeuralCaptureRepresentation::GaussianSplats;
  gaussian.neuralCapture->placement = {};
  const auto original = workspace();
  auto captured = original;
  captured.site = SiteWorkspace{.frame = frame, .layers = {layer, gaussian}};

  auto& capture = *captured.site->layers.front().neuralCapture;
  const std::vector<SiteNeuralCaptureExclusionRegion> regions{
      {{-1.0, 0.125, -2.0}, {1.0, 3.75, -1.0}},
      {{4.0, -0.75, 0.0}, {6.0125, 0.0, 2.0}},
  };
  capture.exclusionRegions = regions;
  SaveIfcFederationWorkspace(manifest_, captured);
  const auto bytes = ReadText(manifest_);
  constexpr std::string_view version = "\"version\":10";
  const auto versionOffset = bytes.rfind(version);
  ASSERT_NE(versionOffset, std::string::npos);
  EXPECT_NE(bytes.find("\"exclusionRegions\""), std::string::npos);

  const auto reopened = LoadIfcFederationWorkspace(manifest_);
  ASSERT_EQ(reopened, captured);
  EXPECT_EQ(reopened.sources, original.sources);
  EXPECT_EQ(reopened.selection, original.selection);
  EXPECT_EQ(reopened.site->layers.front().projectFromSource, layer.projectFromSource);
  EXPECT_EQ(reopened.site->layers.front().neuralCapture->placement, layer.neuralCapture->placement);
  EXPECT_EQ(reopened.site->layers.back(), gaussian);

  auto invalid = captured;
  auto& invalidRegions = invalid.site->layers.front().neuralCapture->exclusionRegions;
  invalidRegions.front().boundsMinMetres[1] = invalidRegions.front().boundsMaxMetres[1];
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalidRegions.front().boundsMinMetres[1] = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW(ValidateIfcFederationWorkspace(invalid), std::invalid_argument);
  invalidRegions.resize(kMaxSiteNeuralCaptureExclusionRegions, regions.front());
  invalidRegions.front() = regions.front();
  EXPECT_NO_THROW(ValidateIfcFederationWorkspace(invalid));
  invalidRegions.push_back(regions.front());
  EXPECT_THROW(ValidateIfcFederationWorkspace(invalid), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest_), bytes);

  auto downgraded = bytes;
  downgraded.replace(versionOffset, version.size(), "\"version\":9");
  const auto downgradedPath = manifest_.parent_path() / "exclusions-v9.vsrfederation";
  writeFileAtomically(downgradedPath, downgraded);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(downgradedPath), std::invalid_argument);

  capture.exclusionRegions.clear();
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_NE(ReadText(manifest_).find("\"version\":8"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
}

TEST_F(IfcFederationWorkspaceTests, ReopensVersionNineGaussianTilesAfterWorkspaceRelocation) {
  const auto source = current_ / "models" / "district.vsrtiles";
  const auto sidecar = current_ / "models" / "district.vsrneuralcapture";
  writeFileAtomically(source, R"({"format":"VulkanSceneRendererGaussianTiles","version":1,"root":0,
    "provenance":{"captureId":"district-survey","method":"survey","capturedAt":"2026-11-20",
      "producer":"fixture","notes":""},
    "tiles":[{"id":"overview","origin":[64131.000125,300,-63317],"boundsMin":[-10,-2,-10],
      "boundsMax":[10,2,10],"geometricError":0.5,"children":[],"gpuBytes":960,
      "source":{"path":"not-downloaded.spz","fingerprint":{"byteSize":64,
        "sha256":"0000000000000000000000000000000000000000000000000000000000000000"}}}]})");
  const auto receipt = FingerprintFileContent(source);
  const SiteFrame frame{.horizontalReference = "EPSG:2169", .verticalReference = "EPSG:9895",
      .originMetres = {64131, 63317, 300}, .projectXAngleDegrees = 12.5};
  writeFileAtomically(sidecar, std::string(R"({"format":"VulkanSceneRendererNeuralCapture","version":1,
    "key":"district","name":"District tiles","representation":"gaussianTiles","sourceAxes":"yUp",
    "sourceUnits":"metres","sourceOrigin":[64131,300,-63317],"horizontalReference":"EPSG:2169",
    "verticalReference":"EPSG:9895","axisOrder":"eastingNorthingHeight","metresPerSurveyUnit":1,
    "provenance":{"captureId":"district-survey","method":"survey","capturedAt":"2026-11-20",
      "producer":"fixture","notes":""},"dependencies":[],"cameras":[],"controls":[],
    "surveyTransform":{"origin":[64131,63317,300],
      "surveyFromRebasedSource":[1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1]},
    "source":{"path":"district.vsrtiles","fingerprint":{"sha256":")") + receipt.digest +
    "\",\"byteSize\":" + std::to_string(receipt.byteSize) + "}}}");

  auto layer = LoadNeuralCaptureSiteLayer(sidecar, frame);
  ASSERT_TRUE(layer.neuralCapture);
  EXPECT_EQ(layer.neuralCapture->representation, NeuralCaptureRepresentation::GaussianTiles);
  layer.neuralCapture->visible = false;
  auto captured = workspace();
  captured.site = SiteWorkspace{.frame = frame, .layers = {layer}};
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
  auto bytes = ReadText(manifest_);
  constexpr std::string_view version = "\"version\":9";
  const auto offset = bytes.rfind(version);
  ASSERT_NE(offset, std::string::npos);
  bytes[offset + version.size() - 1] = '8';
  const auto downgraded = manifest_.parent_path() / "district-v8.vsrfederation";
  writeFileAtomically(downgraded, bytes);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(downgraded), std::invalid_argument);

  const auto moved = fixture_ / "moved-district";
  fs::rename(current_, moved);
  const auto reopened = LoadIfcFederationWorkspace(moved / "review" / manifest_.filename());
  ASSERT_TRUE(reopened.site && reopened.site->layers.size() == 1);
  const auto& reopenedLayer = reopened.site->layers.front();
  EXPECT_EQ(reopenedLayer.path, moved / "models" / source.filename());
  EXPECT_EQ(reopenedLayer.neuralCapture, layer.neuralCapture);
  EXPECT_EQ(reopenedLayer.projectFromSource, layer.projectFromSource);
  EXPECT_NO_THROW(InspectSiteNeuralCaptureAssets(reopenedLayer));
  const auto manifest = LoadGaussianTileManifest(reopenedLayer.path);
  EXPECT_EQ(manifest.sourceFingerprint, reopenedLayer.fingerprint);
  EXPECT_FALSE(fs::exists(moved / "models" / "not-downloaded.spz"));
}

TEST_F(IfcFederationWorkspaceTests, ReopensSavedCaptureViewAfterRelocation) {
  auto captured = workspace();
  const SiteFrame frame{.horizontalReference = "EPSG:2169", .verticalReference = "EPSG:9895",
                        .originMetres = {64131, 63317, 300}};
  const auto path = current_ / "models" / "entrance.ply";
  writeFileAtomically(path, "capture revision witness");
  SiteLayer layer{.key = "entrance", .name = "Entrance scan", .kind = SiteLayerKind::NeuralCapture,
      .path = path, .fingerprint = FingerprintFileContent(path),
      .horizontalReference = frame.horizontalReference, .verticalReference = frame.verticalReference,
      .neuralCapture = SiteNeuralCapture{.sourceUnits = "metres",
          .surveyTransform = SiteNeuralCaptureSurveyTransform{frame.originMetres, kIdentity},
          .provenance = {.captureId = "entrance-scan", .method = "photogrammetry"},
          .cameras = {{.id = "entrance-west", .sourceFromCamera = kIdentity,
                       .width = 640, .height = 480, .fx = 500, .fy = 500, .cx = 320, .cy = 240}}}};
  RebuildSiteNeuralCaptureLayer(frame, layer);
  captured.site = SiteWorkspace{.frame = frame, .layers = {layer}};
  captured.captureView = IfcFederationCaptureView{layer.key, "entrance-west"};
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_NE(ReadText(manifest_).find("\"version\":11"), std::string::npos);

  auto invalid = captured;
  invalid.captureView->cameraId = "removed-camera";
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  invalid.site->layers.front().neuralCapture->visible = false;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);

  const auto moved = fixture_ / "moved-capture-view";
  fs::rename(current_, moved);
  const auto reopenedPath = moved / "review" / manifest_.filename();
  auto reopened = LoadIfcFederationWorkspace(reopenedPath);
  EXPECT_EQ(reopened.captureView, captured.captureView);
  ASSERT_TRUE(reopened.site && reopened.site->layers.size() == 1);
  EXPECT_EQ(reopened.site->layers.front().path, moved / "models" / path.filename());
  EXPECT_EQ(reopened.site->layers.front().neuralCapture, layer.neuralCapture);
  EXPECT_EQ(reopened.site->layers.front().projectFromSource, layer.projectFromSource);

  reopened.captureView.reset();
  SaveIfcFederationWorkspace(reopenedPath, reopened);
  EXPECT_NE(ReadText(reopenedPath).find("\"version\":7"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(reopenedPath), reopened);

  const auto raster = moved / "models" / "terrain.tif";
  writeFileAtomically(raster, "terrain revision witness");
  SiteLayer terrain{.key = "terrain", .kind = SiteLayerKind::Terrain, .path = raster,
      .fingerprint = FingerprintFileContent(raster), .horizontalReference = frame.horizontalReference,
      .verticalReference = frame.verticalReference,
      .terrain = SiteTerrainSettings{.window = {0, 0, 2, 2}, .metresPerElevationUnit = 1,
          .raster = SiteTerrainRasterMetadata{.width = 2, .height = 2, .tileWidth = 2, .tileHeight = 2,
              .projectedFromSample = {64131, 1, 0, 63317, 0, -1}}}};
  terrain.projectFromSource = BuildSiteLayerTransform(frame, terrain);
  reopened.site->layers.push_back(terrain);
  reopened.site->mapSelection = SiteMapSelection{.eastNorthMetres = {64131, 63317}, .terrainLayerKey = terrain.key};
  reopened.captureView = captured.captureView;
  SaveIfcFederationWorkspace(reopenedPath, reopened);
  EXPECT_NE(ReadText(reopenedPath).find("\"version\":12"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(reopenedPath), reopened);
}

TEST_F(IfcFederationWorkspaceTests, ReopensTerrainCropWithIndependentElevationUnits) {
  auto captured = workspace();
  const auto rasterFile = current_ / "models" / "ground.tif";
  writeFileAtomically(rasterFile, "terrain revision witness");
  SiteWorkspace site{.frame = {.horizontalReference = "EPSG:25832", .verticalReference = "LOCAL DATUM",
      .originMetres = {450000, 5410000, 30}}};
  SiteLayer layer{.key = "ground", .name = "Ground crop", .kind = SiteLayerKind::Terrain,
      .path = rasterFile, .fingerprint = FingerprintFileContent(rasterFile),
      .horizontalReference = "EPSG:25832", .verticalReference = "LOCAL DATUM", .terrain = SiteTerrainSettings{
          .role = SiteTerrainRole::Ground, .window = {14, 4, 8, 8}, .visible = false,
          .metresPerElevationUnit = 0.3048, .raster = SiteTerrainRasterMetadata{
              .width = 32, .height = 16, .tileWidth = 16, .tileHeight = 16,
              .projectedFromSample = {450001, 2, 0, 5409999, 0, -2},
              .pixelIsPoint = false, .hasNoData = true, .noData = -9999.0}}};
  layer.projectFromSource = BuildSiteLayerTransform(site.frame, layer);
  site.layers.push_back(layer);
  captured.site = site;
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_NE(ReadText(manifest_).find("\"version\": 3"), std::string::npos);
  const auto reopened = LoadIfcFederationWorkspace(manifest_);
  EXPECT_EQ(reopened, captured);
  ASSERT_TRUE(reopened.site);
  const auto& saved = reopened.site->layers.front();
  EXPECT_DOUBLE_EQ(saved.projectFromSource[9], 0.3048);
  const auto residual = CompareSitePoint(site.frame, saved, {1.0, 0.0, 1.0},
                                        {450001.0, 5409999.0, 100.0}, "LOCAL DATUM");
  EXPECT_DOUBLE_EQ(residual.horizontalMetres, 0.0);
  ASSERT_TRUE(residual.verticalMetres);
  EXPECT_NEAR(*residual.verticalMetres, 0.48, 1e-12);

  ASSERT_FALSE(reopened.site->section);
  captured.site->section = SiteSection{.terrainLayerKey = "ground",
      .startEastNorthMetres = {450029, 5409989}, .endEastNorthMetres = {450041, 5409985}};
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_NE(ReadText(manifest_).find("\"version\": 4"), std::string::npos);
  EXPECT_EQ(ReadText(manifest_).find("surveyHalfWidthMetres"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  captured.site->section->surveyHalfWidthMetres = 1.25;
  SaveIfcFederationWorkspace(manifest_, captured);
  const auto withCorridor = ReadText(manifest_);
  constexpr std::string_view corridor = "\"surveyHalfWidthMetres\": 1.25";
  ASSERT_NE(withCorridor.find(corridor), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
  auto malformedCorridor = withCorridor;
  malformedCorridor.replace(malformedCorridor.find(corridor), corridor.size(), "\"surveyHalfWidthMetres\": true");
  writeFileAtomically(manifest_, malformedCorridor);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(manifest_), std::invalid_argument);

  captured.site->section->surveyHalfWidthMetres = 0.0;
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  auto invalid = captured;
  invalid.site->section->terrainLayerKey = "missing";
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  invalid.site->section->endEastNorthMetres = invalid.site->section->startEastNorthMetres;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  for (const double halfWidth : {-0.001, std::numeric_limits<double>::infinity(),
                                 std::numeric_limits<double>::quiet_NaN()}) {
    invalid.site->section->surveyHalfWidthMetres = halfWidth;
    EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  }
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  captured.site->mapSelection = SiteMapSelection{.eastNorthMetres = {450035.5, 5409987.0}, .terrainLayerKey = "ground"};
  SaveIfcFederationWorkspace(manifest_, captured);
  const auto terrainMap = ReadText(manifest_);
  EXPECT_NE(terrainMap.find("\"version\": 12"), std::string::npos);
  EXPECT_EQ(terrainMap.find("\"captureView\""), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  auto missingLayer = captured;
  missingLayer.site->mapSelection->terrainLayerKey = "missing";
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, missingLayer), std::invalid_argument);
  EXPECT_EQ(ReadText(manifest_), terrainMap);

  auto emptyLink = terrainMap;
  const auto selection = emptyLink.find("\"mapSelection\"");
  ASSERT_NE(selection, std::string::npos);
  const auto terrainKey = emptyLink.find("\"terrainLayerKey\": \"ground\"", selection);
  ASSERT_NE(terrainKey, std::string::npos);
  emptyLink.replace(terrainKey, std::string_view("\"terrainLayerKey\": \"ground\"").size(), "\"terrainLayerKey\": \"\"");
  writeFileAtomically(manifest_, emptyLink);
  EXPECT_THROW((void)LoadIfcFederationWorkspace(manifest_), std::invalid_argument);

  captured.site->mapSelection->terrainLayerKey.clear();
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_NE(ReadText(manifest_).find("\"version\": 5"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  // V13 can combine a takeoff with either form of map selection.
  captured.takeoff = BimTakeoffRecord{.definition = {.set = "BaseQuantities", .name = "Height"},
      .revisions = {{"architecture", captured.sources[0].fingerprint}}};
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
  captured.site->mapSelection->terrainLayerKey = "ground";
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
  CreateBimCoordinationCheck(captured.coordinationChecks, "Structure versus services",
      {.first = {.category = "Structure", .sourceKeys = {"architecture"}},
       .second = {.category = "Pipe", .sourceKeys = {"services"}}});
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
  captured.takeoff.reset();
  captured.site->mapSelection->terrainLayerKey.clear();
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
}

TEST_F(IfcFederationWorkspaceTests, ReopensOrderedSiteMapsAndTypedFeatureSelection) {
  const auto orthophoto = current_ / "models" / "orthophoto.png";
  const auto geology = current_ / "models" / "geology.geojson";
  writeFileAtomically(orthophoto, "imagery revision witness");
  writeFileAtomically(geology, "vector revision witness");
  auto captured = workspace();
  SiteWorkspace site{.frame = {.horizontalReference = "EPSG:25832",
      .originMetres = {450000, 5410000, 30}, .projectXAngleDegrees = 90},
      .layers = {
          {.key = "orthophoto", .name = "2024 survey", .kind = SiteLayerKind::Imagery,
           .path = orthophoto, .fingerprint = FingerprintFileContent(orthophoto),
           .horizontalReference = "EPSG:25832", .map = SiteMapLayerSettings{.sourceDate = "2024-09-20"}},
          {.key = "geology", .name = "Mapped bedrock", .kind = SiteLayerKind::Vector,
           .path = geology, .fingerprint = FingerprintFileContent(geology),
           .horizontalReference = "EPSG:25832", .map = SiteMapLayerSettings{
               .visible = false, .opacity = 0.35, .color = {130, 125, 80},
               .sourceDate = "2025-03-12", .sourceScale = "1:10,000"}},
      }, .mapSelection = SiteMapSelection{.eastNorthMetres = {450035.5, 5409987.0},
          .layerKey = "geology", .featureKey = "5"}};
  for (auto& layer : site.layers) layer.projectFromSource = BuildSiteLayerTransform(site.frame, layer);
  captured.site = site;
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_NE(ReadText(manifest_).find("\"version\": 5"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  std::swap(captured.site->layers[0], captured.site->layers[1]);
  captured.site->mapSelection->featureKey = R"("5")";
  SaveIfcFederationWorkspace(manifest_, captured);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  auto invalid = captured;
  invalid.site->mapSelection->layerKey = "orthophoto";
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  invalid.site->mapSelection->terrainLayerKey = "geology";
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  invalid.site->layers[0].map->opacity = 1.5;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  invalid.site->layers[0].projectFromSource[12] += 1.0;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  invalid.site->frame.horizontalReference = "EPSG:4326";
  for (auto& layer : invalid.site->layers) layer.horizontalReference = "EPSG:4326";
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
}

TEST_F(IfcFederationWorkspaceTests, PreservesGeologyLinksCorridorAndRegionalMapRole) {
  const auto groundFile = current_ / "models" / "ground.tif";
  const auto logs = current_ / "models" / "field-logs.vsrgeology";
  const auto regionalMap = current_ / "models" / "regional.geojson";
  writeFileAtomically(groundFile, "terrain revision witness");
  writeFileAtomically(logs, "geology revision witness");
  writeFileAtomically(regionalMap, "regional map revision witness");
  auto captured = workspace();
  SiteWorkspace site{.frame = {.horizontalReference = "EPSG:25832", .verticalReference = "EPSG:5783",
      .originMetres = {450000, 5410000, 25}},
      .layers = {
          {.key = "ground", .kind = SiteLayerKind::Terrain, .path = groundFile,
           .fingerprint = FingerprintFileContent(groundFile), .horizontalReference = "EPSG:25832",
           .verticalReference = "EPSG:5783", .terrain = SiteTerrainSettings{
               .window = {0, 0, 2, 2}, .metresPerElevationUnit = 1, .raster = SiteTerrainRasterMetadata{
                   .width = 2, .height = 2, .tileWidth = 2, .tileHeight = 2,
                   .projectedFromSample = {450000, 1, 0, 5410000, 0, -1}}}},
          {.key = "logs", .kind = SiteLayerKind::Geology, .path = logs,
           .fingerprint = FingerprintFileContent(logs), .horizontalReference = "EPSG:25832",
           .verticalReference = "FIELD DATUM", .heightConversion = SiteVerticalConversion{1.5, "Survey tie"}},
          {.key = "regional", .kind = SiteLayerKind::Vector, .path = regionalMap,
           .fingerprint = FingerprintFileContent(regionalMap), .horizontalReference = "EPSG:25832",
           .map = SiteMapLayerSettings{.sourceScale = "1:25,000", .regionalGeology = true}},
      }, .section = SiteSection{.terrainLayerKey = "ground",
          .startEastNorthMetres = {450000, 5410000}, .endEastNorthMetres = {450010, 5410000},
          .surveyHalfWidthMetres = 0.75, .geologyHalfWidthMetres = 3.0}};
  for (auto& layer : site.layers) layer.projectFromSource = BuildSiteLayerTransform(site.frame, layer);
  captured.site = std::move(site);
  SaveIfcFederationWorkspace(manifest_, captured);
  const auto serialized = ReadText(manifest_);
  EXPECT_NE(serialized.find("\"version\": 6"), std::string::npos);
  EXPECT_NE(serialized.find("../models/field-logs.vsrgeology"), std::string::npos);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);

  auto invalid = captured;
  invalid.site->section->geologyHalfWidthMetres = -0.01;
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  auto& layer = invalid.site->layers.back();
  layer.kind = SiteLayerKind::Imagery;
  layer.path.replace_extension(".png");
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  invalid = captured;
  invalid.site->layers[1].path.replace_extension(".json");
  EXPECT_THROW(SaveIfcFederationWorkspace(manifest_, invalid), std::invalid_argument);
  EXPECT_EQ(LoadIfcFederationWorkspace(manifest_), captured);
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
