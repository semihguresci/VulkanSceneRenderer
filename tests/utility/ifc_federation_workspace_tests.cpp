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
