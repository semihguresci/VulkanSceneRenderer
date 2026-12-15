"""Replay the IFC Sources workflow against a native Windows Release editor.

The private renderer probe uses normal IFC Sources requests and viewport picking.
The run verifies scoped IFC selection, transactional reload, persisted site
coordinates and control checks, terrain crops, an entrance section, linked
offline site-map picks, measured survey registration and sections, geology
evidence, terrain cut and fill, and georeferenced Gaussian captures with
Vulkan validation.
"""

import argparse
import csv
import json
import math
import os
import runpy
import subprocess
import sys
import xml.etree.ElementTree as ET
from contextlib import contextmanager
from pathlib import Path
from shutil import copyfile
from struct import pack
from tempfile import mkdtemp
from zipfile import ZipFile

from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, ReviewEditor, digest, link_probe, release_ninja


FIXTURES = REPO / 'tests/fixtures/bim'
TERRAIN_FIXTURES = REPO / 'tests/fixtures/terrain'
MAP_FIXTURES = REPO / 'tests/fixtures/site-map'
GEOLOGY_FIXTURES = REPO / 'tests/fixtures/site-geology'
WALL_GUID = '3000000000000000000027'
WALL_SOURCE_ID = '#27'
CONTROL_POINT_SOURCE_ID = '#47'
THRESHOLD_GUID = '4000000000000000000027'
THRESHOLD_SOURCE_ID = '#27'

REQUEST = r'''
  auto request = gui.consumeIfcSourcesRequest();
  static unsigned sequence = 1;
  std::ifstream input("project-request-" + std::to_string(sequence) + ".json");
  const bool probe = input.is_open();
  std::string action, probeError;
  std::optional<uint32_t> pickId;
  std::optional<bool> viewpointRestored;
  static std::vector<uint32_t> observedSurveySamples;
  static std::unordered_map<std::string, ui::ViewpointSnapshotState> viewpoints;
  if (probe) {
    try {
      const auto data = nlohmann::json::parse(input);
      action = data.at("action").get<std::string>();
      if (data.contains("observedSurveySamples"))
        observedSurveySamples = data.at("observedSurveySamples").get<std::vector<uint32_t>>();
      if (action == "site-map-camera") {
        using Setup = container::temporal::CaptureRenderSetup;
        using Action = Setup::Action;
        if (data.contains("sourceNode") && !setGltfCameraNode(data.at("sourceNode").get<size_t>()))
          throw std::runtime_error("Could not select the test camera.");
        const auto setup = data.value("setup", std::string{});
        if (setup == "lock") {
          applyCaptureRenderSetup(Setup{Action::Capture, "Site map camera test"});
          applyCaptureRenderSetup(Setup{Action::Activate, "Site map camera test"});
        } else if (setup == "unlock") {
          applyCaptureRenderSetup(Setup{Action::Deactivate});
        }
        if (data.contains("sourceNode") || !setup.empty()) refreshCameraData();
      } else if (action == "aim") {
        auto* camera = subs_.cameraController ? subs_.cameraController->camera() : nullptr;
        if (!camera) throw std::runtime_error("The probe could not find the active camera.");
        const auto eye = data.at("eye").get<std::array<float, 3>>();
        camera->setPosition({eye[0], eye[1], eye[2]});
        camera->setYawPitch(data.at("yaw").get<float>(), data.value("pitch", 0.0f));
        refreshCameraData();
      } else if (action == "terrain-clip") {
        container::temporal::CaptureSample capture{};
        if (const auto box = data.find("box"); box != data.end()) {
          const auto min = box->at("min").get<std::array<float, 3>>();
          const auto max = box->at("max").get<std::array<float, 3>>();
          capture.event.bimBoxClip = container::temporal::CaptureBimBoxClip{
              true, box->at("invert").get<bool>(), {min[0], min[1], min[2]}, {max[0], max[1], max[2]}};
        } else {
          capture.event.bimBoxClip = container::temporal::CaptureBimBoxClip{};
        }
        capture.event.sectionPlaneEnabled = data.contains("section");
        if (capture.event.sectionPlaneEnabled == true) {
          const auto plane = data.at("section").get<std::array<float, 4>>();
          capture.event.sectionPlane = glm::vec4(plane[0], plane[1], plane[2], plane[3]);
        }
        capture.event.bimAnnotations = container::temporal::CaptureBimAnnotations{};
        applyTemporalCapture(capture);
      } else if (action == "pick") {
        const auto extent = svc_.swapChainManager.extent();
        const double x = extent.width * 0.5;
        const double y = extent.height * 0.5;
        uint32_t sampled = 0;
        if (samplePickIdAtCursor(x, y, sampled)) pickId = sampled;
        clearSelectedMeshNode();
        selectMeshNodeAtCursor(x, y);
      } else if (action == "capture-viewpoint") {
        auto view = currentViewpointSnapshot();
        // Simulate an index from a different aggregate ordering while keeping
        // the real, captured source-scoped identity.
        if (data.contains("staleIndex"))
          view.selectedBimObjectIndex = data.at("staleIndex").get<uint32_t>();
        viewpoints.insert_or_assign(data.at("name").get<std::string>(), std::move(view));
      } else if (action == "restore-viewpoint") {
        viewpointRestored = restoreViewpointSnapshot(viewpoints.at(data.at("name").get<std::string>()));
      } else if (action == "coordination-capture") {
        const auto events = nlohmann::json::array({{{"frame", 1}, {"bimClash", data.at("event")}}});
        const temporal::CaptureSequence captureSequence({{"schemaVersion", 1}, {"frames", 1}, {"events", events}});
        applyCaptureBimClash(captureSequence.sample(1).event.bimClash.value());
      } else if (action == "coordination-check") {
        const auto group = [](const nlohmann::json& member) -> ui::BimHardClashGroup {
          return {std::vector<ui::BimHardClashElementRef>{{
              .guid = member.at("guid").get<std::string>(),
              .sourceId = ifc::QualifyIfcFederationSourceId(member.at("sourceKey").get<std::string>(),
                                                           member.at("sourceId").get<std::string>())}}};
        };
        startBimClash({group(data.at("first")), group(data.at("second")), std::nullopt});
        pollBimClash(true);
      } else if (action == "coordination-frame") {
        selectBimClash(data.at("row").get<size_t>());
      } else if (action == "coordination-export") {
        saveBimClashViewpoint(data.at("row").get<size_t>(), util::pathFromUtf8(data.at("path").get<std::string>()));
      } else if (action == "screenshot") {
        requestScreenshot(util::pathFromUtf8(data.at("path").get<std::string>()), true);
      } else if (action == "albedo-display") {
        gui.setGBufferViewMode(data.at("enabled").get<bool>() ? ui::GBufferViewMode::Albedo : ui::GBufferViewMode::Lit);
      } else if (action == "resize-window") {
        const auto size = data.at("size").get<std::array<int, 2>>();
        glfwSetWindowSize(svc_.nativeWindow, size[0], size[1]);
      } else if (action == "close") {
        glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      } else if (action != "snapshot") {
        const auto decode = [&] {
          if (action == "add") return Command::Add;
          if (action == "open") return Command::Open;
          if (action == "save") return Command::Save;
          if (action == "visibility") return Command::SetVisibility;
          if (action == "reload") return Command::Reload;
          if (action == "set-site-frame") return Command::SetSiteFrame;
          if (action == "add-site-layer") return Command::AddSiteLayer;
          if (action == "set-site-layer-height-conversion") return Command::SetSiteLayerHeightConversion;
          if (action == "save-site-check") return Command::SaveSiteCheck;
          if (action == "set-terrain-window") return Command::SetTerrainWindow;
          if (action == "terrain-visibility") return Command::SetTerrainVisibility;
          if (action == "export-terrain") return Command::ExportTerrainSamples;
          if (action == "remove-site-layer") return Command::RemoveSiteLayer;
          if (action == "analyze-earthworks") return Command::AnalyzeEarthworks;
          if (action == "export-earthworks") return Command::ExportEarthworks;
          if (action == "set-site-section") return Command::SetSiteSection;
          if (action == "locate-site-section") return Command::LocateSiteSection;
          if (action == "export-site-section-survey") return Command::ExportSiteSectionObservations;
          if (action == "set-site-map-layer") return Command::SetSiteMapLayer;
          if (action == "move-site-map-layer") return Command::MoveSiteMapLayer;
          if (action == "locate-site-map") return Command::LocateSiteMap;
          if (action == "import-survey") return Command::ImportSurvey;
          if (action == "open-survey") return Command::OpenSurvey;
          if (action == "save-survey") return Command::SaveSurvey;
          if (action == "fit-survey") return Command::FitSurvey;
          if (action == "set-survey-pose") return Command::SetSurveyPose;
          if (action == "survey-visibility") return Command::SetSurveyVisibility;
          if (action == "locate-survey-sample") return Command::LocateSurveySample;
          if (action == "undo-survey") return Command::UndoSurvey;
          if (action == "redo-survey") return Command::RedoSurvey;
          if (action == "remove-survey") return Command::RemoveSurvey;
          if (action == "analyze-survey-deviation") return Command::AnalyzeSurveyDeviation;
          if (action == "survey-deviation-display") return Command::SetSurveyDeviationDisplay;
          if (action == "export-survey-deviation") return Command::ExportSurveyDeviation;
          if (action == "register-neural-capture") return Command::RegisterNeuralCapture;
          if (action == "neural-capture-visibility") return Command::SetNeuralCaptureVisibility;
          if (action == "frame-neural-capture") return Command::FrameNeuralCapture;
          if (action == "preview-neural-camera") return Command::PreviewNeuralCamera;
          throw std::runtime_error("Unknown IFC federation probe action");
        };
        request = ui::IfcSourcesRequest{
            .command = decode(),
            .documentGeneration = ifcFederation_ ? ifcFederation_->generation : 0,
            .sourceKey = data.value("sourceKey", std::string{}),
            .path = data.value("path", std::string{}),
            .name = data.value("name", std::string{}),
            .visible = data.value("visible", true)};
        const auto terrainSettings = [](const auto& input) {
          const auto bounds = input.at("window").template get<std::array<uint32_t, 4>>();
          return util::SiteTerrainSettings{
              .role = input.at("role") == "ground" ? util::SiteTerrainRole::Ground : util::SiteTerrainRole::Surface,
              .window = {bounds[0], bounds[1], bounds[2], bounds[3]},
              .visible = input.value("visible", true),
              .metresPerElevationUnit = input.contains("metresPerElevationUnit")
                  ? std::optional{input.at("metresPerElevationUnit").template get<double>()} : std::nullopt};
        };
        const auto mapSettings = [](const auto& input) {
          auto settings = util::SiteMapLayerSettings{};
          settings.visible = input.value("visible", settings.visible);
          settings.opacity = input.value("opacity", settings.opacity);
          settings.color = input.value("color", settings.color);
          settings.sourceDate = input.value("sourceDate", settings.sourceDate);
          settings.sourceScale = input.value("sourceScale", settings.sourceScale);
          settings.regionalGeology = input.value("regionalGeology", settings.regionalGeology);
          return settings;
        };
        if (request->command == Command::SetSiteFrame) {
          request->siteFrame = util::SiteFrame{
              .horizontalReference = data.at("horizontalReference").get<std::string>(),
              .verticalReference = data.at("verticalReference").get<std::string>(),
              .originMetres = data.at("originMetres").get<util::SitePoint>(),
              .projectXAngleDegrees = data.at("projectXAngleDegrees").get<double>()};
          request->discardHeightConversions = data.value("discardHeightConversions", false);
        } else if (request->command == Command::AddSiteLayer) {
          auto layer = util::SiteLayer{
              .name = request->name,
              .kind = util::SiteLayerKind::Survey,
              .horizontalReference = data.at("horizontalReference").get<std::string>(),
              .verticalReference = data.at("verticalReference").get<std::string>(),
              .axisOrder = data.at("axisOrder") == "NEH" ? util::SiteAxisOrder::NorthingEastingHeight
                                                           : util::SiteAxisOrder::EastingNorthingHeight,
              .metresPerUnit = data.at("metresPerUnit").get<double>()};
          if (data.contains("heightOffsetMetres")) {
            layer.heightConversion = util::SiteVerticalConversion{
                .offsetMetres = data.at("heightOffsetMetres").get<double>(),
                .method = data.at("heightMethod").get<std::string>()};
          }
          if (data.contains("terrain")) {
            layer.kind = util::SiteLayerKind::Terrain;
            layer.terrain = terrainSettings(data.at("terrain"));
          } else if (data.value("geology", false)) {
            layer.kind = util::SiteLayerKind::Geology;
          } else if (data.contains("map")) {
            const auto& map = data.at("map");
            if (map.at("kind") == "imagery") layer.kind = util::SiteLayerKind::Imagery;
            else if (map.at("kind") == "vector") layer.kind = util::SiteLayerKind::Vector;
            else throw std::runtime_error("Unknown site-map layer kind");
            layer.map = mapSettings(map);
          }
          request->siteLayer = std::move(layer);
        } else if (request->command == Command::SetSiteLayerHeightConversion) {
          if (data.contains("heightOffsetMetres")) {
            request->siteHeightConversion = util::SiteVerticalConversion{
                .offsetMetres = data.at("heightOffsetMetres").get<double>(),
                .method = data.value("heightMethod", std::string{})};
          }
        } else if (request->command == Command::SaveSiteCheck) {
          request->siteCheck = util::SiteCheckPoint{
              .name = request->name,
              .layerKey = data.at("layerKey").get<std::string>(),
              .layerCoordinates = data.at("layerCoordinates").get<util::SitePoint>()};
          request->useSitePick = !data.contains("projectMetres");
          if (!request->useSitePick)
            request->siteCheck->projectMetres = data.at("projectMetres").get<util::SitePoint>();
        } else if (request->command == Command::SetTerrainWindow) {
          request->terrainSettings = terrainSettings(data.at("terrain"));
        } else if (request->command == Command::AnalyzeEarthworks) {
          request->earthworks = ui::IfcEarthworksRequest{
              .existingLayerKey = data.at("existingLayerKey").get<std::string>(),
              .proposedLayerKey = data.at("proposedLayerKey").get<std::string>(),
              .settings = {.boundaryMetres = data.at("boundaryMetres").get<std::vector<std::array<double, 2>>>(),
                  .cellSizeMetres = data.at("cellSizeMetres").get<double>(),
                  .toleranceMetres = data.value("toleranceMetres", 0.0)}};
        } else if (request->command == Command::ExportEarthworks) {
          request->earthworksRevision = data.at("revision").get<uint64_t>();
        } else if (request->command == Command::SetSiteSection) {
          const auto& section = data.at("section");
          if (!section.is_null()) request->siteSection = util::SiteSection{
              .terrainLayerKey = section.at("terrainLayerKey").get<std::string>(),
              .startEastNorthMetres = section.at("startEastNorthMetres").get<std::array<double, 2>>(),
              .endEastNorthMetres = section.at("endEastNorthMetres").get<std::array<double, 2>>(),
              .surveyHalfWidthMetres = section.value("surveyHalfWidthMetres", util::kDefaultSurveySectionHalfWidthMetres),
              .geologyHalfWidthMetres = section.value("geologyHalfWidthMetres", util::kDefaultGeologySectionHalfWidthMetres)};
        } else if (request->command == Command::LocateSiteSection ||
                   request->command == Command::ExportSiteSectionObservations) {
          request->siteSectionLocate = ui::IfcSiteSectionLocate{
              .revision = data.at("revision").get<uint64_t>(),
              .stationMetres = data.value("stationMetres", 0.0),
              .elevationMetres = data.value("elevationMetres", 0.0),
              .ifcSegment = data.contains("ifcSegment") ? std::optional{data.at("ifcSegment").get<size_t>()} : std::nullopt,
              .surveySampleIndex = data.contains("surveySampleIndex") ?
                  std::optional{data.at("surveySampleIndex").get<uint32_t>()} : std::nullopt,
              .surveyRevision = data.value("surveyRevision", uint64_t{}),
              .snapToTerrain = data.value("snapToTerrain", true)};
          request->sectionSurveyMatchedOnly = data.value("matchedOnly", false);
        } else if (request->command == Command::SetSiteMapLayer) {
          request->siteMapLayer = mapSettings(data.at("siteMapLayer"));
        } else if (request->command == Command::MoveSiteMapLayer) {
          request->siteMapMove = data.at("siteMapMove").get<int>();
        } else if (request->command == Command::LocateSiteMap) {
          const auto& locate = data.at("siteMapLocate");
          request->siteMapLocate = ui::IfcSiteMapLocate{
              .eastNorthMetres = locate.at("eastNorthMetres").get<std::array<double, 2>>(),
              .toleranceMetres = locate.at("toleranceMetres").get<double>()};
        } else if (request->command == Command::ImportSurvey) {
          const auto& profile = data.at("surveyProfile");
          const auto axes = profile.at("axes").get<std::string>();
          if (axes != "enh" && axes != "xyz-y-up") throw std::runtime_error("Unknown survey probe axis order");
          request->surveyProfile = {.axes = axes == "enh" ? util::SurveyAxisOrder::EastingNorthingHeight
                                                         : util::SurveyAxisOrder::XyzYUp,
                                    .metresPerUnit = profile.at("metresPerUnit").get<double>()};
        } else if (request->command == Command::FitSurvey || request->command == Command::SetSurveyPose) {
          if (request->command == Command::SetSurveyPose)
            request->surveyTransform = data.at("surveyTransform").get<util::SiteMatrix>();
          if (data.contains("surveyLandmarks")) {
            for (const auto& landmark : data.at("surveyLandmarks")) {
              request->surveyLandmarks.push_back({.sampleIndex = landmark.at("sampleIndex").get<uint32_t>(),
                  .projectMetres = landmark.at("projectMetres").get<util::SitePoint>(),
                  .checkOnly = landmark.at("checkOnly").get<bool>()});
            }
          }
        } else if (request->command == Command::AnalyzeSurveyDeviation ||
                   request->command == Command::SetSurveyDeviationDisplay) {
          const auto display = data.value("deviationDisplay", "original");
          if (display != "original" && display != "tolerance" && display != "coverage")
            throw std::runtime_error("Unknown survey deviation replay display");
          request->surveyDeviationDisplay = display == "coverage" ? ui::SurveyDeviationDisplay::Coverage :
              display == "tolerance" ? ui::SurveyDeviationDisplay::Tolerance : ui::SurveyDeviationDisplay::Original;
          request->surveyDeviationOccurrence = data.value("deviationOccurrence", std::string{});
          if (request->command == Command::AnalyzeSurveyDeviation) {
            const auto& settings = data.at("deviationSettings");
            request->surveyDeviationSettings = util::SurveyDeviationSettings{
                .toleranceMetres = settings.at("toleranceMetres").get<double>(),
                .coverageRadiusMetres = settings.at("coverageRadiusMetres").get<double>(),
                .searchRadiusMetres = settings.at("searchRadiusMetres").get<double>(),
                .ambiguityMetres = settings.at("ambiguityMetres").get<double>()};
          }
        } else if (request->command == Command::LocateSurveySample || request->command == Command::ExportSurveyDeviation) {
          request->surveySampleIndex = data.value("surveySampleIndex", uint32_t{});
          request->surveyDeviationPair = data.value("surveyDeviationPair", false);
        }
      }
    } catch (const std::exception& failure) {
      probeError = failure.what();
    }
  }
'''

OBSERVATION = r'''
  if (probe) {
    using Json = nlohmann::json;
    const auto fingerprint = [](const util::ContentFingerprint& revision) {
      return Json{{"sha256", revision.digest}, {"byteSize", revision.byteSize}};
    };
    Json sources = Json::array(), objects = Json::array(), selected = nullptr, installed = Json::array();
    Json terrainObjects = Json::array(), terrainSelected = nullptr;
    Json surveyObjects = Json::array();
    for (size_t i = 0; i < state.rows.size(); ++i) {
      const auto& row = state.rows[i];
      const auto& saved = session.active.workspace.sources[i];
      sources.push_back({{"key", row.key}, {"name", row.name}, {"path", row.path},
          {"visible", row.visible}, {"status", row.status}, {"placed", row.placed},
          {"sourceDiagnostic", row.diagnostic}, {"coordinateEvidence", row.coordinateEvidence},
          {"coordinateReference", saved.coordinateReference}, {"fingerprint", fingerprint(saved.fingerprint)},
          {"horizontalReference", row.horizontalReference}, {"verticalReference", row.verticalReference},
          {"mapMetresPerUnit", row.mapMetresPerUnit ? Json(*row.mapMetresPerUnit) : Json(nullptr)},
          {"metresPerSourceUnit", row.metresPerSourceUnit ? Json(*row.metresPerSourceUnit) : Json(nullptr)},
          {"projectFromSourceMeters", saved.projectFromSourceMeters ? Json(*saved.projectFromSourceMeters) : Json(nullptr)}});
    }
    if (subs_.bimManager && subs_.bimManager->hasScene()) {
      const auto& manager = *subs_.bimManager;
      const auto filter = currentBimDrawFilter();
      for (const auto& value : manager.modelSourceFingerprints()) installed.push_back(fingerprint(value));
      for (uint32_t object = 0; object < manager.objectData().size(); ++object) {
        const auto metadata = manager.metadataForObject(object);
        if (!metadata) continue;
        if (const auto terrainKey = IfcTerrainLayerKey(metadata->sourceId); !terrainKey.empty()) {
          const bool visible = bimObjectVisibleByLayer(object) && manager.objectMatchesFilter(object, filter);
          Json row{{"index", object}, {"key", std::string(terrainKey)}, {"visible", visible}};
          if (object == selectedBimObjectIndex_) terrainSelected = row;
          terrainObjects.push_back(std::move(row));
          continue;
        }
        if (metadata->sourceId == "survey:measured-points" || metadata->sourceId == "survey:deviation-points" ||
            metadata->sourceId == "survey:coverage-probes") {
          std::vector<DrawCommand> draws;
          manager.collectNativePointDrawCommandsForObject(object, draws);
          size_t points = 0;
          for (const auto& draw : draws) points += size_t(draw.indexCount) * draw.instanceCount;
          const auto origin = manager.objectData()[object].model[3];
          surveyObjects.push_back({{"index", object}, {"sourceId", std::string(metadata->sourceId)},
              {"visible", bimObjectVisibleByLayer(object) && manager.objectMatchesFilter(object, filter)},
              {"nativeDraws", draws.size()}, {"nativePoints", points}, {"origin", {origin.x, origin.y, origin.z}}});
          continue;
        }
        const auto source = ifc::SplitIfcFederationSourceId(metadata->sourceId);
        if (!source) continue;
        const auto origin = manager.objectData()[object].model[3];
        Json row{{"index", object}, {"sourceKey", std::string(source->sourceKey)},
                 {"sourceId", std::string(source->rawSourceId)}, {"guid", std::string(metadata->guid)},
                 {"productIdentity", metadata->productIdentityId}, {"fireRating", std::string(metadata->fireRating)},
                 {"visible", bimObjectVisibleByLayer(object) && manager.objectMatchesFilter(object, filter)},
                 {"origin", {origin.x, origin.y, origin.z}}};
        if (object == selectedBimObjectIndex_) selected = row;
        objects.push_back(std::move(row));
      }
    }
    Json site = nullptr, residuals = Json::array(), coordinates = nullptr;
    if (state.site) {
      const auto& frame = state.site->frame;
      Json layers = Json::array(), checks = Json::array();
      for (const auto& layer : state.site->layers) {
        Json heightConversion = nullptr;
        if (layer.heightConversion) {
          heightConversion = {{"offsetMetres", layer.heightConversion->offsetMetres},
                              {"method", layer.heightConversion->method}};
        }
        Json terrain = nullptr;
        if (layer.terrain) {
          const auto& settings = *layer.terrain;
          const auto& window = settings.window;
          Json raster = nullptr;
          if (settings.raster) {
            const auto& info = *settings.raster;
            raster = {{"width", info.width}, {"height", info.height}, {"tileWidth", info.tileWidth},
                {"tileHeight", info.tileHeight}, {"projectedFromSample", info.projectedFromSample},
                {"pixelIsPoint", info.pixelIsPoint}, {"hasNoData", info.hasNoData},
                {"noData", info.noData ? Json(*info.noData) : Json(nullptr)}};
          }
          terrain = {{"role", settings.role == util::SiteTerrainRole::Ground ? "ground" : "surface"},
              {"window", {window.x, window.y, window.width, window.height}}, {"visible", settings.visible},
              {"metresPerElevationUnit", settings.metresPerElevationUnit ? Json(*settings.metresPerElevationUnit) : Json(nullptr)},
              {"raster", raster}};
        }
        layers.push_back({{"key", layer.key}, {"name", layer.name}, {"path", util::pathToUtf8(layer.path)},
            {"horizontalReference", layer.horizontalReference}, {"verticalReference", layer.verticalReference},
            {"axisOrder", layer.axisOrder == util::SiteAxisOrder::NorthingEastingHeight ? "NEH" : "ENH"},
            {"metresPerUnit", layer.metresPerUnit}, {"heightConversion", heightConversion},
            {"fingerprint", fingerprint(layer.fingerprint)}, {"projectFromSource", layer.projectFromSource},
            {"terrain", terrain}});
      }
      for (const auto& check : state.site->checks) {
        checks.push_back({{"name", check.name}, {"layerKey", check.layerKey},
            {"layerFingerprint", fingerprint(check.layerFingerprint)},
            {"ifcSourceKey", check.ifcSourceKey},
            {"ifcFingerprint", check.ifcFingerprint ? fingerprint(*check.ifcFingerprint) : Json(nullptr)},
            {"ifcProjectFromSourceMetres", check.ifcProjectFromSourceMetres ? Json(*check.ifcProjectFromSourceMetres) : Json(nullptr)},
            {"projectMetres", check.projectMetres}, {"layerCoordinates", check.layerCoordinates}});
      }
      site = {{"frame", {{"horizontalReference", frame.horizontalReference}, {"verticalReference", frame.verticalReference},
                         {"originMetres", frame.originMetres}, {"projectXAngleDegrees", frame.projectXAngleDegrees}}},
              {"layers", layers}, {"checks", checks}};
      if (const auto& section = state.site->section) {
        site["section"] = {{"terrainLayerKey", section->terrainLayerKey},
            {"startEastNorthMetres", section->startEastNorthMetres}, {"endEastNorthMetres", section->endEastNorthMetres}};
        if (section->surveyHalfWidthMetres != util::kDefaultSurveySectionHalfWidthMetres)
          site["section"]["surveyHalfWidthMetres"] = section->surveyHalfWidthMetres;
        if (section->geologyHalfWidthMetres != util::kDefaultGeologySectionHalfWidthMetres)
          site["section"]["geologyHalfWidthMetres"] = section->geologyHalfWidthMetres;
      }
      for (const auto& residual : state.siteCheckResiduals) {
        if (!residual) {
          residuals.push_back(nullptr);
          continue;
        }
        residuals.push_back({{"east", residual->deltaEastMetres}, {"north", residual->deltaNorthMetres},
            {"horizontal", residual->horizontalMetres},
            {"vertical", residual->verticalMetres ? Json(*residual->verticalMetres) : Json(nullptr)},
            {"verticalDiagnostic", residual->verticalDiagnostic}});
      }
      BimCoordinateReadout readout;
      if (state.pickedProjectMetres && readIfcFederationSitePoint(selectedBimObjectIndex_, {}, readout)) {
        const auto point = [](glm::dvec3 value) { return Json::array({value.x, value.y, value.z}); };
        coordinates = {{"project", point(readout.projectCoordinates)},
            {"siteMetres", readout.siteCoordinatesMetres ? point(*readout.siteCoordinatesMetres) : Json(nullptr)},
            {"horizontalReference", readout.crsLabel}, {"verticalReference", readout.siteVerticalReference},
            {"heightVerified", readout.siteHeightVerified}, {"pickedPoint", readout.pickedPoint}};
      }
    }
    Json terrainLayers = Json::array(), terrainPick = nullptr;
    for (const auto& row : state.terrainLayers) {
      terrainLayers.push_back({{"key", row.key}, {"status", row.status}, {"diagnostic", row.diagnostic},
          {"tilesRead", row.tilesRead}, {"cacheHits", row.cacheHits}, {"peakWorkingBytes", row.peakWorkingBytes},
          {"validSamples", row.validSamples}, {"totalSamples", row.totalSamples},
          {"columnResolutionMetres", row.columnResolutionMetres}, {"rowResolutionMetres", row.rowResolutionMetres},
          {"displayDetail", row.displayDetail}});
    }
    if (state.terrainPick) {
      const auto& pick = *state.terrainPick;
      terrainPick = {{"key", pick.key}, {"name", pick.name}, {"projectMetres", pick.projectMetres},
          {"siteMetres", pick.siteMetres}, {"rawElevation", pick.rawElevation}, {"heightVerified", pick.heightVerified}};
    }
    Json bimNavigationAnchor = nullptr;
    if (selectionNavigationAnchor_.valid && selectionNavigationAnchor_.bimObject != UINT32_MAX) {
      const auto& anchor = selectionNavigationAnchor_;
      bimNavigationAnchor = {{"object", anchor.bimObject},
          {"projectMetres", Json::array({anchor.point.x, anchor.point.y, anchor.point.z})}};
    }
    std::vector<std::string> earthworksSources;
    for (const auto& row : state.earthworksTerrainLayers) earthworksSources.push_back(row.key);
    Json earthworks{{"busy", state.earthworksBusy}, {"revision", state.earthworksRevision},
        {"diagnostic", state.earthworksDiagnostic}, {"failed", state.earthworksDiagnosticIsError},
        {"sources", earthworksSources}, {"result", nullptr}};
    if (const auto& analysis = state.earthworks) {
      const auto& totals = analysis->totals;
      earthworks["result"] = {{"existingLayerKey", state.earthworksExistingLayerKey},
          {"proposedLayerKey", state.earthworksProposedLayerKey}, {"size", {analysis->width, analysis->height}},
          {"boundaryAreaSquareMetres", totals.boundaryAreaSquareMetres},
          {"coveredAreaSquareMetres", totals.coveredAreaSquareMetres},
          {"unknownAreaSquareMetres", totals.unknownAreaSquareMetres}, {"cutCubicMetres", totals.cutCubicMetres},
          {"fillCubicMetres", totals.fillCubicMetres}, {"meanDifferenceMetres", totals.meanDifferenceMetres}};
    }
    Json sectionProfile = nullptr, sectionProbe = nullptr;
    if (const auto& profile = state.siteSectionProfile) {
      const auto segments = [](const std::vector<ui::IfcSiteSectionSegmentUi>& lines) {
        Json values = Json::array();
        for (const auto& line : lines) {
          values.push_back({{"fromStationMetres", line.fromStationMetres}, {"toStationMetres", line.toStationMetres},
              {"fromElevationMetres", line.fromElevationMetres}, {"toElevationMetres", line.toElevationMetres},
              {"occurrenceLabel", line.occurrenceLabel}});
        }
        return values;
      };
      sectionProfile = {{"revision", profile->revision}, {"lengthMetres", profile->lengthMetres},
          {"terrainName", profile->terrainName}, {"verticalReference", profile->verticalReference},
          {"diagnostic", profile->diagnostic}, {"terrainHeightQualified", profile->terrainHeightQualified},
          {"ifcHeightsQualified", profile->ifcHeightsQualified},
          {"terrain", segments(profile->terrain)}, {"ifc", segments(profile->ifc)}};
    }
    if (const auto& observed = state.siteSectionProbe) {
      sectionProbe = {{"stationMetres", observed->stationMetres}, {"siteMetres", observed->siteMetres},
          {"projectMetres", observed->projectMetres}, {"occurrenceLabel", observed->occurrenceLabel},
          {"terrainElevationMetres", observed->terrainElevationMetres ? Json(*observed->terrainElevationMetres) : Json(nullptr)},
          {"clearanceMetres", observed->clearanceMetres ? Json(*observed->clearanceMetres) : Json(nullptr)},
          {"verticalDiagnostic", observed->verticalDiagnostic}};
    }
    Json sectionSurvey{{"revision", state.siteSectionSurveyRevision}, {"busy", state.siteSectionSurveyBusy},
        {"diagnostic", state.siteSectionSurveyDiagnostic}, {"result", nullptr}};
    if (const auto& result = state.siteSectionSurvey) {
      Json observations = Json::array();
      for (const auto& row : result->observations | std::views::take(64)) {
        Json match = nullptr;
        if (result->deviation) {
          const auto& evidence = result->deviation->samples.at(row.sampleIndex);
          if (evidence.match) {
            const auto& occurrence = result->deviation->elements.at(evidence.match->occurrenceIndex).occurrence;
            match = {{"id", occurrence.id}, {"globalId", occurrence.globalId}, {"name", occurrence.name},
                     {"distanceMetres", evidence.match->distanceMetres}, {"ambiguous", evidence.competingMatch.has_value()}};
          }
        }
        observations.push_back({{"sampleIndex", row.sampleIndex}, {"originalXyz", result->cloud->samples[row.sampleIndex].xyz},
            {"projectMetres", row.projectMetres}, {"stationMetres", row.stationMetres}, {"elevationMetres", row.elevationMetres},
            {"lateralOffsetMetres", row.lateralOffsetMetres}, {"ifcMatch", match},
            {"terrainElevationMetres", row.terrainElevationMetres ? Json(*row.terrainElevationMetres) : Json(nullptr)},
            {"terrainResidualMetres", row.terrainResidualMetres ? Json(*row.terrainResidualMetres) : Json(nullptr)}});
      }
      sectionSurvey["result"] = {{"count", result->observations.size()}, {"plotCount", result->plotObservationIndices.size()},
          {"deviationPlotCount", result->plotDeviationObservationIndices.size()},
          {"halfWidthMetres", result->halfWidthMetres}, {"terrainResidualQualified", result->terrainResidualQualified},
          {"stationCounts", result->stationCounts}, {"observations", std::move(observations)},
          {"hasDeviation", static_cast<bool>(result->deviation)}};
    }
    Json geology{{"busy", state.siteSectionGeologyBusy}, {"diagnostic", state.siteSectionGeologyDiagnostic},
        {"sources", Json::array()}, {"result", nullptr}};
    for (const auto& layer : state.siteSectionGeologyLayers) {
      Json source{{"key", layer.key}, {"diagnostic", layer.diagnostic}, {"available", bool(layer.data)}};
      if (layer.data) {
        source["fingerprint"] = fingerprint(layer.data->fingerprint);
        source["records"] = Json::array();
        for (const auto& entry : layer.data->diagnostics)
          source["records"].push_back({{"record", entry.record}, {"message", entry.message}});
      }
      geology["sources"].push_back(std::move(source));
    }
    if (const auto& result = state.siteSectionGeology) {
      Json datasets = Json::array();
      for (const auto& dataset : result->datasets) {
        const auto& source = *dataset.input.source;
        Json holes = Json::array(), surfaces = Json::array();
        for (const auto& projected : dataset.boreholes) {
          const auto& hole = source.boreholes.at(projected.boreholeIndex);
          Json intervals = Json::array();
          for (const auto& interval : projected.intervals) {
            const auto* row = interval.intervalIndex ? &hole.intervals.at(*interval.intervalIndex) : nullptr;
            intervals.push_back({{"depth", {interval.fromDepthMetres, interval.toDepthMetres}},
                {"height", {interval.fromElevationMetres, interval.toElevationMetres}},
                {"row", row ? Json(row->sourceRow) : Json(nullptr)}, {"lithology", row ? row->lithology : ""}});
          }
          holes.push_back({{"id", hole.id}, {"reference", hole.source.reference}, {"station", projected.stationMetres},
              {"offset", projected.lateralOffsetMetres}, {"collar", projected.collarElevationMetres},
              {"intervals", std::move(intervals)}});
        }
        for (const auto& intersection : dataset.surfaces) {
          const auto& surface = source.surfaces.at(intersection.surfaceIndex);
          Json segments = Json::array();
          for (const auto& segment : intersection.segments) {
            segments.push_back({{"triangle", segment.triangleIndex},
                {"station", {segment.fromStationMetres, segment.toStationMetres}},
                {"height", {segment.fromElevationMetres, segment.toElevationMetres}}});
          }
          surfaces.push_back({{"id", surface.id}, {"reference", surface.source.reference},
              {"scale", surface.source.scaleDenominator ? Json(*surface.source.scaleDenominator) : Json(nullptr)},
              {"uncertainty", surface.source.verticalUncertaintyMetres ? Json(*surface.source.verticalUncertaintyMetres) : Json(nullptr)},
              {"segments", std::move(segments)}});
        }
        datasets.push_back({{"layerKey", dataset.input.layerKey}, {"diagnostic", dataset.diagnostic},
            {"boreholes", std::move(holes)}, {"surfaces", std::move(surfaces)}});
      }
      geology["result"] = {{"length", result->lengthMetres}, {"halfWidth", result->halfWidthMetres},
          {"datasets", std::move(datasets)}};
    }
    const auto& map = state.siteMap;
    Json mapLayers = Json::array(), mapPick = nullptr;
    for (const auto& row : map.layers) {
      const auto& settings = row.settings;
      mapLayers.push_back({{"key", row.key}, {"name", row.name}, {"diagnostic", row.diagnostic},
          {"kind", row.kind == util::SiteLayerKind::Imagery ? "imagery" : "vector"},
          {"settings", {{"visible", settings.visible}, {"opacity", settings.opacity},
                        {"color", settings.color}, {"sourceDate", settings.sourceDate}, {"sourceScale", settings.sourceScale}}},
          {"available", row.available}, {"featureCount", row.featureCount}});
    }
    if (map.pick) {
      const auto& pick = *map.pick;
      mapPick = {{"selection", {{"eastNorthMetres", pick.selection.eastNorthMetres},
                   {"layerKey", pick.selection.layerKey}, {"featureKey", pick.selection.featureKey}}},
          {"projectMetres", pick.projectMetres ? Json(*pick.projectMetres) : Json(nullptr)},
          {"elevationMetres", pick.elevationMetres ? Json(*pick.elevationMetres) : Json(nullptr)},
          {"elevationQualified", pick.elevationQualified}, {"terrainStatus", pick.terrainStatus},
          {"terrainLayerName", pick.terrainLayerName},
          {"imageryStatus", pick.imageryStatus}, {"imageryName", pick.imageryName},
          {"featureName", pick.featureName}, {"featureLayer", pick.featureLayer},
          {"regionalGeology", pick.regionalGeology},
          {"imagePixel", pick.imagePixel ? Json(*pick.imagePixel) : Json(nullptr)}, {"attributes", pick.attributes}};
      if (!pick.selection.terrainLayerKey.empty())
        mapPick["selection"]["terrainLayerKey"] = pick.selection.terrainLayerKey;
    }
    const auto& survey = state.survey;
    Json surveyStatus{{"sourceKey", survey.sourceKey}, {"registrationPath", survey.registrationPath},
        {"bindingValid", survey.bindingValid}, {"bindingDiagnostic", survey.bindingDiagnostic},
        {"canUndo", survey.canUndo}, {"canRedo", survey.canRedo}, {"displayedSamples", survey.displayedSamples},
        {"sampleCount", survey.cloud ? survey.cloud->samples.size() : 0}, {"registration", nullptr}, {"fit", nullptr},
        {"samples", Json::array()}, {"deviation", nullptr}};
    if (survey.registration) {
      const auto& registration = *survey.registration;
      const auto& target = registration.target;
      Json landmarks = Json::array();
      for (const auto& landmark : registration.landmarks)
        landmarks.push_back({{"sampleIndex", landmark.sampleIndex}, {"projectMetres", landmark.projectMetres},
                             {"checkOnly", landmark.checkOnly}});
      surveyStatus["registration"] = {
          {"surveyPath", util::pathToUtf8(registration.surveyPath)},
          {"surveyFingerprint", fingerprint(registration.surveyFingerprint)},
          {"target", {{"ifcPath", util::pathToUtf8(target.ifcPath)}, {"fingerprint", fingerprint(target.fingerprint)},
                      {"projectFromIfcMetres", target.projectFromIfcMetres}, {"metresPerIfcUnit", target.metresPerIfcUnit}}},
          {"profile", {{"axes", registration.profile.axes == util::SurveyAxisOrder::EastingNorthingHeight
                                   ? "enh" : "xyz-y-up"},
                       {"metresPerUnit", registration.profile.metresPerUnit}}},
          {"origin", registration.origin}, {"projectFromRebasedMetres", registration.projectFromRebasedMetres},
          {"method", registration.method == util::SurveyRegistrationMethod::LandmarkFit ? "landmark-fit" :
                     registration.method == util::SurveyRegistrationMethod::Manual ? "manual" : "unregistered"},
          {"landmarks", landmarks}, {"visible", registration.visible}};
      if (survey.cloud) {
        const auto shown = survey.displayedSamples
            ? util::SurveyDisplayIndices(survey.cloud->samples.size()) : std::vector<uint32_t>{};
        for (const auto index : observedSurveySamples) {
          if (index >= survey.cloud->samples.size()) continue;
          const auto& sample = survey.cloud->samples[index];
          const auto project = registration.method == util::SurveyRegistrationMethod::Unregistered ? Json(nullptr)
              : Json(util::SurveyProjectPoint(registration, sample.xyz));
          surveyStatus["samples"].push_back({{"index", index}, {"rawXyz", sample.xyz},
              {"rgb", sample.rgb ? Json(*sample.rgb) : Json(nullptr)}, {"projectMetres", project},
              {"inPreview", std::ranges::binary_search(shown, index)}});
        }
      }
    }
    if (survey.fit) {
      const auto& fit = *survey.fit;
      Json residuals = Json::array();
      for (const auto& row : fit.residuals)
        residuals.push_back({{"deltaMetres", row.deltaMetres}, {"distanceMetres", row.distanceMetres}});
      surveyStatus["fit"] = {{"residuals", residuals}, {"maximumMetres", fit.maximumMetres},
          {"fitRmsMetres", fit.fitRmsMetres ? Json(*fit.fitRmsMetres) : Json(nullptr)},
          {"checkRmsMetres", fit.checkRmsMetres ? Json(*fit.checkRmsMetres) : Json(nullptr)}};
    }
    if (survey.deviation) {
      const auto& deviation = *survey.deviation;
      Json elements = Json::array(), samples = Json::array();
      for (const auto& row : deviation.elements) {
        elements.push_back({{"id", row.occurrence.id}, {"name", row.occurrence.name}, {"globalId", row.occurrence.globalId},
            {"samples", row.sampleCount}, {"outside", row.aboveToleranceCount}, {"ambiguous", row.ambiguousCount},
            {"median", row.medianMetres ? Json(*row.medianMetres) : Json(nullptr)},
            {"p95", row.p95Metres ? Json(*row.p95Metres) : Json(nullptr)},
            {"maximum", row.maximumMetres ? Json(*row.maximumMetres) : Json(nullptr)},
            {"observedProbes", row.observedProbeCount}, {"totalProbes", row.probeCount}});
      }
      const auto match = [&](const auto& hit) -> Json {
        if (!hit) return nullptr;
        return {{"id", deviation.elements.at(hit->occurrenceIndex).occurrence.id},
                {"design", hit->surfaceMetres}, {"distance", hit->distanceMetres}};
      };
      for (const auto index : observedSurveySamples) {
        if (index >= deviation.samples.size()) continue;
        const auto& row = deviation.samples[index];
        samples.push_back({{"index", index}, {"measured", row.projectMetres}, {"match", match(row.match)},
                           {"competitor", match(row.competingMatch)}});
      }
      surveyStatus["deviation"] = {{"elements", std::move(elements)}, {"samples", std::move(samples)},
          {"tolerance", deviation.settings.toleranceMetres}, {"matched", deviation.matchedSampleCount},
          {"ambiguous", deviation.ambiguousSampleCount}, {"unmatched", deviation.unmatchedSampleCount},
          {"displayedPoints", survey.deviationDisplayedPoints}, {"probeCount", deviation.coverage.size()},
          {"occurrence", survey.deviationOccurrence}, {"elapsedMilliseconds", deviation.elapsedMilliseconds},
          {"estimatedPeakBytes", deviation.estimatedPeakBytes}};
    }
    const auto extent = svc_.swapChainManager.extent();
    Json response{{"action", action}, {"error", probeError}, {"build", rendererBuildMetadata()},
        {"generation", state.documentGeneration}, {"workspaceKey", session.active.workspace.key},
        {"workspacePath", state.workspacePath}, {"busy", state.busy}, {"failed", state.diagnosticIsError},
        {"diagnostic", state.diagnostic}, {"sources", sources}, {"objects", objects},
        {"selected", selected}, {"installedFingerprints", installed},
        {"materialCount", subs_.sceneManager ? subs_.sceneManager->materialCount() : 0},
        {"materialTextureRows", subs_.sceneManager ? subs_.sceneManager->materialTextureResourceCount() : 0},
        {"sceneTextureAllocations", svc_.allocationManager.sceneTextureAssets().size()},
        {"site", site}, {"siteResiduals", residuals}, {"siteLayerDiagnostics", state.siteLayerDiagnostics},
        {"terrainLayers", terrainLayers}, {"terrainObjects", terrainObjects},
        {"terrainSelected", terrainSelected}, {"terrainPick", terrainPick},
        {"bimNavigationAnchor", bimNavigationAnchor},
        {"earthworks", earthworks},
        {"siteSectionProfile", sectionProfile}, {"siteSectionProbe", sectionProbe}, {"siteSectionSurvey", sectionSurvey},
        {"siteSectionGeology", geology},
        {"survey", surveyStatus}, {"surveyObjects", surveyObjects},
        {"siteMap", {{"textureId", map.textureId}, {"diagnostic", map.diagnostic}, {"layers", mapLayers}, {"pick", mapPick},
                     {"draped", bool(session.active.terrainDrapeAtlas)},
                     {"boundsMetres", map.boundsMetres ? Json(*map.boundsMetres) : Json(nullptr)},
                     {"terrainOutlines", map.terrainOutlines}}},
        {"framebufferSize", {extent.width, extent.height}},
        {"pickedProjectMetres", state.pickedProjectMetres ? Json(*state.pickedProjectMetres) : Json(nullptr)},
        {"pickedCoordinates", coordinates},
        {"viewpointRestored", viewpointRestored ? Json(*viewpointRestored) : Json(nullptr)},
        {"gpuPickId", pickId ? Json(*pickId) : Json(nullptr)}};
    if (action.starts_with("coordination-")) {
      appendBimClashTelemetry(response);
      const auto position = currentViewpointSnapshot().camera.position;
      response["coordinationCamera"] = {position.x, position.y, position.z};
    }
    if (action == "pick") {
      const auto box = effectiveSceneBoxClip();
      response["terrainClipping"] = {{"box", box.boxClipEnabled != 0}, {"inverted", box.boxClipInvert != 0},
          {"section", captureSectionPlane_.has_value()}};
    }
    if (action == "site-map-camera") {
      const auto capture = captureTelemetry();
      response["camera"] = capture.at("camera");
      response["authoredCamera"] = capture.at("gltfCameraAuthoring").at("selectedSourceNode");
      response["status"] = gui.statusMessage();
      response["activeSetup"] = capture.at("renderSetup").at("active");
      response["centralFramebuffer"] = {measurementRegionViewport_.x, measurementRegionViewport_.y,
          measurementRegionViewport_.z, measurementRegionViewport_.w};
      response["centralFramebufferExtent"] = {measurementRegionExtent_.x, measurementRegionExtent_.y};
      if (const auto rect = gui.ifcSiteMapPanelFramebufferBounds(glm::dvec2(extent.width, extent.height)))
        response["floatingMapPanel"] = {rect->x, rect->y, rect->z, rect->w};
    }
    appendNeuralCaptureTelemetry(response);
    std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''


def build_probe(build, work):
    ninja = release_ninja(build)
    unit = REPO / 'src/renderer/core/RendererFrontendIfcFederation.cpp'
    code = unit.read_text(encoding='utf-8')
    code = replace_once(code, '  const auto request = gui.consumeIfcSourcesRequest();\n', REQUEST)
    code = replace_once(code, '  if (!request && !ifcFederation_) return;\n',
                        '  if (!probe && !request && !ifcFederation_) return;\n')
    publication = '  gui.setIfcSourcesUiState(std::move(state));\n'
    code = replace_once(code, publication, OBSERVATION + publication)
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include "Container/renderer/core/IfcTerrainLayer.h"\n'
            '#include "Container/renderer/scene/CameraController.h"\n'
            '#include "Container/renderer/temporal/TemporalCapture.h"\n'
            '#include <fstream>\n#include <ranges>\n#include <unordered_map>\n#include <GLFW/glfw3.h>\n' + code)
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/' + unit.name + '.obj'
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, unit, code, target)])


def source(state, role):
    rows = [row for row in state['sources'] if row['name'] == role]
    assert len(rows) == 1, state
    return rows[0]


def occurrence(state, source_key, raw_id):
    rows = [row for row in state['objects'] if (row['sourceKey'], row['sourceId']) == (source_key, raw_id)]
    assert len(rows) == 1, (source_key, raw_id, state)
    return rows[0]


def selected_wall(state, source_key, rating):
    selected = state['selected']
    assert selected and (selected['sourceKey'], selected['sourceId'], selected['guid']) == (
        source_key, WALL_SOURCE_ID, WALL_GUID), state
    assert selected['fireRating'] == rating and selected['visible'], selected
    return selected


def point(actual, expected, tolerance=1e-4):
    assert len(actual) == len(expected) == 3, (actual, expected)
    assert all(math.isclose(value, target, rel_tol=0.0, abs_tol=tolerance)
               for value, target in zip(actual, expected, strict=True)), (actual, expected)


def wait_for_png(editor, path):
    def complete():
        try:
            with path.open('rb') as image:
                image.seek(-8, os.SEEK_END)
                return image.read() == b'IEND\xaeB\x60\x82'
        except OSError:
            # On Windows the capture writer may still hold an exclusive handle.
            return False

    editor.wait(path.name, complete)
    return path


def fingerprint(path):
    return {'sha256': digest(path), 'byteSize': path.stat().st_size}


def check_installation(state, arch_key, structure_key, structure_wall=(12, 0, -2)):
    assert not state['failed'] and len(state['objects']) == 4, state
    arch_wall = occurrence(state, arch_key, WALL_SOURCE_ID)
    structural_wall = occurrence(state, structure_key, WALL_SOURCE_ID)
    assert arch_wall['guid'] == structural_wall['guid'] == WALL_GUID, state
    assert arch_wall['productIdentity'] != structural_wall['productIdentity'], state
    assert all(row['visible'] for row in state['objects']), state
    point(arch_wall['origin'], (0, 0, 0))
    point(structural_wall['origin'], structure_wall)
    point(occurrence(state, arch_key, CONTROL_POINT_SOURCE_ID)['origin'], (10, 0, 0))
    point(occurrence(state, structure_key, CONTROL_POINT_SOURCE_ID)['origin'], (10, 0, 0))


def verify_build(state, expected_revision):
    build = state['build']
    assert build['configuration'] == 'Release', build
    if expected_revision:
        assert build['revision'].startswith(expected_revision) and not build['revision'].endswith('-dirty'), build


def wait_operation(editor, action, **fields):
    previous = editor.command('snapshot')['generation']
    editor.command(action, **fields)

    def failed(state):
        return state['failed'] or (action in ('analyze-earthworks', 'export-earthworks') and state['earthworks']['failed'])

    result = editor.state(action, lambda state: not state['busy'] and (failed(state) or state['generation'] > previous))
    assert not failed(result) and result['generation'] == previous + 1, result
    return result


def pick_wall_state(editor, eye, yaw, expected_key, rating):
    editor.command('aim', eye=eye, yaw=yaw)
    editor.command('snapshot')
    state = editor.command('pick')
    selected_wall(state, expected_key, rating)
    return state


def pick_wall(editor, eye, yaw, expected_key, rating):
    return pick_wall_state(editor, eye, yaw, expected_key, rating)['selected']


def verify_saved(path, arch, structure, arch_key, structure_key):
    saved = json.loads(path.read_bytes())
    assert saved['format'] == 'VulkanSceneRendererIfcFederation' and saved['version'] == 2, saved
    rows = {row['key']: row for row in saved['sources']}
    assert rows.keys() == {arch_key, structure_key}, rows
    for key, model, visible, unit in ((arch_key, arch, True, 0.001), (structure_key, structure, False, 1.0)):
        row = rows[key]
        reference = Path(row['path'])
        assert not reference.is_absolute() and (path.parent / reference).resolve() == model, row
        assert row['fingerprint'] == fingerprint(model), row
        assert row['metresPerSourceUnit'] == unit and row['visible'] == visible, row
        assert row['coordinateReference'].startswith('EPSG:25832'), row
        assert len(row['projectFromSourceMeters']) == 16, row
    assert saved['selection'] == {
        'sourceKey': arch_key, 'fingerprint': fingerprint(arch),
        'ifcGuid': WALL_GUID, 'ifcSourceId': WALL_SOURCE_ID}, saved
    return saved


def editor_settings(work):
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    flags = ['--hidden', '--validation', '--width', '1280', '--height', '900', '--msaa', '1',
             '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
             '--render-technique', 'deferred-raster', '--sky', 'plain',
             '--asset-cache-dir', str(work / 'cache'), '--review-recovery-dir', str(work / 'recovery')]
    return environment, flags


@contextmanager
def running_editor(probe, directory, settings, expected_revision):
    editor = ReviewEditor(probe, directory, *settings)
    try:
        verify_build(editor.command('snapshot'), expected_revision)
        yield editor
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def exercise(probe, work, expected_revision):
    models = work / 'models'
    models.mkdir()
    project = work / 'review'
    project.mkdir()
    arch = models / 'architecture-échelle.ifc'
    structure = models / 'structure-révision.ifc'
    copyfile(FIXTURES / 'federation-architecture-millimetres.ifc', arch)
    copyfile(FIXTURES / 'federation-structure-metres.ifc', structure)
    workspace = project / 'coordination-épreuve.vsrfederation'
    settings = editor_settings(work)

    with running_editor(probe, work / 'editor-create', settings, expected_revision) as first:
        one = wait_operation(first, 'add', path=str(arch), name='Architecture')
        assert len(one['objects']) == 2, one
        two = wait_operation(first, 'add', path=str(structure), name='Structure')
        arch_key, structure_key = source(two, 'Architecture')['key'], source(two, 'Structure')['key']
        check_installation(two, arch_key, structure_key)
        assert two['installedFingerprints'] == [fingerprint(arch), fingerprint(structure)], two
        assert source(two, 'Architecture')['metresPerSourceUnit'] == 0.001, two
        assert source(two, 'Structure')['metresPerSourceUnit'] == 1.0, two
        pick_wall(first, (0, 1.25, 8), 90, arch_key, 'EI 60')
        pick_wall(first, (18, 1.25, -2), 180, structure_key, 'EI 90')
        pick_wall(first, (0, 1.25, 8), 90, arch_key, 'EI 60')

        hidden = wait_operation(first, 'visibility', sourceKey=structure_key, visible=False)
        assert source(hidden, 'Structure')['status'] == 'Hidden', hidden
        assert hidden['installedFingerprints'] == [fingerprint(arch)], hidden
        assert hidden['materialCount'] <= two['materialCount'], hidden
        assert {row['sourceKey'] for row in hidden['objects']} == {arch_key}, hidden
        selected_wall(hidden, arch_key, 'EI 60')
        saved_state = wait_operation(first, 'save', path=str(workspace))
        assert Path(saved_state['workspacePath']) == workspace, saved_state
        saved = verify_saved(workspace, arch, structure, arch_key, structure_key)

    with running_editor(probe, work / 'editor-reopen', settings, expected_revision) as reopened:
        initial = reopened.command('snapshot')
        assert not initial['workspaceKey'] and not initial['objects'], initial
        restored = wait_operation(reopened, 'open', path=str(workspace))
        assert restored['workspaceKey'] == saved['key'], restored
        assert Path(restored['workspacePath']) == workspace and len(restored['sources']) == 2, restored
        assert source(restored, 'Structure')['status'] == 'Hidden', restored
        assert {row['sourceKey'] for row in restored['objects']} == {arch_key}, restored
        selected_wall(restored, arch_key, 'EI 60')
        shown = wait_operation(reopened, 'visibility', sourceKey=structure_key, visible=True)
        check_installation(shown, arch_key, structure_key)
        selected_wall(shown, arch_key, 'EI 60')
        material_count = shown['materialCount']

        unrelated_index = occurrence(shown, structure_key, WALL_SOURCE_ID)['index']
        reopened.command('capture-viewpoint', name='architecture', staleIndex=unrelated_index)
        pick_wall(reopened, (18, 1.25, -2), 180, structure_key, 'EI 90')
        reopened.command('capture-viewpoint', name='structure')
        pick_wall(reopened, (0, 1.25, 8), 90, arch_key, 'EI 60')
        hidden_again = wait_operation(reopened, 'visibility', sourceKey=structure_key, visible=False)
        assert hidden_again['materialCount'] <= material_count, hidden_again
        refused = reopened.command('restore-viewpoint', name='structure')
        assert refused['viewpointRestored'] is False, refused
        selected_wall(refused, arch_key, 'EI 60')

        shown_again = wait_operation(reopened, 'visibility', sourceKey=structure_key, visible=True)
        assert shown_again['materialCount'] == material_count, shown_again
        identical = wait_operation(reopened, 'reload', sourceKey=structure_key)
        check_installation(identical, arch_key, structure_key)
        selected_wall(identical, arch_key, 'EI 60')
        assert identical['materialCount'] == material_count, identical
        assert identical['installedFingerprints'] == shown['installedFingerprints'], identical

        before_revision = fingerprint(structure)
        old_bytes = structure.read_bytes()
        original = b'#20=IFCCARTESIANPOINT((4.,0.,0.));'
        assert old_bytes.count(original) == 1, structure
        structure.write_bytes(old_bytes.replace(original, b'#20=IFCCARTESIANPOINT((5.5,0.,0.));'))
        after_revision = fingerprint(structure)
        assert before_revision != after_revision, structure
        # If the worker reopens Architecture as part of this operation, its
        # file is unavailable. The previously installed snapshot must suffice.
        unavailable_arch = arch.with_suffix('.held-for-structure-reload')
        arch.rename(unavailable_arch)
        try:
            revised = wait_operation(reopened, 'reload', sourceKey=structure_key)
        finally:
            unavailable_arch.rename(arch)
        check_installation(revised, arch_key, structure_key, structure_wall=(12, 0, -3.5))
        selected_wall(revised, arch_key, 'EI 60')
        assert source(revised, 'Architecture')['fingerprint'] == fingerprint(arch), revised
        assert source(revised, 'Structure')['fingerprint'] == after_revision, revised
        assert source(revised, 'Structure')['projectFromSourceMeters'] == source(shown, 'Structure')[
            'projectFromSourceMeters'], revised
        assert revised['installedFingerprints'] == [fingerprint(arch), after_revision], revised
        assert revised['materialCount'] == material_count, revised
        pick_wall(reopened, (18, 1.25, -3.5), 180, structure_key, 'EI 90')
        restored_viewpoint = reopened.command('restore-viewpoint', name='architecture')
        assert restored_viewpoint['viewpointRestored'] is True, restored_viewpoint
        selected_wall(restored_viewpoint, arch_key, 'EI 60')

        structure.write_bytes(b'This deliberately corrupted test copy is not IFC STEP.\n')
        reopened.command('reload', sourceKey=structure_key)
        failed = reopened.state('failed structure reload', lambda state: not state['busy'] and state['failed'])
        assert failed['diagnostic'] and failed['generation'] == revised['generation'], failed
        assert failed['objects'] == revised['objects'] and failed['selected'] == revised['selected'], failed
        assert failed['sources'] == revised['sources'], failed
        assert failed['installedFingerprints'] == revised['installedFingerprints'], failed
        assert failed['materialCount'] == material_count, failed
        assert fingerprint(structure) != source(failed, 'Structure')['fingerprint'], failed

        reopened.command('aim', eye=[19, 12, 19], yaw=120, pitch=-25)
        screenshot = work / 'ifc-federation-after-failed-reload.png'
        reopened.command('screenshot', path=str(screenshot))
        reopened.wait('federated IFC viewport image', lambda: screenshot.is_file() and screenshot.stat().st_size > 0)
    print('Verified scoped IFC picks, surveyed alignment, restart, one-source reload, and failed-reload retention.', flush=True)


def exercise_coordination_review(probe, work, expected_revision):
    work.mkdir(parents=True)
    architecture = work / 'architecture-millimetres.ifc'
    structure = work / 'structure-metres.ifc'
    copyfile(FIXTURES / 'federation-architecture-millimetres.ifc', architecture)
    authored = (FIXTURES / 'federation-structure-metres.ifc').read_bytes()
    original = b'450012.,5409998.,25.,0.,1.,1.'
    assert authored.count(original) == 1, structure
    # The structural wall sits four metres along its rotated local X axis.
    # Put its centre on the architectural wall and preserve the survey axes.
    structure.write_bytes(authored.replace(original, b'450000.,5409996.,25.,0.,1.,1.'))
    fingerprints = [fingerprint(architecture), fingerprint(structure)]
    viewpoint = work / 'federated-clash.bcfv'
    screenshot = work / 'federated-clash.png'

    with running_editor(probe, work / 'editor', editor_settings(work), expected_revision) as editor:
        wait_operation(editor, 'add', path=str(architecture), name='Architecture')
        loaded = wait_operation(editor, 'add', path=str(structure), name='Structure')
        arch, structural = (source(loaded, name) for name in ('Architecture', 'Structure'))
        assert loaded['installedFingerprints'] == fingerprints, loaded
        assert arch['metresPerSourceUnit'] == 0.001 and structural['metresPerSourceUnit'] == 1.0, loaded
        checked = [occurrence(loaded, row['key'], WALL_SOURCE_ID) for row in (arch, structural)]
        assert checked[0]['productIdentity'] != checked[1]['productIdentity'], checked
        for wall in checked:
            assert wall['visible'] and wall['guid'] == WALL_GUID, wall
            point(wall['origin'], (0, 0, 0))

        members = [{key: wall[key] for key in ('guid', 'sourceKey', 'sourceId')} for wall in checked]
        outcome = editor.command('coordination-check', first=members[0], second=members[1])
        result = outcome['bimClash']
        assert result['status'] == 'complete' and result['checkedPairs'] == 1, result
        assert result['skippedElements'] == result['failedPairs'] == 0, result
        hit, = result['pairs']
        selected_walls = {wall['index']: wall for wall in checked}
        assert set(hit['objectIndices']) == set(selected_walls), hit
        assert len(set(hit['objects'])) == 2, hit
        assert math.isclose(hit['volume'], 0.25 * 0.25 * 2.5, abs_tol=1e-5), hit

        framed = editor.command('coordination-frame', row=0)
        assert framed['bimClash']['selected'] == 0, framed
        assert framed['selected'] == selected_walls[hit['objectIndices'][0]], framed['selected']
        assert framed['coordinationCamera'] != outcome['coordinationCamera'], framed['coordinationCamera']
        editor.command('coordination-export', row=0, path=str(viewpoint))
        editor.command('screenshot', path=str(screenshot))
        wait_for_png(editor, screenshot)

    root = ET.parse(viewpoint).getroot()
    components = root.findall('./Components/Selection/Component')
    assert [component.attrib['IfcGuid'] for component in components] == [WALL_GUID, WALL_GUID], components
    assert [component.findtext('AuthoringToolId') for component in components] == hit['objects'], hit
    companion = ET.parse(f'{viewpoint}.container.xml').getroot()
    assert companion.attrib['VisualizationSha256'] == digest(viewpoint), companion.attrib
    assert [fingerprint(architecture), fingerprint(structure)] == fingerprints
    (work / 'coordination-evidence.json').write_text(json.dumps({
        'build': loaded['build'], 'inputs': fingerprints, 'checkedOccurrences': members,
        'clash': hit, 'framedOccurrence': framed['selected'], 'camera': framed['coordinationCamera'],
        'viewpointSha256': digest(viewpoint), 'screenshotSha256': digest(screenshot),
    }, indent=2) + '\n', encoding='utf-8')
    print(f'Verified cross-discipline clash, qualified BCF selection, and {hit["volume"]:.5f} cubic metres of overlap.',
          flush=True)


def write_coordination_beams(path, revised):
    # Four separate beam crossings of the 4 m x 0.25 m wall. Renumber and
    # reverse all the STEP products in revision two, and keep the GlobalIds.
    template = (FIXTURES / 'federation-structure-metres.ifc').read_text(encoding='ascii')
    lines = [template[:template.index('#20=IFCCARTESIANPOINT')]]
    ids = []
    for slot, beam in enumerate(reversed(range(4)) if revised else range(4)):
        base = 20 + 10 * slot
        x = beam - 1.5
        y = 3.0 if beam == (1 if revised else 2) else 0.0
        height = 0.75 if revised and beam == 0 else 1.0
        guid = f'3{27 + beam:021d}'  # Beam 0 shares the architectural wall's GUID and initial STEP number.
        lines.extend([
            f'#{base}=IFCCARTESIANPOINT(({x},{y},0.5));',
            f'#{base + 1}=IFCAXIS2PLACEMENT3D(#{base},#5,#6);',
            f'#{base + 2}=IFCLOCALPLACEMENT(#13,#{base + 1});',
        ])
        if revised and beam == 3:
            # The replacement has a displayable surface but no closed solid.
            lines.extend([
                f'#{base + 3}=IFCCARTESIANPOINTLIST3D(((0.,-1.,0.),(0.,1.,0.),(0.,1.,1.),(0.,-1.,1.)));',
                f'#{base + 4}=IFCTRIANGULATEDFACESET(#{base + 3},$,.F.,((1,2,3),(1,3,4)),$);',
            ])
            representation = 'Tessellation'
        else:
            lines.extend([
                f'#{base + 3}=IFCRECTANGLEPROFILEDEF(.AREA.,$,$,0.25,2.);',
                f'#{base + 4}=IFCEXTRUDEDAREASOLID(#{base + 3},#7,#5,{height});',
            ])
            representation = 'SweptSolid'
        lines.extend([
            f"#{base + 5}=IFCSHAPEREPRESENTATION(#9,'Body','{representation}',(#{base + 4}));",
            f'#{base + 6}=IFCPRODUCTDEFINITIONSHAPE($,$,(#{base + 5}));',
            f"#{base + 7}=IFCBEAM('{guid}',$,'Beam {beam}',$,$,#{base + 2},#{base + 6},$,.BEAM.);",
        ])
        ids.append(f'#{base + 7}')
    lines.extend([
        f"#88=IFCRELCONTAINEDINSPATIALSTRUCTURE('3000000000000000000089',$,$,$,({','.join(ids)}),#14);",
        template[template.index('#60=IFCSIUNIT'):].replace('450012.,5409998.,25.,0.,1.,1.',
                                                           '450000.,5410000.,25.,1.,0.,1.'),
    ])
    path.write_text('\n'.join(lines), encoding='ascii')


def exercise_coordination_history(probe, work, expected_revision, validation_layer):
    work.mkdir(parents=True)
    architecture, structure = work / 'wall.ifc', work / 'beams.ifc'
    copyfile(FIXTURES / 'federation-architecture-millimetres.ifc', architecture)
    write_coordination_beams(structure, revised=False)
    baseline = fingerprint(structure)
    workspace, revised = work / 'before.vsrfederation', work / 'after.vsrfederation'
    archive = work / 'wall-penetration.bcfzip'
    settings = editor_settings(work)
    if validation_layer:
        settings[0]['VK_LAYER_PATH'] = str(validation_layer.resolve(strict=True))

    def event(editor, action, **fields):
        return editor.command('coordination-capture', event={'action': action, **fields})

    def report(editor, label):
        target = work / f'{label}.json'
        response = event(editor, 'report', check=check_id, path=str(target))
        data = json.loads(target.read_bytes())
        assert data['format'] == 'VulkanSceneRendererCoordinationReport', data
        assert data['check']['id'] == check_id, data
        summary, = response['coordinationChecks']
        assert summary['revision'] == data['check']['latest']['revision'], summary
        assert summary['findings'] == len(data['check']['findings']), summary
        assert summary['complete'] == data['complete'], summary
        return data, summary

    def rows_by_beam(data):
        rows = {}
        for index, row in enumerate(data['check']['findings']):
            pair = (row['current'] or row['before'])['hit']['pair']
            ids = {ref['sourceKey']: ref for ref in pair.values()}
            assert ids[arch_key]['guid'] == WALL_GUID and ids[arch_key]['sourceId'] == WALL_SOURCE_ID, ids
            beam = int(ids[beam_key]['guid'][-2:]) - 27
            assert beam not in rows and beam in range(4), ids
            rows[beam] = index, row
        return rows

    def inspect_topic(guid, steps):
        with ZipFile(archive) as topic:
            markup, = [name for name in topic.namelist() if name.endswith('/markup.bcf')]
            xml = ET.fromstring(topic.read(markup))
            assert xml.find('./Topic').attrib['Guid'] == guid, markup
            assert 'Sleeve verified' in ''.join(xml.itertext()), markup
            views = [ET.fromstring(topic.read(name)) for name in topic.namelist() if name.endswith('.bcfv')]
            pairs = set()
            for view in views:
                components = view.findall('./Components/Selection/Component')
                assert [c.attrib['IfcGuid'] for c in components] == [WALL_GUID, WALL_GUID], components
                pairs.add(frozenset(c.findtext('AuthoringToolId') for c in components))
            wall_id = f'ifc:{len(arch_key)}:{arch_key}#27'
            assert pairs == {frozenset((wall_id, f'ifc:{len(beam_key)}:{beam_key}#{step}')) for step in steps}, pairs
            if len(steps) > 1:
                assert topic.read(f'{guid}/evidence.txt') == b'Field review'

    with running_editor(probe, work / 'editor-create', settings, expected_revision) as editor:
        wait_operation(editor, 'add', path=str(architecture), name='Architecture')
        loaded = wait_operation(editor, 'add', path=str(structure), name='Structure')
        arch_key, beam_key = (source(loaded, name)['key'] for name in ('Architecture', 'Structure'))
        original = occurrence(loaded, beam_key, '#27')
        assert original['guid'] == occurrence(loaded, arch_key, '#27')['guid'] == WALL_GUID
        created = event(editor, 'create', categoryA='IFCWALL', categoryB='IFCBEAM', name='Wall penetrations')
        check_id = created['coordinationChecks'][0]['id']
        outcome = event(editor, 'run', check=check_id, wait=True)
        first, summary = report(editor, 'baseline')
        assert first['complete'] and summary['live'] and first['counts']['new'] == 3, first
        assert set(rows_by_beam(first)) == {0, 1, 3}, first
        index, row = rows_by_beam(first)[0]
        assert math.isclose(row['current']['hit']['volumeCubicMeters'], 0.0625, abs_tol=1e-6), row
        framed = event(editor, 'frame', check=check_id, result=index)
        assert framed['coordinationCamera'] != outcome['coordinationCamera'], framed
        assert framed['selected']['guid'] == WALL_GUID and framed['bimClash']['selected'] is not None, framed
        event(editor, 'review', check=check_id, result=index, disposition='accepted', note='Sleeve verified')
        event(editor, 'topic', check=check_id, result=index, path=str(archive))
        reviewed, _ = report(editor, 'reviewed')
        topic_id = rows_by_beam(reviewed)[0][1]['topicGuid']
        inspect_topic(topic_id, {27})
        wait_operation(editor, 'save', path=str(workspace))
        saved = json.loads(workspace.read_bytes())
        assert saved['version'] == 14 and saved['coordinationChecks'] == [reviewed['check']], saved

    with ZipFile(archive, 'a') as returned:
        returned.writestr(f'{topic_id}/evidence.txt', b'Field review')
    with running_editor(probe, work / 'editor-reload', settings, expected_revision) as editor:
        wait_operation(editor, 'open', path=str(workspace))
        restored, summary = report(editor, 'reopened')
        assert restored == reviewed and not summary['live'], summary
        write_coordination_beams(structure, revised=True)
        changed = wait_operation(editor, 'reload', sourceKey=beam_key)
        moved = occurrence(changed, beam_key, '#57')
        assert moved['guid'] == WALL_GUID and moved['index'] != original['index'], moved
        current = event(editor, 'run', check=check_id, wait=True)
        assert current['bimClash']['skippedElements'] == 1, current['bimClash']
        comparison, summary = report(editor, 'comparison')
        assert not comparison['complete'] and summary['live'], comparison
        assert comparison['counts'] == {'persistent': 1, 'resolved': 1, 'new': 1,
                                        'notRechecked': 1, 'needsReview': 1}, comparison
        assert comparison['check']['lastComplete'] == reviewed['check']['latest'], comparison
        rows = rows_by_beam(comparison)
        assert [rows[i][1]['lifecycle'] for i in range(4)] == ['persistent', 'resolved', 'new', 'notRechecked']
        index, row = rows[0]
        assert row['topicGuid'] == topic_id and row['needsReview'], row
        review, = row['reviews']
        assert review['disposition'] == 'accepted' and review['note'] == 'Sleeve verified', review
        assert review['evidence'] == row['before'], review
        for stage, expected in (('before', baseline), ('current', fingerprint(structure))):
            inputs = {item['sourceKey']: item for item in row[stage]['sources']}
            assert inputs[beam_key]['fingerprint'] == expected, inputs
            assert inputs[arch_key]['fingerprint'] == fingerprint(architecture), inputs
        assert math.isclose(row['current']['hit']['volumeCubicMeters'], 0.046875, abs_tol=1e-6), row
        event(editor, 'topic', check=check_id, result=index, path=str(archive))
        inspect_topic(topic_id, {27, 57})
        event(editor, 'run', check=check_id, wait=True, cancel=True)
        cancelled, summary = report(editor, 'cancelled')
        assert cancelled['check']['latest']['cancelled'] and not summary['live'], cancelled
        assert cancelled['counts']['notRechecked'] == 4 and cancelled['counts']['resolved'] == 0, cancelled
        assert cancelled['check']['lastComplete'] == reviewed['check']['latest'], cancelled
        wait_operation(editor, 'save', path=str(revised))

    structure.rename(structure.with_suffix('.offline'))
    with running_editor(probe, work / 'editor-missing', settings, expected_revision) as editor:
        opened = wait_operation(editor, 'open', path=str(revised))
        assert source(opened, 'Structure')['status'] == 'Unavailable', opened
        restored, _ = report(editor, 'restored-incomplete')
        assert restored == cancelled, restored
        event(editor, 'run', check=check_id, wait=True)
        missing, _ = report(editor, 'missing')
        assert missing['counts']['notRechecked'] == 4 and missing['counts']['resolved'] == 0, missing
        assert any(beam_key in message for message in missing['check']['latest']['diagnostics']), missing
        assert rows_by_beam(missing)[0][1]['reviews'] == [review], missing
    print('Verified two IFC revisions, all four clash states, BCF update, cancellation and missing-source reopen.',
          flush=True)


SITE_FRAME = {'horizontalReference': 'EPSG:25832', 'verticalReference': 'SITE DATUM A',
              'originMetres': [450000, 5410000, 25], 'projectXAngleDegrees': 0}


def write_revised_ifc(destination, base, vertical_reference, new_height=None):
    content = base.read_bytes()
    original = b"'EPSG:25832',$,'ETRS89',$"
    assert content.count(original) == 1, base
    content = content.replace(original, b"'EPSG:25832',$,'ETRS89','" + vertical_reference.encode('ascii') + b"'")
    if new_height is not None:
        original = b'450012.,5409998.,25.,'
        assert content.count(original) == 1, base
        content = content.replace(original, f'450012.,5409998.,{new_height},'.encode('ascii'))
    destination.write_bytes(content)


def write_survey(path, axes, *rows):
    with path.open('w', encoding='ascii', newline='\n') as output:
        output.write(f'point,{axes}\n')
        for index, row in enumerate(rows, 1):
            coordinates = ','.join(str(value) for value in row)
            output.write(f'CP{index},{coordinates}\n')


def check_site_pick(state, expected_local, vertical_reference, height_verified):
    assert state['gpuPickId'] is not None, state
    coordinates = state['pickedCoordinates']
    assert coordinates and coordinates['pickedPoint'], state
    assert coordinates['project'] == state['pickedProjectMetres'], state
    assert coordinates['horizontalReference'] == 'EPSG:25832', state
    assert coordinates['verticalReference'] == vertical_reference, state
    assert coordinates['heightVerified'] is height_verified, state
    project = coordinates['project']
    # The centre ray hits the near face of a 250 mm thick modelled wall.
    # Pixel-centre/depth quantization can shift its off-normal axes slightly.
    point(project, expected_local, tolerance=0.025)
    site = (450000 + project[0], 5410000 - project[2], 25 + project[1])
    point(coordinates['siteMetres'], site, tolerance=1e-8)
    return site


def check_residual(residual, observed, picked, compare_height, method=None):
    east, north, height = (source_value - project_value for source_value, project_value in
                           zip(observed, picked, strict=True))
    point((residual['east'], residual['north'], residual['horizontal']),
          (east, north, math.hypot(east, north)), tolerance=1e-7)
    if compare_height:
        assert math.isclose(residual['vertical'], height, abs_tol=1e-8), residual
        assert residual['verticalDiagnostic'] == (method or ''), residual
    else:
        assert residual['vertical'] is None and residual['verticalDiagnostic'], residual


def apply_site_layer(matrix, raw):
    return [math.fsum(matrix[column * 4 + row] * value for column, value in enumerate((*raw, 1)))
            for row in range(3)]


def exercise_site(probe, work, expected_revision):
    models = work / 'models'
    surveys = work / 'surveys'
    reviews = work / 'review'
    for directory in (models, surveys, reviews):
        directory.mkdir(parents=True)
    arch = models / 'architecture-datum-a.ifc'
    structure = models / 'structure-datum-b.ifc'
    write_revised_ifc(arch, FIXTURES / 'federation-architecture-millimetres.ifc', 'Site Datum A')
    write_revised_ifc(structure, FIXTURES / 'federation-structure-metres.ifc', 'Site Datum B', '70.')
    registered = surveys / 'registered-contrôle.csv'
    unknown = surveys / 'unknown-height.csv'
    converted = surveys / 'benchmarks.csv'
    other_converted = surveys / 'other-benchmarks.csv'
    survey_a = (5410000375, 450000250, 26375)  # northing, easting, height in mm
    survey_b = (5410002250, 450012375, 27000)
    unknown_a = (449999.75, 5410000.125, 80)
    converted_a = (450000.125, 5409999.75, 24)
    converted_b = (450000.625, 5410000.5, 30)
    write_survey(registered, 'northing_mm,easting_mm,height_mm', survey_a, survey_b)
    write_survey(unknown, 'easting_m,northing_m,height_m', unknown_a)
    write_survey(converted, 'easting_m,northing_m,height_m', converted_a)
    write_survey(other_converted, 'easting_m,northing_m,height_m', converted_b)
    workspace = reviews / 'site-épreuve.vsrfederation'
    switched_workspace = reviews / 'site-datum-c.vsrfederation'
    settings = editor_settings(work)
    method = 'Local benchmark transfer, control BM-27'

    with running_editor(probe, work / 'editor-site-create', settings, expected_revision) as editor:
        native = wait_operation(editor, 'add', path=str(arch), name='Architecture')
        assert native['site']['frame'] == SITE_FRAME, native
        installed = wait_operation(editor, 'add', path=str(structure), name='Structure')
        arch_row, structure_row = source(installed, 'Architecture'), source(installed, 'Structure')
        arch_key, structure_key = arch_row['key'], structure_row['key']
        check_installation(installed, arch_key, structure_key)
        for layer, datum, scale in ((arch_row, 'SITE DATUM A', 0.001), (structure_row, 'SITE DATUM B', 1.0)):
            assert layer['horizontalReference'] == 'EPSG:25832' and layer['verticalReference'] == datum, layer
            assert layer['mapMetresPerUnit'] == 1 and layer['metresPerSourceUnit'] == scale, layer
        assert 'engineering height was retained' in structure_row['sourceDiagnostic'], structure_row

        typed_frame = {**SITE_FRAME, 'horizontalReference': ' epsg : 25832 ', 'verticalReference': ' Site Datum A '}
        explicit = wait_operation(editor, 'set-site-frame', **typed_frame)
        assert explicit['site']['frame'] == SITE_FRAME, explicit

        common = {'horizontalReference': ' epsg:25832 ', 'axisOrder': 'ENH', 'metresPerUnit': 1}
        wait_operation(editor, 'add-site-layer', **{**common, 'axisOrder': 'NEH', 'metresPerUnit': 0.001},
                       name='Registered millimetres', path=str(registered), verticalReference='Site Datum A')
        wait_operation(editor, 'add-site-layer', **common, name='Unknown height', path=str(unknown),
                       verticalReference='')
        layers = wait_operation(editor, 'add-site-layer', **common, name='Converted benchmark', path=str(converted),
                                verticalReference='SITE DATUM C', heightOffsetMetres=2.5, heightMethod=method)
        assert layers['siteLayerDiagnostics'] == ['', '', ''], layers
        known, missing, offset = layers['site']['layers']
        assert known['axisOrder'] == 'NEH' and known['metresPerUnit'] == 0.001 and not missing['verticalReference'], layers
        assert offset['heightConversion'] == {'offsetMetres': 2.5, 'method': method}, offset
        point(apply_site_layer(known['projectFromSource'], survey_a), (0.25, 1.375, -0.375), tolerance=1e-8)
        point(apply_site_layer(offset['projectFromSource'], converted_a), (0.125, 1.5, 0.25), tolerance=1e-8)

        a = pick_wall_state(editor, (0, 1.25, 8), 90, arch_key, 'EI 60')
        arch_site = check_site_pick(a, (0, 1.25, 0.125), 'SITE DATUM A', True)
        wait_operation(editor, 'save-site-check', name='Same datum', layerKey=known['key'], layerCoordinates=survey_a)
        wait_operation(editor, 'save-site-check', name='Unknown datum', layerKey=missing['key'],
                       layerCoordinates=unknown_a)
        wait_operation(editor, 'save-site-check', name='Known conversion', layerKey=offset['key'],
                       layerCoordinates=converted_a)

        b = pick_wall_state(editor, (18, 1.25, -2), 180, structure_key, 'EI 90')
        struct_site = check_site_pick(b, (12.125, 1.25, -2), 'SITE DATUM B', False)
        checked = wait_operation(editor, 'save-site-check', name='Mismatched IFC datum', layerKey=known['key'],
                                 layerCoordinates=survey_b)
        residuals = checked['siteResiduals']
        check_residual(residuals[0], (450000.25, 5410000.375, 26.375), arch_site, True)
        check_residual(residuals[1], unknown_a, arch_site, False)
        check_residual(residuals[2], (450000.125, 5409999.75, 26.5), arch_site, True, method)
        check_residual(residuals[3], (450012.375, 5410002.25, 27), struct_site, False)

        published = wait_operation(editor, 'save', path=str(workspace))
        assert published['site'] == checked['site'] and published['siteResiduals'] == residuals, published
        on_disk = json.loads(workspace.read_bytes())
        assert on_disk['version'] == 2 and on_disk['site']['frame'] == SITE_FRAME, on_disk
        assert on_disk['site']['checks'] == checked['site']['checks'], on_disk
        for stored, live in zip(on_disk['sources'], (arch_row, structure_row), strict=True):
            for key in ('horizontalReference', 'verticalReference', 'mapMetresPerUnit', 'metresPerSourceUnit'):
                assert stored[key] == live[key], stored
        for stored, live, path in zip(on_disk['site']['layers'], checked['site']['layers'],
                                      (registered, unknown, converted), strict=True):
            assert not Path(stored['path']).is_absolute(), stored
            assert (workspace.parent / stored['path']).resolve() == path, stored
            assert stored['fingerprint'] == live['fingerprint'] == fingerprint(path), stored
            assert len(stored['projectFromSource']) == 16 and stored['projectFromSource'] == live['projectFromSource'], stored
            assert stored['axisOrder'] == ('northingEastingHeight' if live['axisOrder'] == 'NEH' else 'eastingNorthingHeight'), stored
        for check, expected_key, path in zip(on_disk['site']['checks'], (arch_key, arch_key, arch_key, structure_key),
                                             (arch, arch, arch, structure), strict=True):
            row = next(source for source in on_disk['sources'] if source['key'] == expected_key)
            assert check['ifcSourceKey'] == expected_key and check['ifcFingerprint'] == fingerprint(path), check
            assert check['ifcProjectFromSourceMetres'] == row['projectFromSourceMeters'], check

        other_method = 'Benchmark transfer for the second source'
        added = wait_operation(editor, 'add-site-layer', **common, name='Second converted benchmark',
                               path=str(other_converted), verticalReference='SITE DATUM B',
                               heightOffsetMetres=-1.75, heightMethod=other_method)
        other = added['site']['layers'][-1]
        offset_records = [offset['heightConversion'], {'offsetMetres': -1.75, 'method': other_method}]
        assert other['heightConversion'] == offset_records[-1], other
        shifted = wait_operation(editor, 'set-site-frame',
                                 **{**typed_frame, 'originMetres': [450000, 5410000, 26]})
        assert shifted['site']['frame'] == {**SITE_FRAME, 'originMetres': [450000, 5410000, 26]}, shifted
        assert [layer['heightConversion'] for layer in shifted['site']['layers'][-2:]] == offset_records, shifted
        point(apply_site_layer(shifted['site']['layers'][-2]['projectFromSource'], converted_a), (0.125, 0.5, 0.25))
        wait_operation(editor, 'set-site-frame', **SITE_FRAME)

        wait_operation(editor, 'save-site-check', name='Typed benchmark in Datum C', layerKey=offset['key'],
                       projectMetres=(0.125, -1, 0.25), layerCoordinates=converted_a)
        before_switch = wait_operation(editor, 'save-site-check', name='Typed benchmark in Datum B', layerKey=other['key'],
                                       projectMetres=(0.625, 5, -0.5), layerCoordinates=converted_b)
        check_residual(before_switch['siteResiduals'][-2], (*converted_a[:2], 26.5), converted_a, True, method)
        check_residual(before_switch['siteResiduals'][-1], (*converted_b[:2], 28.25), converted_b, True, other_method)

        datum_c = {**SITE_FRAME, 'verticalReference': 'SITE DATUM C'}
        editor.command('set-site-frame', **datum_c)
        rejected = editor.state('datum change without discarding offsets', lambda state: not state['busy'] and (
            state['failed'] or state['generation'] > before_switch['generation']))
        assert rejected['failed'] and rejected['generation'] == before_switch['generation'], rejected
        diagnostic = rejected['diagnostic'].lower()
        assert 'height' in diagnostic and 'conversion' in diagnostic and 'discard' in diagnostic, rejected
        for field in ('site', 'siteResiduals', 'sources', 'objects', 'installedFingerprints'):
            assert rejected[field] == before_switch[field], (field, rejected)

        switched = wait_operation(editor, 'set-site-frame', **datum_c, discardHeightConversions=True)
        assert switched['site']['frame'] == datum_c and switched['site']['checks'] == before_switch['site']['checks'], switched
        for field in ('sources', 'objects', 'installedFingerprints'):
            assert switched[field] == before_switch[field], (field, switched)
        old_layers, new_layers = before_switch['site']['layers'], switched['site']['layers']
        assert new_layers[:2] == old_layers[:2], switched
        for old, new in zip(old_layers[2:], new_layers[2:], strict=True):
            assert new == {**old, 'heightConversion': None, 'projectFromSource': new['projectFromSource']}, new
        point(apply_site_layer(new_layers[-2]['projectFromSource'], converted_a), (0.125, -1, 0.25))
        point(apply_site_layer(new_layers[-1]['projectFromSource'], converted_b), (0.625, 5, -0.5))
        assert all(result['vertical'] is None for result in switched['siteResiduals'][:4]), switched
        check_residual(switched['siteResiduals'][-2], converted_a, converted_a, True)
        check_residual(switched['siteResiduals'][-1], converted_b, converted_b, False)

        datum_saved = wait_operation(editor, 'save', path=str(switched_workspace))
        assert datum_saved['site'] == switched['site'] and datum_saved['siteResiduals'] == switched['siteResiduals'], datum_saved
        switched_disk = json.loads(switched_workspace.read_bytes())
        assert switched_disk['site']['frame'] == datum_c, switched_disk
        assert all(layer['heightConversion'] is None for layer in switched_disk['site']['layers']), switched_disk

    with running_editor(probe, work / 'editor-site-reopen', settings, expected_revision) as editor:
        datum_reopened = wait_operation(editor, 'open', path=str(switched_workspace))
        assert datum_reopened['site'] == switched['site'], datum_reopened
        assert datum_reopened['siteResiduals'] == switched['siteResiduals'], datum_reopened
        assert datum_reopened['siteLayerDiagnostics'] == ['', '', '', ''], datum_reopened
        reopened = wait_operation(editor, 'open', path=str(workspace))
        assert reopened['site'] == checked['site'] and reopened['siteResiduals'] == residuals, reopened
        assert reopened['siteLayerDiagnostics'] == ['', '', ''], reopened
        selected_wall(reopened, structure_key, 'EI 90')
        a = pick_wall_state(editor, (0, 1.25, 8), 90, arch_key, 'EI 60')
        point(check_site_pick(a, (0, 1.25, 0.125), 'SITE DATUM A', True), arch_site, tolerance=1e-4)
        b = pick_wall_state(editor, (18, 1.25, -2), 180, structure_key, 'EI 90')
        point(check_site_pick(b, (12.125, 1.25, -2), 'SITE DATUM B', False), struct_site, tolerance=1e-4)

        unknown.write_bytes(unknown.read_bytes() + b'CP2,450001,5410001,90\n')
        changed = wait_operation(editor, 'open', path=str(workspace))
        assert changed['site'] == checked['site'], changed
        known_issue, unknown_issue, converted_issue = changed['siteLayerDiagnostics']
        assert not known_issue and unknown_issue and not converted_issue, changed
        assert changed['siteResiduals'] == [residuals[0], None, residuals[2], residuals[3]], changed

    print('Verified scoped site picks, explicit datum switching, retained control checks, site reopen, and changed layer handling.', flush=True)


def terrain_row(state, key):
    return next(row for row in state['terrainLayers'] if row['key'] == key)


def visible_terrain(state):
    return {row['key'] for row in state['terrainObjects'] if row['visible']}


def terrain_pick_at(editor, project_position):
    x, y, z = project_position
    editor.command('aim', eye=(x, y + 12, z + 12), yaw=90, pitch=-45)
    editor.command('snapshot')
    return editor.command('pick')


def check_terrain_pick(state, key, project, elevation):
    selected = state['terrainSelected']
    assert state['gpuPickId'] is not None and selected and selected['key'] == key, state
    pick = state['terrainPick']
    assert pick and pick['key'] == key and pick['heightVerified'], state
    point(pick['projectMetres'], project, tolerance=3e-4)
    point(pick['siteMetres'], (450000 + project[0], 5410000 - project[2], elevation), tolerance=3e-4)
    assert math.isclose(pick['rawElevation'], elevation, rel_tol=0.0, abs_tol=3e-4), pick
    return pick


def exercise_terrain_clip(probe, work, expected_revision, validation_layer):
    original = REPO / 'examples' / 'belval' / 'belval-entrance.vsrfederation'
    workspace = json.loads(original.read_bytes())
    work.mkdir(parents=True)
    inputs = work / 'belval'
    inputs.mkdir()
    for row in workspace['sources'] + workspace['site']['layers']:
        relative = Path(row['path'])
        copyfile(original.parent / relative, inputs / relative)
    for row in workspace['sources']:
        row['visible'] = False
    workspace['selection'] = None
    staged = inputs / original.name
    staged.write_text(json.dumps(workspace, indent=2) + '\n', encoding='utf-8')
    terrain, = workspace['site']['layers']
    ground_key = terrain['key']
    east_origin, north_origin, height_origin = workspace['site']['frame']['originMetres']

    env, flags = editor_settings(work)
    if validation_layer:
        env['VK_LAYER_PATH'] = str(validation_layer.resolve(strict=True))
    flags[flags.index('--width') + 1] = '960'
    flags[flags.index('--height') + 1] = '640'
    records = {}
    with running_editor(probe, work / 'editor', (env, flags), expected_revision) as editor:
        opened = wait_operation(editor, 'open', path=str(staged))
        assert visible_terrain(opened) == {ground_key}, opened
        assert terrain_row(opened, ground_key)['validSamples'] > 0, opened

        gpu_id = None

        def aim(easting, northing, height):
            editor.command('aim', eye=(easting - east_origin, height - height_origin, north_origin - northing),
                           yaw=0, pitch=0)

        def pick(label, easting, northing, height, *, box=None, section=None, screenshot=False):
            nonlocal gpu_id
            settings = {}
            if box is not None:
                settings['box'] = box
            if section is not None:
                settings['section'] = section
            editor.command('terrain-clip', **settings)
            editor.command('snapshot')
            picked = editor.command('pick')
            expected_clip = {'box': box is not None, 'inverted': bool(box and box['invert']),
                             'section': section is not None}
            assert picked['terrainClipping'] == expected_clip, picked
            selected = picked['terrainSelected']
            assert picked['gpuPickId'] and selected and selected['key'] == ground_key, picked
            if gpu_id is None:
                gpu_id = picked['gpuPickId']
            assert picked['gpuPickId'] == gpu_id, picked
            sample = picked['terrainPick']
            assert sample and sample['key'] == ground_key and sample['heightVerified'], picked
            expected_site = (easting, northing, height)
            expected_project = (easting - east_origin, height - height_origin, north_origin - northing)
            point(sample['siteMetres'], expected_site, tolerance=.005)
            point(sample['projectMetres'], expected_project, tolerance=.005)
            assert math.isclose(sample['rawElevation'], height, rel_tol=0.0, abs_tol=.005), sample
            map_pick = picked['siteMap']['pick']
            assert map_pick and map_pick['elevationQualified'], picked
            check_map_location(map_pick, (easting, northing), tolerance=.005)
            assert math.isclose(map_pick['elevationMetres'], height, rel_tol=0.0, abs_tol=.005), map_pick
            record = {'expectedEastNorthHeight': expected_site, 'terrainPick': sample, 'siteMapPick': map_pick,
                      'gpuPickId': gpu_id, 'clipping': expected_clip}
            if screenshot:
                image = work / f'{label}.png'
                editor.command('screenshot', path=str(image))
                wait_for_png(editor, image)
                receipt = image.with_suffix('.png.capture.json')
                editor.wait(f'{label} capture receipt', receipt.is_file)
                assert json.loads(receipt.read_bytes())['source'] == 'viewport', receipt
                record['image'] = str(image)
            records[label] = record

        # Exact intersections of the surveyed triangles with an eastward ray.
        # An existing map location activates linked updates on terrain clicks.
        north, height = 63552.75, 307.15
        front, back = 64236.5382352941, 64259.5320512821
        locate_site_map(editor, (front, north))
        aim(64232.25, north, height)
        pick('unclipped', front, north, height, screenshot=True)
        pick('box', back, north, height,
             box={'min': (117., 0., -240.), 'max': (140., 20., -230.), 'invert': False}, screenshot=True)
        pick('inverted-box', back, north, height,
             box={'min': (102., 0., -240.), 'max': (117., 20., -230.), 'invert': True}, screenshot=True)

        # Each clipping rule removes a different nearer crossing on this ray.
        north, height = 63461.75, 308.55
        front, middle, back = 63924.4662162162, 63955.4166666667, 63971.4166666667
        aim(63920.25, north, height)
        box = {'min': (-181., 0., -150.), 'max': (-171., 20., -140.), 'invert': True}
        section = (1., 0., 0., 191.)
        pick('combined-box-control', front, north, height, box=box)
        pick('combined-section-control', middle, north, height, section=section)
        pick('section-and-box', back, north, height, box=box, section=section, screenshot=True)

    report = {'build': opened['build'], 'workspace': str(staged), 'terrain': ground_key,
              'validationLog': str(editor.log), 'picks': records}
    (work / 'results.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')


def expect_terrain_rollback(editor, committed, key, settings):
    editor.command('set-terrain-window', sourceKey=key, terrain=settings)
    failed = editor.state('failed terrain crop', lambda state: not state['busy'] and state['failed'])
    assert failed['diagnostic'] and failed['generation'] == committed['generation'], failed
    for field in ('site', 'terrainLayers', 'terrainObjects', 'terrainPick', 'objects', 'installedFingerprints'):
        assert failed[field] == committed[field], failed


def verify_terrain_csv(path, settings):
    west, north, width, height = settings['window']
    with path.open(encoding='ascii', newline='') as exported:
        rows = list(csv.DictReader(exported))
    assert len(rows) == width * height, len(rows)
    for index, row in enumerate(rows):
        y, x = divmod(index, width)
        x, y = west + x, north + y
        assert (int(row['column']), int(row['row'])) == (x, y), row
        assert (float(row['easting_m']), float(row['northing_m'])) == (450001 + 2*x, 5409999 - 2*y), row
        assert float(row['metres_per_elevation_unit']) == 1.0, row
        valid = (x, y) not in ((16, 7), (15, 8))
        assert int(row['valid']) == valid, row
        if valid:
            assert float(row['elevation_source_units']) == float(row['site_height_m']) == 25 + 0.5*x + 0.25*y, row
        else:
            assert row['elevation_source_units'] == row['site_height_m'] == '', row


def verify_large_terrain_crop(editor, path, registration):
    generator = TERRAIN_FIXTURES / 'make_elevation_fixture.py'
    subprocess.run([sys.executable, generator, path, '--profile', 'large'], check=True)
    terrain = {'role': 'ground', 'window': [126, 60, 8, 8]}
    state = wait_operation(editor, 'add-site-layer', **registration, name='Large raster crop', path=str(path),
                           terrain=terrain)
    layer = state['site']['layers'][-1]
    key = layer['key']
    row = terrain_row(state, key)
    info = layer['terrain']['raster']
    assert (info['width'], info['height'], info['tileWidth'], info['tileHeight']) == (2048, 2048, 128, 128), info
    assert (row['tilesRead'], row['validSamples'], row['totalSamples']) == (2, 64, 64), row
    assert 128*1024 <= row['peakWorkingBytes'] <= 192*1024, row

    wide = {**terrain, 'window': [96, 32, 64, 64]}
    wait_operation(editor, 'set-terrain-window', sourceKey=key, terrain=wide)
    editor.command('aim', eye=(255.5, 4000, 194), yaw=90, pitch=-89)
    far = terrain_row(editor.command('snapshot'), key)['displayDetail']
    near = terrain_pick_at(editor, (255.5, 79.1875, 125.5))
    check_terrain_pick(near, key, (255.5, 79.1875, 125.5), 104.1875)
    print(f'2048² terrain crop read two 128² tiles, peak {row["peakWorkingBytes"]} bytes, '
          f'far display detail {far} with exact near source height.', flush=True)


def exercise_terrain(probe, work, expected_revision, large_terrain=False):
    models = work / 'models'
    reviews = work / 'review'
    models.mkdir(parents=True)
    reviews.mkdir()
    arch = models / 'architecture-height-reference.ifc'
    ground = models / 'meyer-ground-élevation.tif'
    surface = models / 'meyer-surface.tif'
    workspace = reviews / 'terrain-épreuve.vsrfederation'
    write_revised_ifc(arch, FIXTURES / 'federation-architecture-millimetres.ifc', 'EPSG:5783')
    copyfile(TERRAIN_FIXTURES / 'ramp-cross-tile.tif', ground)
    copyfile(TERRAIN_FIXTURES / 'point-rotated.tif', surface)
    settings = editor_settings(work)
    dtm = {'role': 'ground', 'window': [14, 4, 8, 8]}
    dsm = {'role': 'surface', 'window': [2, 2, 8, 8]}
    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    expected_dtm_point = (37.5, 10.4375, 11.5)  # Sample coordinates (18.25, 5.25).
    expected_dsm_point = (11, 4.625, 13)        # Rotated sample coordinates (6.5, 5.5).

    with running_editor(probe, work / 'editor-terrain-create', settings, expected_revision) as editor:
        source_state = wait_operation(editor, 'add', path=str(arch), name='Architecture')
        arch_key = source(source_state, 'Architecture')['key']
        assert source_state['site']['frame'] == {**SITE_FRAME, 'verticalReference': 'EPSG:5783'}, source_state
        wait_operation(editor, 'add-site-layer', **registration, name='Surveyed ground DTM', path=str(ground), terrain=dtm)
        both = wait_operation(editor, 'add-site-layer', **registration, name='Roof-level DSM', path=str(surface), terrain=dsm)
        authored_ground, authored_surface = both['site']['layers']
        ground_key, surface_key = authored_ground['key'], authored_surface['key']
        assert visible_terrain(both) == {ground_key, surface_key} and len(both['objects']) == 2, both
        for layer, path, expected, point_interpretation in ((authored_ground, ground, dtm, False),
                                                             (authored_surface, surface, dsm, True)):
            assert layer['horizontalReference'] == 'EPSG:25832' and layer['verticalReference'] == 'EPSG:5783', layer
            assert layer['fingerprint']['byteSize'] == path.stat().st_size and len(layer['fingerprint']['sha256']) == 64, layer
            assert layer['terrain']['role'] == expected['role'] and layer['terrain']['window'] == expected['window'], layer
            raster = layer['terrain']['raster']
            assert raster['pixelIsPoint'] is point_interpretation and raster['hasNoData'] and raster['noData'] == -9999, layer
            assert (raster['width'], raster['height'], raster['tileWidth'], raster['tileHeight']) == (32, 16, 16, 16), layer
            assert layer['terrain']['metresPerElevationUnit'] == 1.0, layer
        ground_stats = terrain_row(both, ground_key)
        assert ground_stats['status'] == 'Loaded' and not ground_stats['diagnostic'], ground_stats
        assert (ground_stats['tilesRead'], ground_stats['cacheHits'], ground_stats['validSamples'],
                ground_stats['totalSamples']) == (2, 0, 62, 64), ground_stats
        assert 0 < ground_stats['peakWorkingBytes'] <= 64*1024, ground_stats
        assert ground_stats['columnResolutionMetres'] == ground_stats['rowResolutionMetres'] == 2.0, ground_stats
        surface_row = terrain_row(both, surface_key)
        assert (surface_row['tilesRead'], surface_row['validSamples'], surface_row['totalSamples']) == (1, 64, 64), surface_row

        pick_wall_state(editor, (0, 1.25, 8), 90, arch_key, 'EI 60')
        check_terrain_pick(terrain_pick_at(editor, expected_dtm_point), ground_key, expected_dtm_point, 35.4375)
        hole = terrain_pick_at(editor, (33, 9.75, 15))  # Central NoData sample (16, 7).
        assert hole['terrainPick'] is None and hole['terrainSelected'] is None, hole
        original_csv = reviews / 'ground-original.csv'
        wait_operation(editor, 'export-terrain', sourceKey=ground_key, path=str(original_csv))
        verify_terrain_csv(original_csv, dtm)

        hidden_ground = wait_operation(editor, 'terrain-visibility', sourceKey=ground_key, visible=False)
        assert visible_terrain(hidden_ground) == {surface_key}, hidden_ground
        assert terrain_row(hidden_ground, ground_key)['status'] == 'Hidden', hidden_ground
        assert terrain_pick_at(editor, expected_dtm_point)['terrainPick'] is None
        check_terrain_pick(terrain_pick_at(editor, expected_dsm_point), surface_key, expected_dsm_point, 29.625)
        wait_operation(editor, 'terrain-visibility', sourceKey=ground_key, visible=True)
        hidden_surface = wait_operation(editor, 'terrain-visibility', sourceKey=surface_key, visible=False)
        assert visible_terrain(hidden_surface) == {ground_key}, hidden_surface
        assert terrain_row(hidden_surface, surface_key)['status'] == 'Hidden', hidden_surface

        different_crop = {**dtm, 'window': [12, 5, 10, 7]}
        moved = wait_operation(editor, 'set-terrain-window', sourceKey=ground_key, terrain=different_crop)
        new_ground, same_surface = moved['site']['layers']
        assert new_ground['terrain']['window'] == different_crop['window'], new_ground
        assert new_ground['fingerprint'] != authored_ground['fingerprint'] and not same_surface['terrain']['visible'], moved
        stats = terrain_row(moved, ground_key)
        assert (stats['tilesRead'], stats['validSamples'], stats['totalSamples']) == (2, 68, 70), stats
        moved_csv = reviews / 'ground-cropped.csv'
        wait_operation(editor, 'export-terrain', sourceKey=ground_key, path=str(moved_csv))
        verify_terrain_csv(moved_csv, different_crop)
        picked = terrain_pick_at(editor, expected_dtm_point)
        check_terrain_pick(picked, ground_key, expected_dtm_point, 35.4375)
        expect_terrain_rollback(editor, picked, ground_key, {**dtm, 'window': [29, 4, 8, 8]})

        exact_bytes = ground.read_bytes()
        try:
            ground.write_bytes(b'This private fixture temporarily contains no TIFF imagery.\n')
            expect_terrain_rollback(editor, picked, ground_key, dtm)
        finally:
            ground.write_bytes(exact_bytes)
        wall = pick_wall_state(editor, (0, 1.25, 8), 90, arch_key, 'EI 60')
        wall_site = check_site_pick(wall, (0, 1.25, .125), 'EPSG:5783', True)
        committed = wait_operation(editor, 'save', path=str(workspace))
        saved = json.loads(workspace.read_bytes())
        assert saved['version'] == 5 and saved['selection']['ifcGuid'] == WALL_GUID, saved
        map_pick = committed['siteMap']['pick']
        check_map_location(map_pick, wall_site[:2])
        assert 'terrainLayerKey' not in map_pick['selection'], map_pick
        assert saved['site']['mapSelection'] == map_pick['selection'], saved
        for row, original, path in zip(saved['site']['layers'], committed['site']['layers'], (ground, surface), strict=True):
            assert not Path(row['path']).is_absolute() and (workspace.parent / row['path']).resolve() == path, row
            assert row['fingerprint'] == original['fingerprint'], row
            assert row['terrain'] == original['terrain'] and row['projectFromSource'] == original['projectFromSource'], row

    with running_editor(probe, work / 'editor-terrain-reopen', settings, expected_revision) as editor:
        reopened = wait_operation(editor, 'open', path=str(workspace))
        selected_wall(reopened, arch_key, 'EI 60')
        assert reopened['site'] == committed['site'] and visible_terrain(reopened) == {ground_key}, reopened
        assert reopened['siteMap']['pick']['selection'] == saved['site']['mapSelection'], reopened
        assert reopened['siteLayerDiagnostics'] == ['', ''], reopened
        reopened_stats = terrain_row(reopened, ground_key)
        assert (reopened_stats['tilesRead'], reopened_stats['validSamples'], reopened_stats['totalSamples']) == (2, 68, 70), reopened_stats
        check_terrain_pick(terrain_pick_at(editor, expected_dtm_point), ground_key, expected_dtm_point, 35.4375)
        reopened_csv = reviews / 'ground-reopened.csv'
        wait_operation(editor, 'export-terrain', sourceKey=ground_key, path=str(reopened_csv))
        assert reopened_csv.read_bytes() == moved_csv.read_bytes(), reopened_csv
        wait_operation(editor, 'terrain-visibility', sourceKey=surface_key, visible=True)
        editor.command('aim', eye=(52, 36, 47), yaw=140, pitch=-25)
        screenshot = work / 'ifc-and-surveyed-terrain.png'
        editor.command('screenshot', path=str(screenshot))
        editor.wait('IFC and terrain viewport image', lambda: screenshot.is_file() and screenshot.stat().st_size > 0)
        if large_terrain:
            verify_large_terrain_crop(editor, models / 'large-raster.tif', registration)

    native_frame = {**SITE_FRAME, 'verticalReference': 'EPSG:5783'}
    offset = 2.5
    method = 'Local benchmark transfer, control BM-27'
    raw_height = 35.4375
    datum_workspace = reviews / 'terrain-native-datum.vsrfederation'
    conversion_workspace = reviews / 'terrain-edited-conversion.vsrfederation'

    def pick_ground_datum(editor, key, offset_metres, *, qualified=True):
        x, y, z = expected_dtm_point
        project = (x, y + offset_metres, z)
        state = terrain_pick_at(editor, project)
        pick = state['terrainPick']
        assert state['gpuPickId'] is not None and pick and pick['key'] == key and pick['heightVerified'] is qualified, state
        point(pick['projectMetres'], project, tolerance=3e-4)
        point(pick['siteMetres'], (450000 + x, 5410000 - z, raw_height + offset_metres), tolerance=3e-4)
        close_number(pick['rawElevation'], raw_height, tolerance=3e-4)
        return state

    def check_conversion_profile(state, offset_metres, *, qualified):
        profile = state['siteSectionProfile']
        assert profile and not profile['diagnostic'] and profile['terrainHeightQualified'] is qualified, profile
        assert profile['verticalReference'] == SITE_FRAME['verticalReference'], profile
        close_number(profile['lengthMetres'], 10.0)
        segments = profile['terrain']
        assert segments, profile
        close_number(segments[0]['fromStationMetres'], 0.0)
        close_number(segments[-1]['toStationMetres'], 10.0)
        for segment in segments:
            for end in ('from', 'to'):
                elevation = ramp_elevation(31 + segment[end + 'StationMetres'], expected_dtm_point[2])
                close_number(segment[end + 'ElevationMetres'], elevation + offset_metres)
        return profile

    def check_conversion_csv(editor, key, filename, offset_metres):
        exported = reviews / filename
        wait_operation(editor, 'export-terrain', sourceKey=key, path=str(exported))
        with original_csv.open(encoding='ascii', newline='') as source, exported.open(encoding='ascii', newline='') as result:
            for raw, actual in zip(csv.DictReader(source), csv.DictReader(result), strict=True):
                height = actual.pop('site_height_m')
                raw.pop('site_height_m')
                assert raw == actual, actual
                if offset_metres is not None and raw['valid'] == '1':
                    close_number(float(height), float(raw['elevation_source_units']) + offset_metres)
                else:
                    assert height == '', actual

    with running_editor(probe, work / 'editor-terrain-datum', settings, expected_revision) as editor:
        wait_operation(editor, 'set-site-frame', **SITE_FRAME)
        registered = wait_operation(editor, 'add-site-layer', **registration, name='Converted ground DTM',
                                    path=str(ground), terrain=dtm, heightOffsetMetres=offset, heightMethod=method)
        layer, = registered['site']['layers']
        key = layer['key']
        assert registered['site']['frame'] == SITE_FRAME and layer['verticalReference'] == 'EPSG:5783', registered
        assert layer['heightConversion'] == {'offsetMetres': offset, 'method': method}, layer
        converted = pick_ground_datum(editor, key, offset)

        editor.command('set-site-frame', **native_frame)
        rejected = editor.state('datum change without explicit terrain conversion discard',
                                lambda state: not state['busy'] and
                                (state['failed'] or state['generation'] > converted['generation']))
        assert rejected['failed'] and 'conversion' in rejected['diagnostic'].lower(), rejected
        assert rejected['generation'] == converted['generation'], rejected
        for field in ('site', 'terrainLayers', 'terrainObjects', 'terrainPick'):
            assert rejected[field] == converted[field], rejected

        switched = wait_operation(editor, 'set-site-frame', **native_frame, discardHeightConversions=True)
        assert switched['site']['frame'] == native_frame and visible_terrain(switched) == {key}, switched
        assert switched['siteLayerDiagnostics'] == [''], switched
        native_layer, = switched['site']['layers']
        assert native_layer['heightConversion'] is None, native_layer
        assert native_layer['projectFromSource'] != layer['projectFromSource'], native_layer
        for field in ('key', 'fingerprint', 'terrain', 'horizontalReference', 'verticalReference'):
            assert native_layer[field] == layer[field], native_layer
        pick_ground_datum(editor, key, 0)
        native_csv = reviews / 'ground-native-datum.csv'
        wait_operation(editor, 'export-terrain', sourceKey=key, path=str(native_csv))
        assert native_csv.read_bytes() == original_csv.read_bytes(), native_csv

        wait_operation(editor, 'save', path=str(datum_workspace))
        saved = json.loads(datum_workspace.read_bytes())
        saved_layer, = saved['site']['layers']
        assert saved['site']['frame'] == native_frame and saved_layer['heightConversion'] is None, saved
        assert saved_layer['projectFromSource'] == native_layer['projectFromSource'], saved_layer
        reopened = wait_operation(editor, 'open', path=str(datum_workspace))
        assert reopened['site'] == switched['site'] and visible_terrain(reopened) == {key}, reopened
        pick_ground_datum(editor, key, 0)

        wait_operation(editor, 'set-site-frame', **SITE_FRAME)
        x, y, z = expected_dtm_point
        north = 5410000 - z
        raw_control = (450000 + x, north, raw_height)
        section = {'terrainLayerKey': key, 'startEastNorthMetres': [450031, north],
                   'endEastNorthMetres': [450041, north]}
        wait_operation(editor, 'set-site-section', section=section)
        wait_operation(editor, 'save-site-check', name='Terrain benchmark BM-27', layerKey=key,
                       projectMetres=(x, y, z), layerCoordinates=raw_control)
        unqualified = pick_ground_datum(editor, key, 0, qualified=False)
        unqualified_profile = check_conversion_profile(unqualified, 0, qualified=False)
        check_residual(unqualified['siteResiduals'][0], raw_control, raw_control, False)

        change_conversion = 'set-site-layer-height-conversion'
        editor.command(change_conversion, sourceKey=key, heightOffsetMetres=offset)
        rejected = editor.state('height conversion without a method', lambda state: not state['busy'] and (
            state['failed'] or state['generation'] > unqualified['generation']))
        assert rejected['failed'] and 'method' in rejected['diagnostic'].lower(), rejected
        assert rejected['generation'] == unqualified['generation'], rejected
        for field in ('site', 'terrainLayers', 'terrainObjects', 'terrainPick', 'siteResiduals', 'siteSectionProfile'):
            assert rejected[field] == unqualified[field], (field, rejected)

        applied = wait_operation(editor, change_conversion, sourceKey=key, heightOffsetMetres=offset, heightMethod=method)
        applied_layer, = applied['site']['layers']
        conversion = {'offsetMetres': offset, 'method': method}
        assert applied_layer == {**native_layer, 'heightConversion': conversion,
                                 'projectFromSource': applied_layer['projectFromSource']}, applied_layer
        assert applied_layer['projectFromSource'] != native_layer['projectFromSource'], applied_layer
        assert applied['site'] == {**unqualified['site'], 'layers': [applied_layer]}, applied
        qualified_profile = check_conversion_profile(applied, offset, qualified=True)
        assert qualified_profile['revision'] > unqualified_profile['revision'], qualified_profile
        qualified_control = (*raw_control[:2], raw_height + offset)
        check_residual(applied['siteResiduals'][0], qualified_control, raw_control, True, method)
        pick_ground_datum(editor, key, offset)
        check_conversion_csv(editor, key, 'ground-offset-edited.csv', offset)

        revised_offset = 1.25
        revised_method = 'Rechecked benchmark BM-27'
        revised = wait_operation(editor, change_conversion, sourceKey=key, heightOffsetMetres=revised_offset,
                                 heightMethod=revised_method)
        revised_layer, = revised['site']['layers']
        assert revised_layer == {**applied_layer, 'heightConversion': {
            'offsetMetres': revised_offset, 'method': revised_method},
            'projectFromSource': revised_layer['projectFromSource']}, revised_layer
        assert revised['site'] == {**applied['site'], 'layers': [revised_layer]}, revised
        check_conversion_profile(revised, revised_offset, qualified=True)
        check_residual(revised['siteResiduals'][0], (*raw_control[:2], raw_height + revised_offset),
                       raw_control, True, revised_method)
        pick_ground_datum(editor, key, revised_offset)

        wait_operation(editor, 'save', path=str(conversion_workspace))
        persisted = json.loads(conversion_workspace.read_bytes())['site']
        assert persisted['section'] == section and persisted['checks'] == unqualified['site']['checks'], persisted
        persisted_layer, = persisted['layers']
        for field in ('key', 'fingerprint', 'terrain', 'heightConversion', 'projectFromSource'):
            assert persisted_layer[field] == revised_layer[field], persisted_layer
        reopened = wait_operation(editor, 'open', path=str(conversion_workspace))
        assert reopened['site'] == revised['site'] and reopened['siteResiduals'] == revised['siteResiduals'], reopened
        check_conversion_profile(reopened, revised_offset, qualified=True)
        pick_ground_datum(editor, key, revised_offset)

        cleared = wait_operation(editor, change_conversion, sourceKey=key)
        assert cleared['site'] == unqualified['site'] and cleared['siteResiduals'] == unqualified['siteResiduals'], cleared
        check_conversion_profile(cleared, 0, qualified=False)
        pick_ground_datum(editor, key, 0, qualified=False)
        check_conversion_csv(editor, key, 'ground-offset-cleared.csv', None)

    print(f'Verified IFC with DTM/DSM, masked picks and CSV, terrain rollback/reopen, and datum conversion edits. '
          f'Two-tile crop peak {ground_stats["peakWorkingBytes"]} bytes.', flush=True)


SECTION_WEST = 27.0
SECTION_EAST = 43.0
THRESHOLD_X = 39.0
THRESHOLD_ELEVATION = 36.5


def exercise_earthworks(probe, work, expected_revision):
    work.mkdir()
    write_raster = runpy.run_path(str(TERRAIN_FIXTURES / 'make_elevation_fixture.py'))['write_raster']
    original = TERRAIN_FIXTURES / 'ramp-cross-tile.tif'
    lowered, graded = work / 'lowered.tif', work / 'graded.tif'
    write_raster(lowered, 'ramp', elevation_adjustment=lambda x, y: -0.5)
    write_raster(graded, 'ramp', elevation_adjustment=lambda x, y: 0.25 * (x - 6))
    frame = {**SITE_FRAME, 'verticalReference': 'EPSG:5783'}
    crop = {'role': 'ground', 'window': [0, 0, 12, 7]}
    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    boundary = [[450003, 5409987], [450023, 5409987], [450023, 5409997], [450003, 5409997]]
    settings = {'boundaryMetres': boundary, 'cellSizeMetres': 3.0}
    run, export = 'analyze-earthworks', 'export-earthworks'

    def compare(editor, first, second, **options):
        state = wait_operation(editor, run, existingLayerKey=first, proposedLayerKey=second,
                               **{**settings, **options})
        comparison = state['earthworks']
        result = comparison['result']
        assert not comparison['failed'] and result, comparison
        assert (result['existingLayerKey'], result['proposedLayerKey']) == (first, second), result
        return comparison

    def quantities(result, cut, fill, covered=200, unknown=0):
        for field, value in (('boundaryAreaSquareMetres', 200), ('coveredAreaSquareMetres', covered),
                             ('unknownAreaSquareMetres', unknown), ('cutCubicMetres', cut), ('fillCubicMetres', fill)):
            close_number(result[field], value)

    with running_editor(probe, work / 'editor-earthworks', editor_settings(work), expected_revision) as editor:
        wait_operation(editor, 'set-site-frame', **frame)
        layers = []
        for name, path, terrain in (('Existing ground', original, crop), ('Lowered ground', lowered, crop),
                                    ('Graded ground', graded, crop), ('Above-ground surface', graded, {**crop, 'role': 'surface'})):
            state = wait_operation(editor, 'add-site-layer', **registration, name=name, path=str(path), terrain=terrain)
            layers.append(state['site']['layers'][-1])
        existing_key, lowered_key, graded_key, surface_key = (layer['key'] for layer in layers)
        assert state['earthworks']['sources'] == [existing_key, lowered_key, graded_key], state

        cut = compare(editor, existing_key, lowered_key)
        quantities(cut['result'], 100, 0)
        close_number(cut['result']['meanDifferenceMetres'], -0.5)
        assert cut['result']['size'] == [7, 4], cut
        report = work / 'cut-report.json'
        wait_operation(editor, export, path=str(report), revision=cut['revision'])
        evidence = json.loads(report.read_text(encoding='utf-8'))
        assert (evidence['format'], evidence['version']) == ('VulkanSceneRendererTerrainEarthworks', 1), evidence
        assert evidence['settings']['boundaryEastNorthMetres'] == boundary, evidence['settings']
        assert evidence['grid']['originEastNorthMetres'] == boundary[0], evidence['grid']
        assert len(evidence['cells']) == 28, evidence['grid']
        for role, layer in zip(('existing', 'proposed'), layers):
            record = evidence['sources'][role]
            assert record['layerKey'] == layer['key'], record
            assert record['cropFingerprint']['sha256'] == layer['fingerprint']['sha256'], record
        assert evidence['sources']['existing']['cropFingerprint'] != evidence['sources']['proposed']['cropFingerprint']
        quantities(evidence['totals'], 100, 0)
        close_number(evidence['totals']['netCubicMetres'], -100)

        fill = compare(editor, lowered_key, existing_key)
        quantities(fill['result'], 0, 100)
        hidden = wait_operation(editor, 'terrain-visibility', sourceKey=lowered_key, visible=False)
        assert hidden['earthworks'] == fill, hidden['earthworks']
        quantities(compare(editor, lowered_key, existing_key, cellSizeMetres=2.5)['result'], 0, 100)
        quantities(compare(editor, existing_key, lowered_key, toleranceMetres=0.5)['result'], 0, 0)
        mixed = compare(editor, existing_key, graded_key)
        quantities(mixed['result'], 62.5, 62.5)
        close_number(mixed['result']['meanDifferenceMetres'], 0)

        editor.command(run, existingLayerKey=existing_key, proposedLayerKey=surface_key, **settings)
        rejected = editor.state(run, lambda value: not value['busy'] and value['earthworks']['failed'])
        assert rejected['earthworks']['result'] == mixed['result'], rejected['earthworks']
        assert 'ground' in rejected['earthworks']['diagnostic'], rejected['earthworks']
        recropped = wait_operation(editor, 'set-terrain-window', sourceKey=lowered_key,
                                   terrain={**crop, 'window': [0, 2, 12, 5]})
        assert recropped['earthworks']['result'] == mixed['result'], recropped['earthworks']
        partial = compare(editor, existing_key, lowered_key)
        quantities(partial['result'], 80, 0, 160, 40)

        removed = wait_operation(editor, 'remove-site-layer', sourceKey=lowered_key)
        assert removed['earthworks']['result'] is None, removed['earthworks']
        stale = work / 'stale.json'
        editor.command(export, path=str(stale), revision=partial['revision'])
        rejected = editor.state(export, lambda value: value['earthworks']['failed'])
        assert 'current' in rejected['earthworks']['diagnostic'] and not stale.exists(), rejected['earthworks']

        compare(editor, existing_key, graded_key)
        unqualified = wait_operation(editor, 'set-site-frame', **{**frame, 'verticalReference': ''})
        assert not unqualified['earthworks']['sources'] and unqualified['earthworks']['result'] is None, unqualified


def section_line(layer_key, project_z, reverse=False):
    northing = 5410000.0 - project_z
    west = [450000.0 + SECTION_WEST, northing]
    east = [450000.0 + SECTION_EAST, northing]
    return {'terrainLayerKey': layer_key, 'startEastNorthMetres': east if reverse else west,
            'endEastNorthMetres': west if reverse else east}


def ramp_elevation(project_x, project_z):
    # GeoTIFF uses 2 m cells with sample centres 1 m inside the top-left corner.
    column, row = (project_x - 1.0) / 2.0, (project_z - 1.0) / 2.0
    return 25.0 + 0.5 * column + 0.25 * row


def close_number(value, expected, tolerance=1e-8):
    assert value is not None and math.isclose(value, expected, rel_tol=0.0, abs_tol=tolerance), (value, expected)


def check_section_profile(state, line, project_z, reverse=False, qualified=True, *, ifc_qualified=None):
    assert not state['failed'] and state['site']['section'] == line, state
    profile = state['siteSectionProfile']
    assert profile and not profile['diagnostic'] and profile['terrainName'] == 'Surveyed entrance ground', profile
    assert profile['verticalReference'] == ('EPSG:5783' if qualified else ''), profile
    assert profile['terrainHeightQualified'] is qualified, profile
    assert profile['ifcHeightsQualified'] is (qualified if ifc_qualified is None else ifc_qualified), profile
    close_number(profile['lengthMetres'], 16.0)

    def project_x(station):
        return SECTION_EAST - station if reverse else SECTION_WEST + station

    terrain = profile['terrain']
    assert terrain, profile
    close_number(terrain[0]['fromStationMetres'], 0.0)
    close_number(terrain[-1]['toStationMetres'], 16.0)
    gaps = []
    prior = 0.0
    for segment in terrain:
        start, end = segment['fromStationMetres'], segment['toStationMetres']
        assert start < end and start >= prior - 1e-8, terrain
        if start - prior > 1e-8:
            gaps.append((prior, start))
        prior = end
        close_number(segment['fromElevationMetres'], ramp_elevation(project_x(start), project_z))
        close_number(segment['toElevationMetres'], ramp_elevation(project_x(end), project_z))
    # A missing raster value at (16, 7) and a mask hole at (15, 8) interrupt
    # the intersected row between sample-centre X positions 29 m and 35 m.
    assert len(gaps) == 1, gaps
    for observed, expected in zip(gaps[0], (8.0, 14.0) if reverse else (2.0, 8.0), strict=True):
        close_number(observed, expected)
    return profile


def locate_threshold(editor, profile, source_key, project_z, reverse=False, qualified=True, *,
                     source_name='', elevation=THRESHOLD_ELEVATION):
    station = SECTION_EAST - THRESHOLD_X if reverse else THRESHOLD_X - SECTION_WEST
    top = [index for index, segment in enumerate(profile['ifc'])
           if 'Entrance threshold' in segment['occurrenceLabel'] and
           (not source_name or segment['occurrenceLabel'].startswith(f'{source_name} / ')) and
           all(math.isclose(segment[field], elevation, abs_tol=1e-6)
               for field in ('fromElevationMetres', 'toElevationMetres')) and
           min(segment['fromStationMetres'], segment['toStationMetres']) - 1e-8 <= station <=
           max(segment['fromStationMetres'], segment['toStationMetres']) + 1e-8]
    assert top, profile['ifc']
    state = editor.command('locate-site-section', revision=profile['revision'], stationMetres=station,
                           elevationMetres=elevation, ifcSegment=top[0])
    assert not state['failed'] and state['selected'], state
    selected = state['selected']
    assert (selected['sourceKey'], selected['sourceId'], selected['guid']) == (
        source_key, THRESHOLD_SOURCE_ID, THRESHOLD_GUID), selected
    probe = state['siteSectionProbe']
    assert probe and 'Entrance threshold' in probe['occurrenceLabel'], probe
    close_number(probe['stationMetres'], station)
    point(probe['siteMetres'], (450000.0 + THRESHOLD_X, 5410000.0 - project_z, elevation), 1e-6)
    point(probe['projectMetres'], (THRESHOLD_X, elevation - 25.0, project_z), 1e-6)
    ground = ramp_elevation(THRESHOLD_X, project_z)
    close_number(probe['terrainElevationMetres'], ground)
    if qualified:
        close_number(probe['clearanceMetres'], elevation - ground, 1e-6)
        assert not probe['verticalDiagnostic'], probe
    else:
        assert probe['clearanceMetres'] is None and 'height reference' in probe['verticalDiagnostic'], probe
    return probe


def section_camera_settings(settings, path, *positions):
    from bim_service_routes_runtime_regression import write_camera

    write_camera(path)
    asset = json.loads(path.read_bytes())
    for node, position in zip(asset['nodes'][1:], positions):
        node['translation'] = position
        node.pop('rotation', None)
    path.write_text(json.dumps(asset), encoding='utf-8')
    env, flags = settings
    return env, [*flags, '--model', str(path), '--import-scale', '1']


def project_section_point(state, project):
    matrix = state['camera']['unjitteredViewProjColumns']
    clip = [sum(column[row] * value for column, value in zip(matrix, (*project, 1.), strict=True))
            for row in range(4)]
    assert clip[3] > 0. and 0. < clip[2] < clip[3], (clip, state)
    width, height = state['framebufferSize']
    return ((clip[0] / clip[3] * .5 + .5) * width, (.5 - clip[1] / clip[3] * .5) * height)


def require_section_point_visible(state, project):
    pixel = project_section_point(state, project)
    width, height = state['framebufferSize']
    assert state['centralFramebufferExtent'] == [width, height], state
    left, top, right, bottom = state['centralFramebuffer']
    assert left <= pixel[0] < right and top <= pixel[1] < bottom, (pixel, state)


def exercise_site_section(probe, work, expected_revision):
    work.mkdir(parents=True)
    fixture = FIXTURES / 'site-section-entrance-millimetres.ifc'
    ground = work / 'entrance-ground.tif'
    copyfile(TERRAIN_FIXTURES / 'ramp-cross-tile.tif', ground)
    workspace = work / 'entrance-section.vsrfederation'
    settings = editor_settings(work)
    frame = {**SITE_FRAME, 'verticalReference': 'EPSG:5783'}
    project_z = 15.5
    moved_z = 15.75

    with running_editor(probe, work / 'editor-section-create', settings, expected_revision) as editor:
        added = wait_operation(editor, 'add', path=str(fixture), name='Entrance IFC')
        source_key = source(added, 'Entrance IFC')['key']
        assert added['site']['frame'] == frame, added
        installed = wait_operation(editor, 'add-site-layer', name='Surveyed entrance ground', path=str(ground),
                                   horizontalReference='', verticalReference='', axisOrder='ENH', metresPerUnit=1,
                                   terrain={'role': 'ground', 'window': [12, 4, 16, 12]})
        layer_key = installed['site']['layers'][0]['key']
        original = section_line(layer_key, project_z)
        profile = check_section_profile(wait_operation(editor, 'set-site-section', section=original), original, project_z)
        measurement = locate_threshold(editor, profile, source_key, project_z)

        gap = editor.command('locate-site-section', revision=profile['revision'], stationMetres=5.0, elevationMetres=35.0)
        assert not gap['failed'], gap
        missing = gap['siteSectionProbe']
        assert missing and missing['stationMetres'] == 5.0 and not missing['occurrenceLabel'], missing
        assert missing['terrainElevationMetres'] is None and missing['clearanceMetres'] is None, missing
        assert 'unavailable' in missing['verticalDiagnostic'], missing
        point(missing['siteMetres'], (450032.0, 5410000.0 - project_z, 35.0), 1e-8)

        editor.command('aim', eye=(39.0, 22.0, 25.5), yaw=90, pitch=-45)
        near = editor.state('fine terrain display detail', lambda state: terrain_row(state, layer_key)['displayDetail'] == 0)
        editor.command('aim', eye=(39.0, 1200.0, 36.5), yaw=90, pitch=-89)
        far = editor.state('coarse terrain display detail', lambda state: terrain_row(state, layer_key)['displayDetail'] > 0)
        for receipt in (near, far):
            same_profile = check_section_profile(receipt, original, project_z)
            assert same_profile['terrain'] == profile['terrain'] and same_profile['ifc'] == profile['ifc'], receipt
        editor.command('resize-window', size=(984, 716))
        resized = editor.state('resized Windows framebuffer', lambda state: state['framebufferSize'] == [984, 716])
        resized_profile = check_section_profile(resized, original, project_z)
        assert locate_threshold(editor, resized_profile, source_key, project_z) == measurement

        reversed_line = section_line(layer_key, project_z, reverse=True)
        reversed_profile = check_section_profile(wait_operation(editor, 'set-site-section', section=reversed_line),
                                                 reversed_line, project_z, reverse=True)
        reversed_probe = locate_threshold(editor, reversed_profile, source_key, project_z, reverse=True)
        close_number(reversed_probe['clearanceMetres'], measurement['clearanceMetres'])

        moved = section_line(layer_key, moved_z)
        moved_profile = check_section_profile(wait_operation(editor, 'set-site-section', section=moved), moved, moved_z)
        moved_probe = locate_threshold(editor, moved_profile, source_key, moved_z)
        close_number(moved_probe['clearanceMetres'], 0.15625, 1e-6)
        committed = wait_operation(editor, 'save', path=str(workspace))
        saved = json.loads(workspace.read_bytes())
        assert saved['version'] == 5 and saved['site']['section'] == moved, saved
        assert saved['selection']['ifcGuid'] == THRESHOLD_GUID, saved
        map_pick = committed['siteMap']['pick']
        check_map_location(map_pick, moved_probe['siteMetres'][:2], tolerance=3e-4)
        assert 'terrainLayerKey' not in map_pick['selection'], map_pick
        assert saved['site']['mapSelection'] == map_pick['selection'], saved

    camera_path = work / 'section-cameras.gltf'
    authored_eye = [0., 2., 35.]
    visible_eye = [THRESHOLD_X, THRESHOLD_ELEVATION - 25.0, authored_eye[2]]
    reopen_settings = section_camera_settings(settings, camera_path, authored_eye, visible_eye)
    camera_digest = digest(camera_path)
    with running_editor(probe, work / 'editor-section-reopen', reopen_settings, expected_revision) as editor:
        reopened = wait_operation(editor, 'open', path=str(workspace))
        assert reopened['site'] == committed['site'] and reopened['selected']['guid'] == THRESHOLD_GUID, reopened
        assert reopened['siteMap']['pick']['selection'] == saved['site']['mapSelection'], reopened
        reopened_profile = check_section_profile(reopened, moved, moved_z)
        assert reopened_profile['terrain'] == moved_profile['terrain'] and reopened_profile['ifc'] == moved_profile['ifc']
        project = moved_probe['projectMetres']
        authored = editor.command('site-map-camera', sourceNode=1)
        assert authored['authoredCamera'] == 1, authored
        point(authored['camera']['position'], authored_eye)
        assert project_section_point(authored, project)[0] > authored['framebufferSize'][0], authored
        cleared = editor.command('pick')
        assert not cleared['selected'] and cleared['siteSectionProbe'] is None, cleared

        locked = editor.command('site-map-camera', setup='lock')
        assert locked['activeSetup'] == 'Site map camera test' and locked['authoredCamera'] == 1, locked
        assert locate_threshold(editor, reopened_profile, source_key, moved_z) == moved_probe
        blocked = editor.command('site-map-camera')
        assert blocked['activeSetup'] == locked['activeSetup'] and blocked['authoredCamera'] == 1, blocked
        assert blocked['camera'] == locked['camera'], blocked
        assert blocked['status'] == 'Deactivate the render setup before navigating the viewport.', blocked

        unlocked = editor.command('site-map-camera', setup='unlock')
        assert unlocked['activeSetup'] is None and unlocked['authoredCamera'] == 1, unlocked
        assert locate_threshold(editor, reopened_profile, source_key, moved_z) == moved_probe
        revealed = editor.command('site-map-camera')
        assert revealed['authoredCamera'] == -1 and revealed['camera'] != authored['camera'], revealed
        assert revealed['status'].startswith('Selected BIM object '), revealed
        require_section_point_visible(revealed, project)

        visible = editor.command('site-map-camera', sourceNode=2)
        assert visible['authoredCamera'] == 2, visible
        require_section_point_visible(visible, project)
        assert locate_threshold(editor, reopened_profile, source_key, moved_z) == moved_probe
        retained = editor.command('site-map-camera')
        assert retained['authoredCamera'] == 2 and retained['camera'] == visible['camera'], retained

        unresolved = wait_operation(editor, 'set-site-frame', **{**frame, 'verticalReference': ''})
        unresolved_profile = check_section_profile(unresolved, moved, moved_z, qualified=False)
        locate_threshold(editor, unresolved_profile, source_key, moved_z, qualified=False)

    assert digest(camera_path) == camera_digest
    print('Verified 16 m entrance section, exact endpoints and NoData gap, 0.1875 m threshold clearance, '
          'stable resize/LOD measurements, reversed and moved saved line, and guarded authored-camera reveal.', flush=True)


def section_geology_datasets(editor, width, count=1):
    def accepts(state):
        geology = state['siteSectionGeology']
        assert not geology['diagnostic'], geology
        result = geology['result']
        return (not geology['busy'] and result and result['halfWidth'] == width
                and len(result['datasets']) == count)

    state = editor.state('section geology projection', accepts)
    return state['siteSectionGeology']['result']['datasets']


def exercise_section_geology(probe, work, expected_revision):
    work.mkdir(parents=True)
    fixture = FIXTURES / 'site-section-entrance-millimetres.ifc'
    ground, evidence = work / 'entrance-ground.tif', work / 'field-evidence.vsrgeology'
    copyfile(TERRAIN_FIXTURES / 'ramp-cross-tile.tif', ground)
    copyfile(GEOLOGY_FIXTURES / 'entrance-geology.vsrgeology', evidence)
    workspace = work / 'section-geology.vsrfederation'
    settings = editor_settings(work)
    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    project_z = 15.5

    def check_surface(dataset, reverse=False):
        surface, = dataset['surfaces']
        assert surface['id'] == 'SURF-01' and 'independently' in surface['reference'], surface
        assert surface['scale'] == 250 and surface['uncertainty'] == 0.35, surface
        segments = sorted(surface['segments'], key=lambda segment: segment['station'][0])
        assert len(segments) == 2 and {segment['triangle'] for segment in segments} == {0, 1}, segments
        elevations = [31.65, 32.05, 32.45]
        if reverse:
            elevations.reverse()
        for index, segment in enumerate(segments):
            for actual, expected in zip(segment['station'], (8 * index, 8 * (index + 1)), strict=True):
                close_number(actual, expected)
            for actual, expected in zip(segment['height'], elevations[index:index + 2], strict=True):
                close_number(actual, expected)

    def check_holes(dataset, reverse=False):
        first, second = ({hole['id']: hole for hole in dataset['boreholes']}[key] for key in ('BH-01', 'BH-02'))
        assert len(dataset['boreholes']) == 2, dataset
        for hole, collar, station, offset in ((first, 34.5, 3, 0.25), (second, 36.75, 14, -0.75)):
            point((hole['collar'], hole['station'], hole['offset']),
                  (collar, 16 - station if reverse else station, -offset if reverse else offset), 1e-8)
            assert hole['id'] in hole['reference'], hole
        assert [(row['depth'], row['height'], row['lithology']) for row in first['intervals']] == [
            ([0, 1.25], [34.5, 33.25], 'Made ground'),
            ([1.25, 2], [33.25, 32.5], ''),
            ([2, 4.5], [32.5, 30], 'Weathered sandstone'),
            ([4.5, 5], [30, 29.5], '')], first
        assert [row['row'] is not None for row in first['intervals']] == [True, False, True, False], first
        assert [row['height'] for row in second['intervals']] == [[36.75, 34.5], [34.5, 31.5]], second

    with running_editor(probe, work / 'editor-geology-create', settings, expected_revision) as editor:
        wait_operation(editor, 'add', path=str(fixture), name='Entrance IFC')
        installed = wait_operation(editor, 'add-site-layer', name='Surveyed entrance ground', path=str(ground),
                                   **registration, terrain={'role': 'ground', 'window': [12, 4, 16, 12]})
        terrain_key = installed['site']['layers'][0]['key']
        linked = wait_operation(editor, 'add-site-layer', name='Entrance geology', path=str(evidence),
                                **registration, geology=True)
        source_row, = linked['siteSectionGeology']['sources']
        geology_key = source_row['key']
        assert source_row['available'] and source_row['fingerprint'] == fingerprint(evidence), source_row
        assert any('BH-03D' in item['record'] and 'unsupported' in item['message']
                   for item in source_row['records']), source_row
        line = {**section_line(terrain_key, project_z), 'geologyHalfWidthMetres': 1.0}
        state = wait_operation(editor, 'set-site-section', section=line)
        profile = check_section_profile(state, line, project_z)
        assert profile['ifc'] and profile['terrain'], profile
        dataset, = section_geology_datasets(editor, 1.0)
        assert dataset['layerKey'] == geology_key and not dataset['diagnostic'], dataset
        check_holes(dataset)
        check_surface(dataset)

        editor.command('aim', eye=(39.0, 1200.0, 36.5), yaw=90, pitch=-89)
        editor.command('resize-window', size=(984, 716))
        editor.state('far and resized view', lambda value: value['framebufferSize'] == [984, 716] and
                     terrain_row(value, terrain_key)['displayDetail'] > 0)
        assert section_geology_datasets(editor, 1.0) == [dataset]
        wait_operation(editor, 'set-site-section', section={**line, 'geologyHalfWidthMetres': 0.5})
        narrow, = section_geology_datasets(editor, 0.5)
        assert narrow['boreholes'] == [next(hole for hole in dataset['boreholes'] if hole['id'] == 'BH-01')], narrow
        assert narrow['surfaces'] == dataset['surfaces'], narrow
        reversed_line = {**section_line(terrain_key, project_z, reverse=True), 'geologyHalfWidthMetres': 1.0}
        wait_operation(editor, 'set-site-section', section=reversed_line)
        reverse, = section_geology_datasets(editor, 1.0)
        check_holes(reverse, reverse=True)
        check_surface(reverse, reverse=True)
        wait_operation(editor, 'set-site-section', section=line)
        assert section_geology_datasets(editor, 1.0) == [dataset]

        context = wait_operation(editor, 'add-site-layer', name='Regional geology',
                                 path=str(GEOLOGY_FIXTURES / 'regional-geology.geojson'),
                                 **{**registration, 'horizontalReference': 'EPSG:25832'},
                                 map={'kind': 'vector', 'regionalGeology': True, 'sourceScale': '1:25,000'})
        context = wait_site_map_preview(editor, context)
        assert not context['siteMap']['draped'], context
        picked = locate_site_map(editor, [450034, 5409984.5])
        assert picked['regionalGeology'] and picked['featureName'] == 'synthetic-regional-unit', picked
        assert section_geology_datasets(editor, 1.0) == [dataset]

        committed = wait_operation(editor, 'save', path=str(workspace))
        saved = json.loads(workspace.read_bytes())
        assert saved['version'] == 6 and saved['site']['section'] == line, saved
        assert saved['site']['layers'][1]['kind'] == 'geology', saved
        assert saved['site']['layers'][1]['path'] == evidence.name, saved
        assert saved['site']['layers'][2]['map']['regionalGeology'], saved

    with running_editor(probe, work / 'editor-geology-reopen', settings, expected_revision) as editor:
        reopened = wait_operation(editor, 'open', path=str(workspace))
        assert reopened['site'] == committed['site'], reopened
        assert section_geology_datasets(editor, 1.0) == [dataset]
        change_conversion = 'set-site-layer-height-conversion'
        geology_layer = reopened['site']['layers'][1]
        editor.command(change_conversion, sourceKey=geology_key, heightOffsetMetres=1.25,
                       heightMethod='Surveyed benchmark BM-27')
        rejected = editor.state('conversion between matching datums', lambda state: not state['busy'] and (
            state['failed'] or state['generation'] > reopened['generation']))
        assert rejected['failed'] and 'different named' in rejected['diagnostic'], rejected
        assert rejected['generation'] == reopened['generation'] and rejected['site'] == reopened['site'], rejected

        alternate_frame = {**reopened['site']['frame'], 'verticalReference': 'SITE DATUM A'}
        unmatched = wait_operation(editor, 'set-site-frame', **alternate_frame)
        unavailable, = section_geology_datasets(editor, 1.0)
        assert unavailable['layerKey'] == geology_key and unavailable['diagnostic'], unavailable
        assert unavailable['boreholes'] == unavailable['surfaces'] == [], unavailable

        applied = wait_operation(editor, change_conversion, sourceKey=geology_key, heightOffsetMetres=1.25,
                                 heightMethod='Surveyed benchmark BM-27')
        updated = applied['site']['layers'][1]
        assert updated == {**geology_layer, 'heightConversion': {
            'offsetMetres': 1.25, 'method': 'Surveyed benchmark BM-27'},
            'projectFromSource': updated['projectFromSource']}, updated
        assert applied['site']['section'] == line, applied
        converted, = section_geology_datasets(editor, 1.0)
        assert converted['layerKey'] == geology_key and not converted['diagnostic'], converted
        for before, after in zip(dataset['boreholes'], converted['boreholes'], strict=True):
            assert before['id'] == after['id'] and before['station'] == after['station'], after
            close_number(after['collar'], before['collar'] + 1.25)
            for old_interval, new_interval in zip(before['intervals'], after['intervals'], strict=True):
                assert new_interval['depth'] == old_interval['depth'], new_interval
                assert new_interval['height'] == [height + 1.25 for height in old_interval['height']], new_interval
        before_surface, = dataset['surfaces']
        after_surface, = converted['surfaces']
        for before, after in zip(before_surface['segments'], after_surface['segments'], strict=True):
            assert before['station'] == after['station'], after
            for earlier, current in zip(before['height'], after['height'], strict=True):
                close_number(current, earlier + 1.25)

        cleared = wait_operation(editor, change_conversion, sourceKey=geology_key)
        assert cleared['site'] == unmatched['site'], cleared
        assert section_geology_datasets(editor, 1.0) == [unavailable]

        original = evidence.read_bytes()
        try:
            evidence.write_bytes(original + b'\n')
            stale = wait_operation(editor, 'open', path=str(workspace))['siteSectionGeology']
            assert stale['result'] is None and not stale['busy'], stale
            link, = stale['sources']
            assert not link['available'] and 'registered revision' in link['diagnostic'], link
        finally:
            evidence.write_bytes(original)

    print('Geology replay verified vertical logs, a clipped horizon, regional context, corridor changes, '
          'in-place conversion and removal, and a stale source.', flush=True)


def exercise_section_survey(probe, work, expected_revision):
    work.mkdir(parents=True)
    fixture = FIXTURES / 'site-section-entrance-millimetres.ifc'
    ground = work / 'entrance-ground.tif'
    copyfile(TERRAIN_FIXTURES / 'ramp-cross-tile.tif', ground)
    measured = work / 'measured-section.xyz'
    registration = work / 'measured-section.vsrsurvey'
    workspace = work / 'survey-section.vsrfederation'
    report = work / 'section-observations.csv'
    matched_report = work / 'section-matched-only.csv'
    camera_path = work / 'survey-section-camera.gltf'
    authored_eye = [0., 2., 35.]
    settings = section_camera_settings(editor_settings(work), camera_path, authored_eye)
    camera_digest = digest(camera_path)
    frame = {**SITE_FRAME, 'verticalReference': 'EPSG:5783'}
    z = 15.5
    half_width = 0.75

    def y_at(x, residual):
        return ramp_elevation(x, z) - 25.0 + residual

    # These project-space XYZ are independent of the editor's interpolation.
    rows = [(SECTION_WEST, y_at(SECTION_WEST, 0.30), z - half_width),
            (SECTION_EAST, y_at(SECTION_EAST, -0.22), z + half_width),
            (THRESHOLD_X, THRESHOLD_ELEVATION - 25.0 + 0.020, z - 0.05),
            (32.0, 10.0, z),
            (38.0, 11.0, z + half_width + 0.0001),
            (SECTION_WEST - 0.0001, 9.5, z),
            (SECTION_EAST + 0.0001, 11.0, z)]
    measured.write_text(''.join(' '.join(format(value, '.17g') for value in row) + '\n' for row in rows), encoding='ascii')
    pose = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, *rows[0], 1]

    def projected(editor, name, updated_from=None, has_deviation=None):
        def accepts(state):
            snapshot = state['siteSectionSurvey']
            result = snapshot['result']
            if snapshot['diagnostic']:
                raise AssertionError(snapshot)
            return (result is not None and (updated_from is None or snapshot['revision'] != updated_from) and
                    (has_deviation is None or result['hasDeviation'] == has_deviation))
        current = editor.state(name, accepts)
        snapshot = current['siteSectionSurvey']
        return current, snapshot['result']

    with running_editor(probe, work / 'editor-create', settings, expected_revision) as editor:
        added = wait_operation(editor, 'add', path=str(fixture), name='Entrance IFC')
        source_key = source(added, 'Entrance IFC')['key']
        loaded = wait_operation(editor, 'add-site-layer', name='Surveyed entrance ground', path=str(ground),
                                horizontalReference='', verticalReference='', axisOrder='ENH', metresPerUnit=1,
                                terrain={'role': 'ground', 'window': [12, 4, 16, 12]})
        layer_key = loaded['site']['layers'][0]['key']
        corridor = {**section_line(layer_key, z), 'surveyHalfWidthMetres': half_width}
        wait_operation(editor, 'set-site-section', section=corridor)
        imported = wait_operation(editor, 'import-survey', path=str(measured), sourceKey=source_key,
                                  surveyProfile={'axes': 'xyz-y-up', 'metresPerUnit': 1.0})
        assert imported['siteSectionSurvey']['result'] is None, imported
        wait_operation(editor, 'set-survey-pose', surveyTransform=pose)
        original_state, original = projected(editor, 'known registered section observations', has_deviation=False)
        assert original['count'] == original['plotCount'] == 4 and original['halfWidthMetres'] == half_width, original
        assert original['terrainResidualQualified'] and all(not row['ifcMatch'] for row in original['observations']), original
        assert [row['sampleIndex'] for row in original['observations']] == [0, 1, 2, 3], original
        assert sum(original['stationCounts']) == 4 and original['stationCounts'][40] == 0, original['stationCounts']
        assert original['stationCounts'][0] == original['stationCounts'][-1] == 1, original['stationCounts']
        for index, station, lateral in ((0, 0, half_width), (1, 16, -half_width), (2, 12, 0.05), (3, 5, 0)):
            observation = original['observations'][index]
            point(observation['projectMetres'], rows[index], 1e-10)
            assert observation['originalXyz'] == list(rows[index]), observation
            close_number(observation['stationMetres'], station)
            close_number(observation['lateralOffsetMetres'], lateral)
            close_number(observation['elevationMetres'], rows[index][1] + 25.0)
        for index, residual in ((0, 0.30), (1, -0.22), (2, 0.2075)):
            close_number(original['observations'][index]['terrainResidualMetres'], residual)
        gap = original['observations'][3]
        assert gap['terrainElevationMetres'] is None and gap['terrainResidualMetres'] is None, gap

        wait_operation(editor, 'analyze-survey-deviation', sourceKey=source_key, deviationDisplay='original',
                       deviationSettings={'toleranceMetres': 0.01, 'coverageRadiusMetres': 0.10,
                                          'searchRadiusMetres': 0.25, 'ambiguityMetres': 0.002})
        ready, enriched = projected(editor, 'IFC matches in survey section', has_deviation=True)
        witness = enriched['observations'][2]
        assert enriched['deviationPlotCount'] == 1, enriched
        assert witness['ifcMatch']['globalId'] == THRESHOLD_GUID and not witness['ifcMatch']['ambiguous'], witness
        close_number(witness['ifcMatch']['distanceMetres'], 0.02, 2e-6)
        close_number(witness['terrainResidualMetres'], 0.2075)
        revision = {'revision': ready['siteSectionProfile']['revision'], 'surveyRevision': ready['siteSectionSurvey']['revision']}
        authored = editor.command('site-map-camera', sourceNode=1)
        assert authored['authoredCamera'] == 1, authored
        point(authored['camera']['position'], authored_eye)
        project = witness['projectMetres']
        assert project_section_point(authored, project)[0] > authored['framebufferSize'][0], authored

        locked = editor.command('site-map-camera', setup='lock')
        assert locked['activeSetup'] == 'Site map camera test' and locked['authoredCamera'] == 1, locked
        editor.command('locate-site-section', surveySampleIndex=2, **revision)
        blocked = editor.command('site-map-camera')
        assert blocked['activeSetup'] == locked['activeSetup'] and blocked['authoredCamera'] == 1, blocked
        assert blocked['camera'] == locked['camera'], blocked
        assert blocked['status'] == 'Deactivate the render setup before navigating the viewport.', blocked

        unlocked = editor.command('site-map-camera', setup='unlock')
        assert unlocked['activeSetup'] is None and unlocked['authoredCamera'] == 1, unlocked
        framed = editor.command('locate-site-section', surveySampleIndex=2, **revision)
        assert not framed['failed'] and framed['selected'] == ready['selected'], framed
        assert framed['siteSectionProbe'] == ready['siteSectionProbe'], framed
        after = editor.command('site-map-camera')
        assert after['authoredCamera'] == -1 and after['camera'] != authored['camera'], after
        assert after['status'] != blocked['status'], after
        require_section_point_visible(after, project)
        outside = editor.command('locate-site-section', surveySampleIndex=4, **revision)
        assert outside['failed'] and 'outside the current section corridor' in outside['diagnostic'], outside

        exported = wait_operation(editor, 'export-site-section-survey', path=str(report), **revision)
        export_revision = {'revision': exported['siteSectionProfile']['revision'],
                           'surveyRevision': exported['siteSectionSurvey']['revision']}
        wait_operation(editor, 'export-site-section-survey', path=str(matched_report), matchedOnly=True, **export_revision)

        def read_csv(path):
            with path.open(encoding='utf-8', newline='') as source_file:
                metadata, *observations = csv.DictReader(source_file)
            assert metadata['record_type'] == 'metadata', metadata
            assert all(row['record_type'] == 'observation' for row in observations), observations
            return json.loads(metadata['metadata_json']), observations

        metadata, observations = read_csv(report)
        assert metadata['format'] == 'VulkanSceneRendererSurveySection' and metadata['version'] == 1, metadata
        assert metadata['section']['surveyHalfWidthMetres'] == half_width, metadata
        assert metadata['section']['startEastNorthMetres'] == corridor['startEastNorthMetres'], metadata
        assert metadata['section']['endEastNorthMetres'] == corridor['endEastNorthMetres'], metadata
        assert metadata['terrain']['residualQualified'] and metadata['siteFrame'] == frame, metadata
        assert metadata['ifcAnalysisSettings']['searchRadiusMetres'] == 0.25, metadata
        assert [int(row['sample_index']) for row in observations] == [0, 1, 2, 3], observations
        matched_metadata, matched = read_csv(matched_report)
        assert matched_metadata['selection'] == 'corridor-with-ifc-candidate', matched_metadata
        assert [int(row['sample_index']) for row in matched] == [2], matched
        evidence = observations[2]
        assert evidence['ifc_global_id'] == THRESHOLD_GUID and evidence['ifc_match_status'] == 'unique', evidence
        close_number(float(evidence['station_m']), 12.0)
        close_number(float(evidence['survey_minus_terrain_m']), 0.2075)
        close_number(float(evidence['ifc_unsigned_distance_m']), 0.020, 2e-6)
        assert not observations[3]['survey_minus_terrain_m'] and not observations[3]['ifc_unsigned_distance_m'], observations[3]
        assert metadata['registration']['surveyFingerprint'] == fingerprint(measured), metadata
        assert metadata['registration']['target']['fingerprint'] == fingerprint(fixture), metadata

        wait_operation(editor, 'save-survey', path=str(registration))
        wait_operation(editor, 'save', path=str(workspace))
        saved = json.loads(workspace.read_bytes())
        assert saved['site']['section'] == corridor, saved

        hidden = wait_operation(editor, 'survey-visibility', visible=False)
        assert hidden['siteSectionSurvey']['revision'] == revision['surveyRevision'], hidden
        assert hidden['siteSectionSurvey']['result'] == enriched, hidden

        relocated_ifc = work / 'relocated-entrance.ifc'
        copyfile(fixture, relocated_ifc)
        wait_operation(editor, 'reload', sourceKey=source_key, path=str(relocated_ifc))
        relinked, relink_result = projected(editor, 'relocated identical IFC keeps the survey binding',
                                           revision['surveyRevision'], True)
        assert relink_result == enriched, relink_result
        relink_report = work / 'section-relinked.csv'
        wait_operation(editor, 'export-site-section-survey', path=str(relink_report),
                       revision=relinked['siteSectionProfile']['revision'],
                       surveyRevision=relinked['siteSectionSurvey']['revision'])
        reloc_metadata, reloc_rows = read_csv(relink_report)
        assert (work / reloc_metadata['registration']['target']['ifcPath']).resolve() == relocated_ifc, reloc_metadata
        assert reloc_metadata['registration']['target']['fingerprint'] == fingerprint(fixture), reloc_metadata
        assert reloc_rows == observations, reloc_rows

        reverse = {**section_line(layer_key, z, reverse=True), 'surveyHalfWidthMetres': half_width}
        wait_operation(editor, 'set-site-section', section=reverse)
        reversed_state, reversed_rows = projected(editor, 'reversed survey section',
                                                  relinked['siteSectionSurvey']['revision'], True)
        reversed_witness = reversed_rows['observations'][2]
        close_number(reversed_witness['stationMetres'], 4.0)
        close_number(reversed_witness['lateralOffsetMetres'], -0.05)
        close_number(reversed_witness['terrainResidualMetres'], 0.2075)
        rejected = editor.command('locate-site-section', surveySampleIndex=2, **revision)
        assert rejected['failed'] and 'changed' in rejected['diagnostic'], rejected

        wait_operation(editor, 'set-site-frame', **{**frame, 'verticalReference': ''})
        _, unresolved = projected(editor, 'unqualified terrain residual suppression',
                                  reversed_state['siteSectionSurvey']['revision'], True)
        assert not unresolved['terrainResidualQualified'] and unresolved['observations'][2]['ifcMatch'], unresolved
        assert all(row['terrainResidualMetres'] is None for row in unresolved['observations']), unresolved
        assert original_state['siteSectionSurvey']['revision'] != revision['surveyRevision']

    with running_editor(probe, work / 'editor-reopen', settings, expected_revision) as editor:
        reopened = wait_operation(editor, 'open', path=str(workspace))
        assert reopened['site']['section'] == corridor and reopened['siteSectionSurvey']['result'] is None, reopened
        wait_operation(editor, 'open-survey', path=str(registration), sourceKey=source_key)
        _, restored = projected(editor, 'saved corridor and exact survey pose reopened', has_deviation=False)
        assert restored == original, restored

    assert digest(camera_path) == camera_digest
    print('Survey section replay verified both closed corridor edges and endpoints, rejected nearby outside points, '
          'an unobserved station bin and a separate terrain NoData gap, 20 mm IFC distance and 207.5 mm terrain residual, '
          'qualified datum handling, reversal, guarded authored-camera framing, CSV provenance and saved corridor reopen.',
          flush=True)


def wait_site_map_preview(editor, state):
    if not state['siteMap']['textureId'] and not state['siteMap']['diagnostic']:
        state = editor.state('site map preview texture', lambda sample:
                             sample['siteMap']['textureId'] or sample['siteMap']['diagnostic'])
    assert state['siteMap']['textureId'] and not state['siteMap']['diagnostic'], state
    return state


def locate_site_map(editor, east_north, tolerance=0.0):
    state = editor.command('locate-site-map', siteMapLocate={
        'eastNorthMetres': east_north, 'toleranceMetres': tolerance})
    assert not state['failed'] and state['siteMap']['pick'], state
    return state['siteMap']['pick']


def check_map_location(pick, east_north, layer_key='', feature_key='', tolerance=1e-8):
    selected = pick['selection']
    assert (selected['layerKey'], selected['featureKey']) == (layer_key, feature_key), pick
    assert all(math.isclose(actual, expected, rel_tol=0, abs_tol=tolerance)
               for actual, expected in zip(selected['eastNorthMetres'], east_north, strict=True)), pick


def exercise_site_map_rotated_nodata(probe, work, expected_revision, validation_layer):
    work.mkdir(parents=True)
    terrain = work / 'rotated-nodata-edge.tif'
    original = (TERRAIN_FIXTURES / 'point-rotated.tif').read_bytes()
    # Keep the real tiled BigTIFF and its NoData sample at source column 16, row 7.
    # Rotating and shearing the grid puts that sample exactly on the crop's first column.
    old_transform = pack('>16d', 0, 2, 0, 450000, -2, 0, 0, 5410000, 0, 0, 0, 0, 0, 0, 0, 1)
    new_transform = pack('>16d', .5, .1, 0, 64122.55, .2, -.4, 0, 63316.41, 0, 0, 0, 0, 0, 0, 0, 1)
    assert original.count(old_transform) == 1, 'Expected exactly one ModelTransformation in the terrain fixture'
    terrain.write_bytes(original.replace(old_transform, new_transform))

    frame = {**SITE_FRAME, 'verticalReference': 'EPSG:5783', 'originMetres': [64131, 63317, 25]}
    crop = {'role': 'ground', 'window': [16, 6, 8, 8]}
    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    probes = {
        'edgeNoData': (64131.25, 63316.81),       # Crop sample (0, 1), NoData.
        'outside': (64131.20, 63316.79),          # Crop sample (-0.1, 1), beyond the first column.
        'validInterior': (64132.45, 63316.41),    # Crop sample (2, 3), elevation 36.25 m.
    }
    env, flags = editor_settings(work)
    if validation_layer:
        env['VK_LAYER_PATH'] = str(validation_layer.resolve(strict=True))
    with running_editor(probe, work / 'editor', (env, flags), expected_revision) as editor:
        wait_operation(editor, 'set-site-frame', **frame)
        registered = wait_operation(editor, 'add-site-layer', **registration, name='Rotated ground DTM',
                                    path=str(terrain), terrain=crop)
        layer, = registered['site']['layers']
        row = terrain_row(registered, layer['key'])
        assert row['status'] == 'Loaded' and (row['totalSamples'], row['validSamples']) == (64, 63), row
        assert visible_terrain(registered) == {layer['key']}, registered['terrainObjects']
        picks = {label: locate_site_map(editor, coords) for label, coords in probes.items()}

    result = {'build': registered['build'], 'terrain': str(terrain), 'crop': crop, 'requested': probes,
              'validationLog': str(editor.log), 'picks': picks}
    report = work / 'results.json'
    report.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    for label, coords in probes.items():
        check_map_location(picks[label], coords, tolerance=0)
    for label in ('edgeNoData', 'outside'):
        pick = picks[label]
        assert pick['elevationMetres'] is None and not pick['elevationQualified'], pick
    assert picks['outside']['terrainStatus'] == 'Outside terrain coverage', picks['outside']
    valid = picks['validInterior']
    assert valid['terrainStatus'] == 'Elevation available' and valid['elevationQualified'], valid
    close_number(valid['elevationMetres'], 36.25)
    assert picks['edgeNoData']['terrainStatus'] == 'Elevation NoData', (
        f'The masked rotated raster edge was classified as {picks["edgeNoData"]["terrainStatus"]}. See {report}')
    print(f'Verified rotated Site Map NoData edge, outside and valid interior controls. Evidence {report}', flush=True)


def exercise_site_review(probe, work, expected_revision):
    bundle = work / 'original'
    bundle.mkdir(parents=True)
    workspace_name = 'entrance-review.vsrfederation'
    model = bundle / 'site-section-entrance-millimetres.ifc'
    unqualified_model = bundle / 'entrance-unknown-height.ifc'
    ground = bundle / 'ramp-cross-tile.tif'
    image = bundle / 'site-orthophoto.png'
    geology = bundle / 'entrance-geology.vsrgeology'
    for path, fixtures in ((model, FIXTURES), (ground, TERRAIN_FIXTURES), (image, MAP_FIXTURES),
                           (image.with_suffix('.pgw'), MAP_FIXTURES), (geology, GEOLOGY_FIXTURES)):
        copyfile(fixtures / path.name, path)
    # Keep the second entrance at the same station but raise the geometry so
    # the two independently selectable cuts do not overlap in the profile.
    authored = model.read_bytes()
    assert authored.count(b"'EPSG:5783'") == 1 and authored.count(b',11250.));') == 3
    unqualified_model.write_bytes(authored.replace(b"'EPSG:5783'", b'$').replace(b',11250.));', b',12250.));'))

    settings = editor_settings(work)
    frame = {**SITE_FRAME, 'verticalReference': 'EPSG:5783'}
    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    project_z = 15.5

    def verify(editor, state, line, raster_key, geology_key):
        state = wait_site_map_preview(editor, state)
        assert state['site']['frame'] == frame and state['siteMap']['draped'], state
        known = source(state, 'Known-height entrance')
        unknown = source(state, 'Unresolved-height entrance')
        assert known['placed'] and unknown['placed'] and known['key'] != unknown['key'], state['sources']
        assert known['verticalReference'] == frame['verticalReference'] and not unknown['verticalReference'], state['sources']
        assert 'vertical reference' in unknown['sourceDiagnostic'], unknown
        assert known['fingerprint'] == fingerprint(Path(known['path'])), known
        assert unknown['fingerprint'] == fingerprint(Path(unknown['path'])), unknown

        profile = check_section_profile(state, line, project_z, ifc_qualified=False)
        ground_key = line['terrainLayerKey']
        map_row, = state['siteMap']['layers']
        assert map_row['key'] == raster_key and map_row['available'] and map_row['kind'] == 'imagery', map_row
        east = 37.5
        control = (450000.0 + east, 5410000.0 - project_z)
        elevation = ramp_elevation(east, project_z)
        project = (east, elevation - 25.0, project_z)
        plan = locate_site_map(editor, control)
        check_map_location(plan, control)
        assert (plan['imageryName'], plan['imageryStatus'], plan['imagePixel']) == (
            'Entrance orthophoto', 'Orthophoto covered', [2, 4]), plan
        assert plan['elevationQualified'], plan
        close_number(plan['elevationMetres'], elevation)
        point(plan['projectMetres'], project)

        located = editor.command('locate-site-section', revision=profile['revision'],
                                 stationMetres=east - SECTION_WEST, elevationMetres=0.0)
        sample = located['siteSectionProbe']
        assert not located['failed'] and not sample['verticalDiagnostic'], located
        point(sample['siteMetres'], (*control, elevation))
        picked = terrain_pick_at(editor, project)
        check_terrain_pick(picked, ground_key, project, elevation)
        marker = picked['siteMap']['pick']
        check_map_location(marker, control, tolerance=3e-4)
        assert marker['imagePixel'] == plan['imagePixel'], marker

        gap = locate_site_map(editor, (450033.0, control[1]))
        assert gap['terrainStatus'] == 'Elevation NoData' and gap['elevationMetres'] is None, gap
        assert gap['imageryStatus'] == 'Orthophoto covered', gap
        unresolved = locate_threshold(editor, profile, unknown['key'], project_z, qualified=False,
                                      source_name=unknown['name'], elevation=THRESHOLD_ELEVATION + 1.0)
        clearance = locate_threshold(editor, profile, known['key'], project_z, source_name=known['name'])
        close_number(clearance['clearanceMetres'], 0.1875, 1e-6)
        assert locate_site_map(editor, control) == plan

        geology_source, = state['siteSectionGeology']['sources']
        assert geology_source['key'] == geology_key and geology_source['available'], geology_source
        geology_path = next(layer['path'] for layer in state['site']['layers'] if layer['key'] == geology_key)
        assert geology_source['fingerprint'] == fingerprint(Path(geology_path)), geology_source
        dataset, = section_geology_datasets(editor, 1.0)
        assert dataset['layerKey'] == geology_key and not dataset['diagnostic'], dataset
        first, second = sorted(dataset['boreholes'], key=lambda hole: hole['id'])
        assert (first['id'], second['id']) == ('BH-01', 'BH-02'), dataset
        assert first['intervals'][1]['row'] is None and first['intervals'][1]['height'] == [33.25, 32.5], first
        surface, = dataset['surfaces']
        assert surface['id'] == 'SURF-01' and len(surface['segments']) == 2, surface
        return {'frame': frame, 'section': line, 'terrain': profile['terrain'], 'ifc': profile['ifc'],
                'knownThreshold': clearance, 'unresolvedThreshold': unresolved, 'linkedMap': plan,
                'terrainGapUnderImagery': gap, 'geology': dataset}

    with running_editor(probe, work / 'editor-create', settings, expected_revision) as editor:
        wait_operation(editor, 'add', path=str(model), name='Known-height entrance')
        wait_operation(editor, 'add', path=str(unqualified_model), name='Unresolved-height entrance')
        terrain = wait_operation(editor, 'add-site-layer', name='Surveyed entrance ground', path=str(ground),
                                 **registration, terrain={'role': 'ground', 'window': [12, 4, 16, 12]})
        line = {**section_line(terrain['site']['layers'][0]['key'], project_z), 'geologyHalfWidthMetres': 1.0}
        drape = wait_operation(editor, 'add-site-layer', name='Entrance orthophoto', path=str(image),
                               **{**registration, 'horizontalReference': frame['horizontalReference']},
                               map={'kind': 'imagery', 'opacity': 0.8, 'sourceScale': '2 m/px'})
        raster_key = drape['siteMap']['layers'][0]['key']
        linked = wait_operation(editor, 'add-site-layer', name='Entrance geology', path=str(geology),
                                **registration, geology=True)
        geology_key = linked['siteSectionGeology']['sources'][0]['key']
        state = wait_operation(editor, 'set-site-section', section=line)
        evidence = verify(editor, state, line, raster_key, geology_key)
        assert editor.command('snapshot')['selected']['sourceKey'] == source(state, 'Known-height entrance')['key']
        wait_operation(editor, 'save', path=str(bundle / workspace_name))

    saved = json.loads((bundle / workspace_name).read_bytes())
    paths = [Path(row['path']) for row in [*saved['sources'], *saved['site']['layers']]]
    assert {path.name for path in paths} == {path.name for path in (model, unqualified_model, ground, image, geology)}
    assert all(not path.is_absolute() and (bundle / path).resolve().parent == bundle for path in paths), paths
    assert saved['site']['section'] == line and saved['site']['mapSelection'] == evidence['linkedMap']['selection']
    assert saved['selection']['ifcGuid'] == THRESHOLD_GUID, saved

    relocated = bundle.rename(work / 'relocated')
    with running_editor(probe, work / 'editor-reopen', settings, expected_revision) as editor:
        reopened = wait_site_map_preview(editor, wait_operation(editor, 'open', path=str(relocated / workspace_name)))
        assert reopened['siteMap']['pick'] == evidence['linkedMap'], reopened
        assert reopened['selected']['sourceKey'] == saved['selection']['sourceKey'], reopened
        installed = [Path(row['path']).resolve() for row in [*reopened['sources'], *reopened['site']['layers']]]
        assert set(installed) == {(relocated / path).resolve() for path in paths}, installed
        assert verify(editor, reopened, line, raster_key, geology_key) == evidence

    receipt = {'build': reopened['build'], 'workspace': f'{relocated.name}/{workspace_name}', 'relocated': True, **evidence}
    (work / 'site-review-results.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    print('Combined site review verified a linked orthophoto, measured section, source-qualified clearance, '
          'unknown heights, terrain NoData and independent geology before and after workspace relocation.', flush=True)


def capture_site_map_drape(editor, work, prefix):
    from PIL import Image

    # The terrain samples lie on the same 2 m ramp on both sides of the image's
    # alpha hole. Aim at the exact mapped pixel centres for a stable albedo sample.
    witnesses = {'north': (40, 10.875, 10), 'south': (40, 11.375, 14), 'nodata': (38, 10.375, 10)}
    colors = {}
    for name, (east, elevation, south) in witnesses.items():
        editor.command('aim', eye=(east, elevation + 3, south + 3), yaw=90, pitch=-45)
        path = work / f'drape-{prefix}-{name}.png'
        editor.command('screenshot', path=str(path))
        with Image.open(wait_for_png(editor, path)) as decoded:
            image = decoded.convert('RGB')
            x, y = image.width // 2, image.height // 2
            pixels = [image.getpixel((column, row))
                      for row in range(y - 2, y + 3) for column in range(x - 2, x + 3)]
            colors[name] = tuple(sum(pixel[channel] for pixel in pixels) / len(pixels) for channel in range(3))
    return colors


def check_drape_colors(draped, base):
    difference = {name: max(abs(actual - expected) for actual, expected in zip(draped[name], base[name], strict=True))
                  for name in draped}
    assert difference['north'] > 20 and difference['south'] > 8, (draped, base)
    assert draped['south'][1] > draped['north'][1] + 15, (draped, base)
    assert difference['nodata'] <= 4, (draped, base)


def check_site_map_drape_pixels(editor, work, raster_key, photo_settings, planning_key, planning_settings):

    editor.command('albedo-display', enabled=True)
    raster_only = wait_operation(editor, 'set-site-map-layer', sourceKey=planning_key,
                                 siteMapLayer={**planning_settings, 'visible': False})
    resource_counts = ('materialCount', 'materialTextureRows', 'sceneTextureAllocations')
    for opacity in (0.22, 0.47, 0.68, photo_settings['opacity']):
        edited = wait_operation(editor, 'set-site-map-layer', sourceKey=raster_key,
                                siteMapLayer={**photo_settings, 'opacity': opacity})
        assert {key: edited[key] for key in resource_counts} == {key: raster_only[key] for key in resource_counts}, edited
    draped = capture_site_map_drape(editor, work, 'visible')
    wait_operation(editor, 'set-site-map-layer', sourceKey=raster_key,
                   siteMapLayer={**photo_settings, 'visible': False})
    base = capture_site_map_drape(editor, work, 'hidden')
    wait_operation(editor, 'set-site-map-layer', sourceKey=raster_key, siteMapLayer=photo_settings)
    wait_operation(editor, 'set-site-map-layer', sourceKey=planning_key, siteMapLayer=planning_settings)
    editor.command('albedo-display', enabled=False)

    check_drape_colors(draped, base)


NEURAL_SITE_WITNESS = (37.5, 10.4375, 11.5)
NEURAL_SOURCE_ORIGIN = (256.0, 64.0, -128.0)
NEURAL_PROJECT_ORIGIN = (37.5, 11.6, 11.875)
NEURAL_SCALE = .75
NEURAL_HEADING = math.radians(30)
NEURAL_KEY = 'entrance-capture'


def stage_neural_capture(work):
    from PIL import Image

    from gaussian_splats_runtime_regression import Splat, write_ply

    models = work / 'models'
    models.mkdir(parents=True)
    arch = models / 'entrance.ifc'
    ground = models / 'ground.tif'
    photo = models / 'site-orthophoto.png'
    camera = models / 'survey-camera.png'
    gaussian = models / 'entrance.ply'
    write_revised_ifc(arch, FIXTURES / 'federation-architecture-millimetres.ifc', 'EPSG:5783')
    content = arch.read_text(encoding='ascii')
    old_wall = '#20=IFCCARTESIANPOINT((0.,0.,0.));'
    assert content.count(old_wall) == 1, arch
    # IFC engineering coordinates are millimetres east, north, and up.
    arch.write_text(content.replace(old_wall, '#20=IFCCARTESIANPOINT((37500.,-11500.,10437.5));'),
                    encoding='ascii', newline='\n')
    copyfile(TERRAIN_FIXTURES / 'ramp-cross-tile.tif', ground)
    for path in (photo, photo.with_suffix('.pgw')):
        copyfile(MAP_FIXTURES / path.name, path)
    Image.new('RGB', (16, 12), (190, 172, 70)).save(camera)

    cosine, sine = math.cos(NEURAL_HEADING), math.sin(NEURAL_HEADING)

    def source_point(offset):
        return [origin + value for origin, value in zip(NEURAL_SOURCE_ORIGIN, offset, strict=True)]

    def survey_point(offset, elevation_offset=0):
        x, y, z = offset
        east, up, south = NEURAL_PROJECT_ORIGIN
        east += NEURAL_SCALE * (cosine * x + sine * z)
        south += NEURAL_SCALE * (-sine * x + cosine * z)
        up += NEURAL_SCALE * y + elevation_offset
        # The supplied survey file uses northing, easting, and orthometric height.
        return [5410000 - south, 450000 + east, 25 + up]

    def at_entrance(x, y, color):
        return Splat(tuple(source_point((cosine * x / NEURAL_SCALE, y / NEURAL_SCALE,
                                         sine * x / NEURAL_SCALE))), (.24, .24, .10), color, opacity=.96)

    write_ply(gaussian, [at_entrance(-1.25, .20, (1., .015, .89)),
                         at_entrance(1.25, -.20, (.015, 1., .90))], degree1=False)
    controls = [{'source': source_point(offset), 'surveyTarget': survey_point(offset), 'checkOnly': False}
                for offset in ((0, 0, 0), (2, 0, 0), (0, 1.5, 0), (0, 0, 3))]
    withheld = (1, .5, -1.2)
    controls.append({'source': source_point(withheld), 'surveyTarget': survey_point(withheld, .02), 'checkOnly': True})
    manifest = {
        'format': 'VulkanSceneRendererNeuralCapture', 'version': 1, 'key': NEURAL_KEY, 'name': 'Entrance capture',
        'representation': 'gaussianSplats', 'sourceAxes': 'yUp', 'sourceUnits': 'reconstructionUnits',
        'source': {'path': gaussian.name, 'fingerprint': fingerprint(gaussian)},
        'sourceOrigin': NEURAL_SOURCE_ORIGIN, 'horizontalReference': 'EPSG:25832', 'verticalReference': 'EPSG:5783',
        'axisOrder': 'northingEastingHeight', 'metresPerSurveyUnit': 1, 'surveyTransform': None,
        'controls': controls,
        'provenance': {'captureId': 'survey-entrance-01', 'method': 'photogrammetry', 'capturedAt': '2026-10-08',
                       'producer': 'Container validation', 'notes': 'Synthetic surveyed entrance reference'},
        'dependencies': [{'path': camera.name, 'fingerprint': fingerprint(camera)}],
        'cameras': [{'id': 'entrance-camera-01', 'image': camera.name,
                     'sourceFromCamera': [1, 0, 0, 0, 0, -1, 0, 0, 0, 0, -1, 0, *source_point((0, 2, 4)), 1],
                     'width': 16, 'height': 12, 'fx': 15, 'fy': 15, 'cx': 7.5, 'cy': 5.5, 'distortion': None}],
    }
    survey_similarity = [NEURAL_SCALE * cosine, 0, -NEURAL_SCALE * sine, 0,
                         0, NEURAL_SCALE, 0, 0, NEURAL_SCALE * sine, 0, NEURAL_SCALE * cosine, 0]
    supplied = {'origin': survey_point((0, 0, 0)), 'surveyFromRebasedSource': [*survey_similarity, 0, 0, 0, 1]}
    cases = {
        'fit': manifest,
        'supplied': {**manifest, 'key': 'supplied-capture', 'name': 'Supplied capture transform',
                     'surveyTransform': supplied},
        'missing': {**manifest, 'key': 'missing-controls', 'name': 'Missing fit controls', 'controls': controls[-1:]},
        'datum': {**manifest, 'key': 'datum-mismatch', 'name': 'Mismatched vertical datum',
                  'verticalReference': 'EPSG:5703'},
        'unknown': {**manifest, 'key': 'unknown-height', 'name': 'Unknown vertical datum', 'verticalReference': None},
    }
    for case, description in cases.items():
        path = models / f'neural-{case}.json'
        path.write_text(json.dumps(description, indent=2, allow_nan=False) + '\n', encoding='utf-8')
        cases[case] = path
    return arch, ground, photo, cases, [*survey_similarity, *NEURAL_PROJECT_ORIGIN, 1]


def neural_layer(state, key):
    layers = [row for row in state['neuralCaptures']['layers'] if row['key'] == key]
    assert len(layers) == 1, (key, state['neuralCaptures'])
    return layers[0]


def check_neural_fit(state, key, expected):
    layer = neural_layer(state, key)
    assert layer['splatCount'] == 2 and layer['visible'] and layer['renderable'], layer
    assert layer['cameraCount'] == 1 and not layer['heightDiagnostic'] and not layer['geometryDiagnostic'], layer
    assert math.isclose(layer['scaleMetresPerUnit'], NEURAL_SCALE, rel_tol=0, abs_tol=1e-7), layer
    observed = layer['projectFromRebasedSource']
    assert all(abs(actual - target) < 1e-7 for actual, target in zip(observed, expected, strict=True)), layer
    assert layer['fitRms']['horizontalMetres'] < 1e-7 and layer['fitRms']['verticalMetres'] < 1e-7, layer
    assert layer['checkRms']['horizontalMetres'] < 1e-7, layer
    assert math.isclose(layer['checkRms']['verticalMetres'], .02, rel_tol=0, abs_tol=1e-7), layer
    bounds = layer['projectBounds']
    point([(lo + hi) / 2 for lo, hi in zip(bounds['min'], bounds['max'], strict=True)], NEURAL_PROJECT_ORIGIN)
    assert 2.49 < bounds['max'][0] - bounds['min'][0] < 5, bounds
    return layer


def capture_neural_color_centers(editor, work, prefix):
    import numpy as np
    from PIL import Image

    def screenshot(label):
        path = work / f'{prefix}{label}.png'
        editor.command('screenshot', path=str(path))
        with Image.open(wait_for_png(editor, path)) as image:
            return np.array(image.convert('RGB'), dtype=np.int16)

    editor.command('snapshot')
    shown = screenshot('')
    wait_operation(editor, 'neural-capture-visibility', sourceKey=NEURAL_KEY, visible=False)
    editor.command('snapshot')
    hidden = screenshot('-without-capture')
    wait_operation(editor, 'neural-capture-visibility', sourceKey=NEURAL_KEY, visible=True)
    assert shown.shape == hidden.shape, (shown.shape, hidden.shape)
    changed = np.max(np.abs(shown - hidden), axis=2) > 25
    red, green, blue = np.moveaxis(shown, -1, 0)
    colors = ((red > green + 35) & (blue > green + 35), (green > red + 35) & (blue > red + 35))
    centers = []
    for color in colors:
        rows, columns = np.nonzero(changed & color)
        assert len(columns) >= 5, (prefix, len(columns))
        centers.append((float(columns.mean()), float(rows.mean())))
    assert centers[1][0] - centers[0][0] > 12, (prefix, centers)
    midpoint = tuple((first + second) / 2 for first, second in zip(*centers, strict=True))
    assert math.dist(midpoint, (shown.shape[1] / 2, shown.shape[0] / 2)) < 20, (prefix, centers)
    return centers


def capture_neural_views(editor, work, prefix):
    positions = {}
    x, y, z = NEURAL_PROJECT_ORIGIN
    for label, distance in (('overview', 26), ('close', 4.5)):
        editor.command('aim', eye=(x, y + .2 * distance, z + distance), yaw=90,
                       pitch=-math.degrees(math.atan(.2)))
        positions[label] = capture_neural_color_centers(editor, work, f'{prefix}-{label}')
    overview, close = positions['overview'], positions['close']
    assert abs(close[0][0] - close[1][0]) > 3 * abs(overview[0][0] - overview[1][0]), positions
    return positions


def verify_neural_capture_framing(editor, work, authored_eye):
    center = NEURAL_PROJECT_ORIGIN
    original = editor.command('snapshot')
    capture = neural_layer(original, NEURAL_KEY)
    generation = original['generation']
    preview = {'layer': NEURAL_KEY, 'name': 'entrance-camera-01'}
    blocked_message = 'Deactivate the render setup before navigating the viewport.'

    def frame():
        request = editor.command('frame-neural-capture', sourceKey=NEURAL_KEY)
        assert not request['failed'], request
        assert request['generation'] == generation and request['selected'] == original['selected'], request
        assert neural_layer(request, NEURAL_KEY) == capture, request
        return editor.command('site-map-camera')

    def frame_center(state):
        assert state['authoredCamera'] == -1 and 'camera' not in state['neuralCaptures'], state
        assert state['status'] != blocked_message, state
        require_section_point_visible(state, center)
        pixel = project_section_point(state, center)
        extent = state['framebufferSize']
        assert math.dist(pixel, (extent[0] * .5, extent[1] * .5)) < 1., (pixel, state)

    authored = editor.command('site-map-camera', sourceNode=1)
    assert authored['authoredCamera'] == 1, authored
    point(authored['camera']['position'], authored_eye)
    assert project_section_point(authored, center)[0] > authored['framebufferSize'][0], authored
    framed = frame()
    frame_center(framed)
    assert framed['camera'] != authored['camera'], framed
    capture_neural_color_centers(editor, work, 'framed-from-authored-camera')
    after_capture = editor.command('site-map-camera')
    assert after_capture['camera'] == framed['camera'], after_capture
    generation = after_capture['generation']

    editor.command('site-map-camera', sourceNode=1)
    locked = editor.command('site-map-camera', setup='lock')
    assert locked['activeSetup'] == 'Site map camera test' and locked['authoredCamera'] == 1, locked
    blocked = frame()
    assert blocked['activeSetup'] == locked['activeSetup'] and blocked['authoredCamera'] == 1, blocked
    assert blocked['camera'] == locked['camera'] and blocked['status'] == blocked_message, blocked

    editor.command('preview-neural-camera', sourceKey=NEURAL_KEY, name=preview['name'])
    calibrated = editor.command('site-map-camera')
    assert calibrated['neuralCaptures']['camera'] == preview and calibrated['camera'] != locked['camera'], calibrated
    kept = frame()
    assert kept['activeSetup'] == locked['activeSetup'] and kept['authoredCamera'] == 1, kept
    assert kept['neuralCaptures']['camera'] == preview and kept['camera'] == calibrated['camera'], kept
    assert kept['status'] == blocked_message, kept

    unlocked = editor.command('site-map-camera', setup='unlock')
    assert unlocked['activeSetup'] is None and unlocked['neuralCaptures']['camera'] == preview, unlocked
    revealed = frame()
    frame_center(revealed)
    assert revealed['camera'] != unlocked['camera'], revealed
    capture_neural_color_centers(editor, work, 'framed-from-calibrated-preview')
    assert editor.command('site-map-camera')['camera'] == revealed['camera']


def exercise_neural_capture(probe, work, expected_revision):
    arch, ground, photo, cases, transform = stage_neural_capture(work)
    workspace = work / 'entrance.vsrfederation'
    environment, flags = editor_settings(work)
    settings = environment, [*flags, '--exposure', '1', '--tone-map', 'neutral']
    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    easting, northing = 450000 + NEURAL_SITE_WITNESS[0], 5410000 - NEURAL_SITE_WITNESS[2]

    def check_context(editor, state, arch_key, ground_key):
        wall = occurrence(state, arch_key, WALL_SOURCE_ID)
        point(wall['origin'], NEURAL_SITE_WITNESS, tolerance=3e-4)
        # Pick the ramp a metre in front of the wall to avoid hitting the wall face.
        ramp = (37.5, 10.5625, 12.5)
        check_terrain_pick(terrain_pick_at(editor, ramp), ground_key, ramp, 35.5625)
        located = locate_site_map(editor, (easting, northing))
        assert located['imageryName'] == 'Orthophoto' and located['imagePixel'] == [2, 2], located
        point(located['projectMetres'], NEURAL_SITE_WITNESS)

    with running_editor(probe, work / 'editor-create', settings, expected_revision) as editor:
        architecture = wait_operation(editor, 'add', path=str(arch), name='Architecture')
        arch_key = source(architecture, 'Architecture')['key']
        terrain = wait_operation(editor, 'add-site-layer', **registration, name='Ground DTM', path=str(ground),
                                 terrain={'role': 'ground', 'window': [14, 4, 8, 8]})
        ground_key = terrain['site']['layers'][0]['key']
        orthophoto = wait_operation(editor, 'add-site-layer', **{**registration, 'horizontalReference': 'EPSG:25832'},
                                     path=str(photo), name='Orthophoto', map={'kind': 'imagery', 'opacity': .8})
        wait_site_map_preview(editor, orthophoto)
        check_context(editor, orthophoto, arch_key, ground_key)
        fitted = wait_operation(editor, 'register-neural-capture', path=str(cases['fit']))
        before = check_neural_fit(fitted, NEURAL_KEY, transform)
        project_before = capture_neural_views(editor, work, 'created')
        wait_operation(editor, 'save', path=str(workspace))

    saved = json.loads(workspace.read_text(encoding='utf-8'))
    layers = saved['site']['layers']
    persisted = next(layer for layer in layers if layer['key'] == NEURAL_KEY)
    assert persisted['kind'] == 'neuralCapture' and persisted['verticalReference'] == 'EPSG:5783', persisted
    capture = persisted['neuralCapture']
    assert capture['provenance']['captureId'] == 'survey-entrance-01', capture
    assert [camera['id'] for camera in capture['cameras']] == ['entrance-camera-01'], capture
    assert not Path(persisted['path']).is_absolute(), persisted

    camera_path = work / 'neural-frame-camera.gltf'
    authored_eye = [0., NEURAL_PROJECT_ORIGIN[1], NEURAL_PROJECT_ORIGIN[2] + 20.]
    reopen_settings = section_camera_settings(settings, camera_path, authored_eye)
    authored_digest = digest(camera_path)
    with running_editor(probe, work / 'editor-reopen', reopen_settings, expected_revision) as editor:
        reopened = wait_operation(editor, 'open', path=str(workspace))
        wait_site_map_preview(editor, reopened)
        check_context(editor, reopened, arch_key, ground_key)
        after = check_neural_fit(reopened, NEURAL_KEY, transform)
        assert after == before, (before, after)
        project_after = capture_neural_views(editor, work, 'reopened')
        for label in project_before:
            for created, reopened in zip(project_before[label], project_after[label], strict=True):
                assert math.dist(created, reopened) <= 2, (label, created, reopened)
        verify_neural_capture_framing(editor, work, authored_eye)

        supplied = wait_operation(editor, 'register-neural-capture', path=str(cases['supplied']))
        check_neural_fit(supplied, 'supplied-capture', transform)
        editor.command('register-neural-capture', path=str(cases['missing']))
        missing = editor.state('reject absent fit controls', lambda state: not state['busy'] and state['failed'])
        assert 'fit controls' in missing['diagnostic'].lower() and missing['generation'] == supplied['generation'], missing
        assert missing['neuralCaptures'] == supplied['neuralCaptures'], missing

        for case, key, diagnostic in (('datum', 'datum-mismatch', 'incompatible'), ('unknown', 'unknown-height', 'unknown')):
            unresolved = wait_operation(editor, 'register-neural-capture', path=str(cases[case]))
            layer = neural_layer(unresolved, key)
            assert diagnostic in layer['heightDiagnostic'].lower(), layer
            assert not layer['renderable'] and layer['checkRms'].get('verticalMetres') is None, layer
            assert layer['checkRms']['horizontalMetres'] < 1e-7, layer
            check_neural_fit(unresolved, NEURAL_KEY, transform)
    assert digest(camera_path) == authored_digest
    print(f'Neural capture, IFC, georeferenced terrain, orthophoto and guarded authored-camera framing verified in {work}. '
          f'Viewport color centers before reopen {project_before}, after reopen {project_after}.', flush=True)


def exercise_site_map(probe, work, expected_revision):
    from bim_service_routes_runtime_regression import write_camera

    models = work / 'models'
    reviews = work / 'review'
    models.mkdir(parents=True)
    reviews.mkdir()
    arch = models / 'architecture-height-reference.ifc'
    ground = models / 'ground.tif'
    image = models / 'site-orthophoto.png'
    planning = models / 'planning.geojson'
    native = models / 'survey-control.geojson'
    mercator = MAP_FIXTURES / 'survey-control-web-mercator.geojson'
    workspace = reviews / 'site-map.vsrfederation'
    write_revised_ifc(arch, FIXTURES / 'federation-architecture-millimetres.ifc', 'EPSG:5783')
    copyfile(TERRAIN_FIXTURES / 'ramp-cross-tile.tif', ground)
    for path in (image, image.with_suffix('.pgw'), planning, native):
        copyfile(MAP_FIXTURES / path.name, path)
    settings = editor_settings(work)
    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    map_registration = {**registration, 'horizontalReference': 'EPSG:25832'}
    photo_settings = {'visible': True, 'opacity': 0.8, 'color': [77, 181, 220],
                      'sourceDate': '2026-10-08', 'sourceScale': '2 m/px'}
    planning_settings = {**photo_settings, 'opacity': 0.45, 'color': [250, 170, 60], 'sourceScale': '1:500'}
    control = (450037.5, 5409988.5)
    project = (37.5, 10.4375, 11.5)

    with running_editor(probe, work / 'editor-map-create', settings, expected_revision) as editor:
        wait_operation(editor, 'add', path=str(arch), name='Architecture')
        terrain = wait_operation(editor, 'add-site-layer', **registration, name='Ground DTM', path=str(ground),
                                 terrain={'role': 'ground', 'window': [14, 4, 8, 8]})
        ground_key = terrain['site']['layers'][0]['key']
        raster = wait_operation(editor, 'add-site-layer', **map_registration, name='Orthophoto', path=str(image),
                                map={'kind': 'imagery', **photo_settings})
        raster_key = raster['siteMap']['layers'][0]['key']
        assert raster['siteMap']['layers'][0]['available'], raster
        wait_site_map_preview(editor, raster)

        overlays = wait_operation(editor, 'add-site-layer', **map_registration, name='Planning review',
                                   path=str(planning), map={'kind': 'vector', **planning_settings})
        planning_key = overlays['siteMap']['layers'][-1]['key']
        assert overlays['siteMap']['layers'][-1]['featureCount'] == 3, overlays
        assert overlays['siteMap']['boundsMetres'] and overlays['siteMap']['terrainOutlines'], overlays
        assert not overlays['siteMap']['diagnostic'], overlays

        failed_crs = editor.command('add-site-layer', **map_registration, name='Unconverted survey', path=str(mercator),
                                    map={'kind': 'vector'})
        if failed_crs['busy'] or not failed_crs['failed']:
            failed_crs = editor.state('reject mismatched vector CRS', lambda state: not state['busy'] and state['failed'])
        assert 'CRS differs' in failed_crs['diagnostic'] and failed_crs['generation'] == overlays['generation'], failed_crs
        assert failed_crs['siteMap']['layers'] == overlays['siteMap']['layers'], failed_crs
        assert failed_crs['site']['layers'] == overlays['site']['layers'], failed_crs

        plan = locate_site_map(editor, control)
        check_map_location(plan, control, planning_key, '42')
        assert (plan['imageryName'], plan['imageryStatus'], plan['imagePixel']) == (
            'Orthophoto', 'Orthophoto covered', [2, 2]), plan
        assert plan['elevationQualified'] and plan['elevationMetres'] == 35.4375, plan
        assert (plan['featureLayer'], plan['featureName']) == ('Planning review', '42'), plan
        assert {key: json.loads(value) for key, value in plan['attributes']} == {
            'access': ['site', 'survey'], 'approved': False, 'name': 'Entrance overlay', 'status': 'review'}, plan
        point(plan['projectMetres'], project)

        picked_3d = terrain_pick_at(editor, project)
        check_terrain_pick(picked_3d, ground_key, project, 35.4375)
        marker = picked_3d['siteMap']['pick']
        check_map_location(marker, control, planning_key, '42', tolerance=3e-4)
        point(marker['projectMetres'], plan['projectMetres'], tolerance=3e-4)
        assert marker['attributes'] == plan['attributes'] and marker['imagePixel'] == plan['imagePixel'], marker
        screenshot = work / 'linked-orthophoto-viewport.png'
        editor.command('screenshot', path=str(screenshot))
        editor.wait('terrain draped with orthophoto', lambda: screenshot.is_file() and screenshot.stat().st_size > 0)
        check_site_map_drape_pixels(editor, work, raster_key, photo_settings, planning_key, planning_settings)

        west_edge = (450033, 5409988.75)
        edge = locate_site_map(editor, west_edge)
        check_map_location(edge, west_edge)
        assert edge['imagePixel'] == [0, 2], edge
        outside = locate_site_map(editor, (450032.999, west_edge[1]))
        assert outside['imageryStatus'] == 'Outside imagery coverage', outside
        assert outside['imagePixel'] is None and outside['terrainStatus'] == 'Elevation available', outside
        east_edge = locate_site_map(editor, (450043, west_edge[1]))
        assert east_edge['imageryStatus'] == 'Outside imagery coverage' and east_edge['imagePixel'] is None, east_edge
        alpha_hole = locate_site_map(editor, (450038, 5409990))
        assert alpha_hole['imageryStatus'] == 'Imagery NoData' and alpha_hole['imagePixel'] is None, alpha_hole
        assert alpha_hole['elevationQualified'] and alpha_hole['terrainStatus'] == 'Elevation available', alpha_hole
        terrain_hole = locate_site_map(editor, (450033, 5409985))
        assert terrain_hole['terrainStatus'] == 'Elevation NoData' and terrain_hole['elevationMetres'] is None, terrain_hole
        assert terrain_hole['imageryStatus'] == 'Orthophoto covered' and terrain_hole['imagePixel'] == [0, 4], terrain_hole
        beyond_terrain = locate_site_map(editor, (450042.5, 5409992))
        assert beyond_terrain['terrainStatus'] == 'Outside terrain coverage', beyond_terrain
        assert beyond_terrain['imagePixel'] == [4, 0], beyond_terrain
        polygon_hole = (450039.5, 5409988)
        check_map_location(locate_site_map(editor, polygon_hole), polygon_hole)
        pin = (450040.5, 5409990.25)
        check_map_location(locate_site_map(editor, pin), pin, planning_key, '"42"')
        line = locate_site_map(editor, (450033.5, 5409983.35), tolerance=0.2)
        check_map_location(line, (450033.5, 5409983.5), planning_key, '"utility-route"')
        assert ('service', '"water"') in [tuple(attribute) for attribute in line['attributes']], line

        # The checked-in projected control reproduces an offline GDAL transformation of mercator.
        converted = wait_operation(editor, 'add-site-layer', **map_registration, name='Converted survey',
                                    path=str(native), map={'kind': 'vector'})
        control_key = converted['siteMap']['layers'][-1]['key']
        registered = locate_site_map(editor, control, tolerance=1e-7)
        check_map_location(registered, control, control_key, '"survey-control"', tolerance=1e-7)
        point(registered['projectMetres'], project)
        assert registered['featureLayer'] == 'Converted survey' and registered['imagePixel'] == [2, 2], registered

        # Pick inside the planning polygon but 5 mm east of the higher-priority survey pin.
        off_pin_x = project[0] + .005
        off_pin_height = ramp_elevation(off_pin_x, project[2])
        off_pin_project = (off_pin_x, off_pin_height - 25., project[2])
        picked_off_pin = terrain_pick_at(editor, off_pin_project)
        terrain_hit = check_terrain_pick(picked_off_pin, ground_key, off_pin_project, off_pin_height)
        picked_east_north = terrain_hit['siteMetres'][:2]
        linked_off_pin = picked_off_pin['siteMap']['pick']
        check_map_location(linked_off_pin, picked_east_north, planning_key, '42', tolerance=3e-4)
        point(linked_off_pin['projectMetres'], terrain_hit['projectMetres'], tolerance=3e-4)
        assert linked_off_pin['elevationQualified'], linked_off_pin
        close_number(linked_off_pin['elevationMetres'], terrain_hit['siteMetres'][2], tolerance=3e-4)

        snapped = locate_site_map(editor, picked_east_north, tolerance=.01)
        check_map_location(snapped, control, control_key, '"survey-control"')
        point(snapped['projectMetres'], project)
        assert snapped['elevationQualified'] and snapped['elevationMetres'] == 35.4375, snapped

        ordered = wait_operation(editor, 'move-site-map-layer', sourceKey=control_key, siteMapMove=-1)
        assert [row['key'] for row in ordered['siteMap']['layers']] == [raster_key, control_key, planning_key], ordered
        check_map_location(locate_site_map(editor, control), control, planning_key, '42')
        hidden = wait_operation(editor, 'set-site-map-layer', sourceKey=raster_key,
                                siteMapLayer={**photo_settings, 'visible': False})
        assert hidden['siteMap']['layers'][0]['settings']['visible'] is False, hidden
        assert locate_site_map(editor, control)['imageryStatus'] == 'No visible orthophoto'
        current = wait_operation(editor, 'set-site-map-layer', sourceKey=planning_key,
                                 siteMapLayer={**planning_settings, 'opacity': 0.25})
        final_selection = locate_site_map(editor, pin)
        check_map_location(final_selection, pin, planning_key, '"42"')
        wait_operation(editor, 'save', path=str(workspace))
        saved = json.loads(workspace.read_bytes())
        assert saved['version'] == 5 and saved['site']['mapSelection'] == final_selection['selection'], saved
        saved_layers = saved['site']['layers']
        assert [layer['key'] for layer in saved_layers] == [ground_key, raster_key, control_key, planning_key], saved
        for layer, row, original in zip(saved_layers[1:], current['siteMap']['layers'],
                                        (image, native, planning), strict=True):
            assert layer['map'] == row['settings'], layer
            path = Path(layer['path'])
            assert not path.is_absolute() and (workspace.parent / path).resolve() == original, layer

    camera_path = models / 'site-map-camera.gltf'
    write_camera(camera_path)
    authored_eye = [0., 2., 35.]
    asset = json.loads(camera_path.read_bytes())
    asset['nodes'][1]['translation'] = authored_eye
    camera_path.write_text(json.dumps(asset), encoding='utf-8')
    env, flags = settings
    reopen_settings = env, [*flags, '--model', str(camera_path), '--import-scale', '1']
    with running_editor(probe, work / 'editor-map-reopen', reopen_settings, expected_revision) as editor:
        restored = wait_site_map_preview(editor, wait_operation(editor, 'open', path=str(workspace)))
        assert restored['siteMap']['layers'] == current['siteMap']['layers'], restored
        assert restored['siteMap']['pick'] == final_selection, restored

        def project_marker(state):
            matrix = state['camera']['unjitteredViewProjColumns']
            clip = [sum(column[row] * value for column, value in zip(matrix, (*project, 1.), strict=True))
                    for row in range(4)]
            assert clip[3] > 0., clip
            return [value / clip[3] for value in clip[:3]]

        before = editor.command('site-map-camera', sourceNode=1)
        assert before['authoredCamera'] == 1, before
        point(before['camera']['position'], authored_eye)
        before_marker = project_marker(before)
        assert before_marker[0] > 1. and 0. < before_marker[2] < 1., before_marker
        locked = editor.command('site-map-camera', setup='lock')
        assert locked['activeSetup'] == 'Site map camera test' and locked['authoredCamera'] == 1, locked
        protected_pick = locate_site_map(editor, control)
        check_map_location(protected_pick, control, planning_key, '42')
        point(protected_pick['projectMetres'], project)
        blocked = editor.command('site-map-camera')
        assert blocked['activeSetup'] == locked['activeSetup'] and blocked['camera'] == locked['camera'], blocked
        assert blocked['status'] == 'Deactivate the render setup before navigating the viewport.', blocked
        unlocked = editor.command('site-map-camera', setup='unlock')
        assert unlocked['activeSetup'] is None and unlocked['authoredCamera'] == 1, unlocked

        revealed = locate_site_map(editor, control)
        check_map_location(revealed, control, planning_key, '42')
        point(revealed['projectMetres'], project)
        after = editor.command('site-map-camera')
        assert after['authoredCamera'] == -1 and not after['status'], after
        x, y, depth = project_marker(after)
        assert math.isclose(depth, before_marker[2], rel_tol=0., abs_tol=1e-5), (depth, before_marker)
        for old, new in zip(before['camera']['unjitteredViewProjColumns'][:3],
                            after['camera']['unjitteredViewProjColumns'][:3], strict=True):
            assert all(math.isclose(a, b, rel_tol=0., abs_tol=1e-5) for a, b in zip(old, new, strict=True)), (old, new)
        width, height = after['framebufferSize']
        left, top, right, bottom = (after['centralFramebuffer']
                                    if after['centralFramebufferExtent'] == [width, height] else (0, 0, width, height))
        pixel = ((x * .5 + .5) * width, (.5 - y * .5) * height)
        assert left <= pixel[0] < right and top <= pixel[1] < bottom, (pixel, after)
        if panel := after.get('floatingMapPanel'):
            assert not (panel[0] <= pixel[0] < panel[2] and panel[1] <= pixel[1] < panel[3]), (pixel, panel)

        # Moving a pixel origin without modifying the PNG or the world-file byte length must invalidate that layer.
        sidecar = image.with_suffix('.pgw')
        original_world_file = sidecar.read_bytes()
        changed_world_file = original_world_file.replace(b'450034', b'450035')
        assert changed_world_file != original_world_file and len(changed_world_file) == len(original_world_file)
        sidecar.write_bytes(changed_world_file)
        changed = wait_operation(editor, 'open', path=str(workspace))
        bad_photo, *good_rows = changed['siteMap']['layers']
        assert bad_photo['key'] == raster_key and not bad_photo['available'], bad_photo
        assert 'differs from the registered revision' in bad_photo['diagnostic'], bad_photo
        assert all(row['available'] for row in good_rows), good_rows
        assert changed['siteMap']['pick'] == final_selection, changed
        sidecar.write_bytes(original_world_file)

    print('Site map replay verified linked plan and 3D terrain evidence, separate imagery and elevation gaps, '
          'GIS-converted CRS alignment, typed feature attributes, persisted order, styles, and selection, '
          'authored-camera reveal, and world-file revision detection.', flush=True)


def write_regional_budget_overlay(path):
    # A valid narrow polygon fills the atlas height. The zigzag contributes
    # 75,000 scan edges, exhausting the work budget before filling any rows.
    west, east = 450020, 450052
    south, north = 5401800, 5418184
    segments = 75_000
    ring = [(west, south), (east, south), (east, north)]
    ring.extend((round(east - (east - west) * (index + 1) / (segments + 1), 6), north - (index + 1) % 2)
                for index in range(segments))
    ring.extend(((west, north), (west, south)))
    document = {'type': 'FeatureCollection',
                'crs': {'type': 'name', 'properties': {'name': 'urn:ogc:def:crs:EPSG::25832'}},
                'features': [{'type': 'Feature', 'id': 'regional-budget-unit', 'properties': {},
                              'geometry': {'type': 'Polygon', 'coordinates': [ring]}}]}
    path.write_text(json.dumps(document, separators=(',', ':')), encoding='utf-8')


def exercise_site_map_terrain_provenance(probe, work, expected_revision):
    work.mkdir(parents=True)
    ground = TERRAIN_FIXTURES / 'ramp-cross-tile.tif'
    surface = TERRAIN_FIXTURES / 'point-rotated.tif'
    workspace = work / 'overlapping-terrain.vsrfederation'
    ground_name, surface_name = 'Surveyed ground DTM', 'Converted surface DSM'
    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    expected_project = (11., 7.125, 13.)
    expected_site = (450011., 5409987., 32.125)
    settings = editor_settings(work)

    def check_linked_surface(pick, east_north):
        # Check the numerical regression before consuming fields absent from older native probes.
        assert pick and pick['elevationMetres'] is not None, pick
        close_number(pick['elevationMetres'], expected_site[2], tolerance=3e-4)
        assert pick['elevationQualified'], pick
        check_map_location(pick, east_north, tolerance=3e-4)
        point(pick['projectMetres'], expected_project, tolerance=3e-4)
        assert pick['selection']['terrainLayerKey'] == surface_key and pick['terrainLayerName'] == surface_name, pick

    def check_ground_at(east_north, pick):
        check_map_location(pick, east_north)
        close_number(pick['elevationMetres'], 29., tolerance=3e-4)
        assert not pick['elevationQualified'] and pick['terrainLayerName'] == ground_name, pick
        assert 'terrainLayerKey' not in pick['selection'], pick

    def check_preserved_surface(state, original, operation):
        selected = state['terrainSelected']
        assert selected and selected['key'] == surface_key and selected['visible'], (
            f'{operation} dropped the selected terrain while its source stayed visible.', state['terrainObjects'])
        assert state['terrainPick'] == original['terrainPick'], (operation, state['terrainPick'])
        anchor, original_anchor = state['bimNavigationAnchor'], original['bimNavigationAnchor']
        assert anchor and anchor['object'] == selected['index'], (operation, selected, anchor)
        assert original_anchor and original_anchor['object'] == original['terrainSelected']['index'], original_anchor
        assert anchor['projectMetres'] == original_anchor['projectMetres'], (operation, anchor, original_anchor)
        point(anchor['projectMetres'], expected_project, tolerance=3e-4)
        check_linked_surface(state['siteMap']['pick'], original['terrainPick']['siteMetres'][:2])

    def check_viewport_cleared(state):
        assert state['terrainSelected'] is None and state['terrainPick'] is None, state
        assert state['bimNavigationAnchor'] is None, state

    with running_editor(probe, work / 'editor-map-terrain-provenance', settings, expected_revision) as editor:
        wait_operation(editor, 'set-site-frame', **SITE_FRAME)
        wait_operation(editor, 'add-site-layer', **registration, name=ground_name, path=str(ground),
                       terrain={'role': 'ground', 'window': [0, 0, 12, 12]})
        registered = wait_operation(editor, 'add-site-layer', **registration, name=surface_name, path=str(surface),
                                    heightOffsetMetres=2.5, heightMethod='Surveyed benchmark BM-27',
                                    terrain={'role': 'surface', 'window': [2, 2, 8, 8]})
        ground_layer, surface_layer = registered['site']['layers']
        ground_key, surface_key = ground_layer['key'], surface_layer['key']
        assert visible_terrain(registered) == {ground_key, surface_key}, registered
        terrain_map = registered['siteMap']
        assert not terrain_map['layers'] and terrain_map['pick'] is None, terrain_map
        assert terrain_map['boundsMetres'] and len(terrain_map['terrainOutlines']) == 2, terrain_map

        picked = terrain_pick_at(editor, expected_project)
        terrain = picked['terrainPick']
        assert picked['gpuPickId'] is not None, picked
        assert terrain and terrain['key'] == surface_key and terrain['heightVerified'], picked
        point(terrain['projectMetres'], expected_project, tolerance=3e-4)
        point(terrain['siteMetres'], expected_site, tolerance=3e-4)
        close_number(terrain['rawElevation'], 29.625, tolerance=3e-4)
        east_north = terrain['siteMetres'][:2]
        linked = picked['siteMap']['pick']
        assert linked is not None, 'The first viewport terrain pick did not link to the terrain-only Site Map.'
        check_linked_surface(linked, east_north)

        overlaid = wait_operation(editor, 'add-site-layer', **{**registration, 'horizontalReference': 'EPSG:25832'},
                                  name='Survey control', path=str(MAP_FIXTURES / 'survey-control.geojson'), map={'kind': 'vector'})
        overlay, = overlaid['siteMap']['layers']
        check_preserved_surface(overlaid, picked, 'Registering a vector overlay')
        styled = wait_operation(editor, 'set-site-map-layer', sourceKey=overlay['key'],
                                siteMapLayer={**overlay['settings'], 'opacity': 0.35})
        assert styled['siteMap']['layers'][0]['settings']['opacity'] == 0.35, styled
        check_preserved_surface(styled, picked, 'Changing overlay opacity')
        check_ground_at(east_north, locate_site_map(editor, east_north))
        picked_again = terrain_pick_at(editor, expected_project)
        linked_again = picked_again['siteMap']['pick']
        check_linked_surface(linked_again, east_north)
        wait_operation(editor, 'save', path=str(workspace))
        saved = json.loads(workspace.read_bytes())
        assert saved['site']['mapSelection'] == linked_again['selection'], saved
        without_overlay = wait_operation(editor, 'remove-site-layer', sourceKey=overlay['key'])
        assert not without_overlay['siteMap']['layers'], without_overlay
        check_preserved_surface(without_overlay, picked_again, 'Removing the vector overlay')

    with running_editor(probe, work / 'editor-map-terrain-reopen', settings, expected_revision) as editor:
        reopened = wait_operation(editor, 'open', path=str(workspace))
        assert reopened['siteMap']['pick']['selection'] == linked_again['selection'], reopened
        check_linked_surface(reopened['siteMap']['pick'], east_north)

        selected = terrain_pick_at(editor, expected_project)
        assert selected['gpuPickId'] and selected['terrainPick']['key'] == surface_key, selected
        hidden_state = wait_operation(editor, 'terrain-visibility', sourceKey=surface_key, visible=False)
        check_viewport_cleared(hidden_state)
        hidden = hidden_state['siteMap']['pick']
        assert hidden['selection']['terrainLayerKey'] == surface_key and 'unavailable' in hidden['terrainStatus'].lower(), hidden
        assert hidden['projectMetres'] is None and hidden['elevationMetres'] is None and not hidden['elevationQualified'], hidden
        shown = wait_operation(editor, 'terrain-visibility', sourceKey=surface_key, visible=True)['siteMap']['pick']
        check_linked_surface(shown, east_north)
        selected = terrain_pick_at(editor, expected_project)
        assert selected['gpuPickId'] and selected['terrainPick']['key'] == surface_key, selected
        crop = [3, 2, 7, 8]
        recropped = wait_operation(editor, 'set-terrain-window', sourceKey=surface_key,
                                   terrain={'role': 'surface', 'window': crop})
        recropped_surface = next(layer for layer in recropped['site']['layers'] if layer['key'] == surface_key)
        assert recropped_surface['terrain']['window'] == crop and surface_key in visible_terrain(recropped), recropped
        check_viewport_cleared(recropped)
        check_linked_surface(recropped['siteMap']['pick'], east_north)
        selected = terrain_pick_at(editor, expected_project)
        assert selected['gpuPickId'] and selected['terrainPick']['key'] == surface_key, selected
        removed = wait_operation(editor, 'remove-site-layer', sourceKey=surface_key)
        check_viewport_cleared(removed)
        check_ground_at(east_north, removed['siteMap']['pick'])

    print('Verified linked terrain picks across overlay edits and cleared them when the source was hidden, recropped, '
          'or removed.', flush=True)


def exercise_site_map_budget(probe, work, expected_revision):
    models = work / 'models'
    models.mkdir(parents=True)
    arch = models / 'architecture-height-reference.ifc'
    ground = models / 'ground.tif'
    image = models / 'site-orthophoto.png'
    planning = models / 'planning.geojson'
    regional = models / 'regional-budget.geojson'
    write_revised_ifc(arch, FIXTURES / 'federation-architecture-millimetres.ifc', 'EPSG:5783')
    copyfile(TERRAIN_FIXTURES / 'ramp-cross-tile.tif', ground)
    for path in (image, image.with_suffix('.pgw'), planning):
        copyfile(MAP_FIXTURES / path.name, path)
    write_regional_budget_overlay(regional)

    registration = {'horizontalReference': '', 'verticalReference': '', 'axisOrder': 'ENH', 'metresPerUnit': 1}
    projected = {**registration, 'horizontalReference': 'EPSG:25832'}
    photo_settings = {'visible': True, 'opacity': 0.8}
    regional_settings = {'visible': False, 'regionalGeology': True, 'opacity': 1.0, 'sourceScale': '1:25,000'}
    control = (450037.5, 5409988.5)
    hidden_project = work / 'regional-hidden.vsrfederation'
    visible_project = work / 'regional-visible.vsrfederation'
    warning = 'Regional geology overlays exceed the Site Map rasterization budget. Showing the ordinary layers.'

    environment, flags = editor_settings(work)
    flags += ['--model', '']
    with running_editor(probe, work / 'editor-map-budget', (environment, flags), expected_revision) as editor:
        wait_operation(editor, 'add', path=str(arch), name='Architecture')
        wait_operation(editor, 'add-site-layer', **registration, name='Ground DTM', path=str(ground),
                       terrain={'role': 'ground', 'window': [14, 4, 8, 8]})
        photo = wait_operation(editor, 'add-site-layer', **projected, name='Orthophoto', path=str(image),
                               map={'kind': 'imagery', **photo_settings})
        photo_key = photo['siteMap']['layers'][-1]['key']
        editor.command('albedo-display', enabled=True)
        wait_operation(editor, 'set-site-map-layer', sourceKey=photo_key,
                       siteMapLayer={**photo_settings, 'visible': False})
        bare = capture_site_map_drape(editor, work, 'budget-no-imagery')
        wait_operation(editor, 'set-site-map-layer', sourceKey=photo_key, siteMapLayer=photo_settings)
        ordinary_colors = capture_site_map_drape(editor, work, 'budget-ordinary')
        check_drape_colors(ordinary_colors, bare)

        overlay = wait_operation(editor, 'add-site-layer', **projected, name='Planning review', path=str(planning),
                                 map={'kind': 'vector', 'opacity': 0.45, 'color': [250, 170, 60]})
        planning_key = overlay['siteMap']['layers'][-1]['key']
        ordinary = wait_site_map_preview(editor, wait_operation(editor, 'add-site-layer', **projected,
            name='Regional geology', path=str(regional), map={'kind': 'vector', **regional_settings}))
        regional_row = ordinary['siteMap']['layers'][-1]
        regional_key = regional_row['key']
        assert regional_row['available'] and regional_row['featureCount'] == 1, regional_row
        ordinary_pick = locate_site_map(editor, control)
        check_map_location(ordinary_pick, control, planning_key, '42')
        assert ordinary_pick['imagePixel'] == [2, 2] and ordinary_pick['elevationQualified'], ordinary_pick
        ordinary_colors = capture_site_map_drape(editor, work, 'budget-ordinary-with-planning')

        # Use the editor's saved registrations and hashes, changing only the
        # saved regional visibility to replay an oversized stack on Open.
        wait_operation(editor, 'save', path=str(hidden_project))
        saved = json.loads(hidden_project.read_bytes())
        layer = next(layer for layer in saved['site']['layers'] if layer['key'] == regional_key)
        assert layer['map']['regionalGeology'] and not layer['map']['visible'], layer
        layer['map']['visible'] = True
        visible_project.write_text(json.dumps(saved), encoding='utf-8')

        fallback = wait_operation(editor, 'open', path=str(visible_project))['siteMap']
        if not fallback['textureId'] and fallback['diagnostic'] in ('', warning):
            fallback = editor.state('regional rasterization budget fallback', lambda state:
                state['siteMap']['textureId'] or state['siteMap']['diagnostic'] not in ('', warning))['siteMap']
        assert fallback['textureId'] and fallback['draped'] and fallback['diagnostic'] == warning, fallback
        assert fallback['boundsMetres'] == ordinary['siteMap']['boundsMetres'], fallback
        active = next(row for row in fallback['layers'] if row['key'] == regional_key)
        assert active['available'] and active['settings']['visible'] and active['featureCount'] == 1, active
        assert active['diagnostic'] == 'Omitted from this map preview.', active
        regional_only_point = (450034, 5409988.5)
        ignored = locate_site_map(editor, regional_only_point)
        check_map_location(ignored, regional_only_point)
        assert ignored['imagePixel'] == [0, 2] and ignored['elevationQualified'], ignored
        fallback_pick = locate_site_map(editor, control)
        assert fallback_pick == ordinary_pick, fallback_pick
        editor.command('albedo-display', enabled=True)
        fallback_colors = capture_site_map_drape(editor, work, 'budget-fallback')

        generation = editor.command('snapshot')['generation']
        editor.command('set-site-map-layer', sourceKey=regional_key,
                       siteMapLayer={**regional_settings, 'visible': True, 'regionalGeology': False})
        rejected = editor.state('reject an oversized ordinary map layer', lambda state:
                                not state['busy'] and (state['failed'] or state['generation'] > generation))
        assert rejected['failed'] and rejected['generation'] == generation, rejected
        assert 'rasterization budget' in rejected['diagnostic'], rejected
        for key in ('textureId', 'diagnostic', 'draped', 'layers', 'boundsMetres'):
            assert rejected['siteMap'][key] == fallback[key], (key, rejected)

        recovered = wait_site_map_preview(editor, wait_operation(editor, 'set-site-map-layer',
            sourceKey=regional_key, siteMapLayer=regional_settings))['siteMap']
        assert recovered['draped'] and recovered['boundsMetres'] == fallback['boundsMetres'], recovered
        restored_row = next(row for row in recovered['layers'] if row['key'] == regional_key)
        assert restored_row['available'] and not restored_row['settings']['visible'], restored_row
        assert not restored_row['diagnostic'], restored_row
        assert locate_site_map(editor, control) == ordinary_pick, recovered
        recovered_colors = capture_site_map_drape(editor, work, 'budget-recovered')

        shown = wait_operation(editor, 'set-site-map-layer', sourceKey=regional_key,
                               siteMapLayer={**regional_settings, 'visible': True})['siteMap']
        assert shown['textureId'] and shown['draped'] and shown['diagnostic'] == warning, shown
        assert shown['boundsMetres'] == fallback['boundsMetres'], shown
        assert locate_site_map(editor, control) == ordinary_pick, shown

    for colors in (fallback_colors, recovered_colors):
        for name, reference in ordinary_colors.items():
            assert max(abs(value - channel) for value, channel in zip(colors[name], reference, strict=True)) <= 4, (
                name, colors, ordinary_colors)
    print('Regional Site Map budget replay verified the ordinary preview, native terrain albedo and fresh picks '
          'on fallback, then cleared the warning by hiding the retained regional layer.', flush=True)


def check_survey_draw(state, sample_count, displayed_count):
    survey = state['survey']
    assert survey['sampleCount'] == sample_count and survey['displayedSamples'] == displayed_count, survey
    objects = state['surveyObjects']
    if displayed_count:
        assert len(objects) == 1, objects
        draw = objects[0]
        assert draw['sourceId'] == 'survey:measured-points' and draw['visible'], draw
        assert draw['nativeDraws'] > 0 and draw['nativePoints'] == displayed_count, draw
        assert survey['registration']['surveyFingerprint'] in state['installedFingerprints'], state
    else:
        assert not objects, objects
    return survey


def expect_survey_rollback(editor, committed, action, diagnostic, **fields):
    editor.command(action, **fields)
    rejected = editor.state(action, lambda state: not state['busy'] and state['failed'])
    assert diagnostic in rejected['diagnostic'] and rejected['generation'] == committed['generation'], rejected
    for field in ('survey', 'surveyObjects', 'installedFingerprints'):
        assert rejected[field] == committed[field], (field, rejected, committed)


SURVEY_AUTHORED_EYE = [30., 2., 12.]


def frame_survey_evidence_from_authored(editor, sample_index, measured, *, matched=None):
    original = editor.command('capture-viewpoint', name='survey-camera-control')
    authored = editor.command('site-map-camera', sourceNode=1)
    assert authored['authoredCamera'] == 1, authored
    point(authored['camera']['position'], SURVEY_AUTHORED_EYE)
    assert project_section_point(authored, measured)[0] < 0., authored
    request = {'surveySampleIndex': sample_index, 'surveyDeviationPair': matched is not None}

    def unchanged_evidence(state):
        for field in ('generation', 'selected', 'survey', 'surveyObjects', 'installedFingerprints'):
            assert state[field] == original[field], (field, state[field], original[field])

    invalid = editor.command('locate-survey-sample', **{**request, 'surveySampleIndex': authored['survey']['sampleCount']})
    assert invalid['failed'] and 'Choose a sample from a visible registered survey.' in invalid['diagnostic'], invalid
    unchanged_evidence(invalid)
    after_invalid = editor.command('site-map-camera')
    assert after_invalid['authoredCamera'] == authored['authoredCamera'] and after_invalid['camera'] == authored['camera']

    locked = editor.command('site-map-camera', setup='lock')
    assert locked['activeSetup'] == 'Site map camera test' and locked['authoredCamera'] == 1, locked
    guarded = editor.command('locate-survey-sample', **request)
    unchanged_evidence(guarded)
    blocked = editor.command('site-map-camera')
    assert blocked['activeSetup'] == locked['activeSetup'] and blocked['authoredCamera'] == 1, blocked
    assert blocked['camera'] == locked['camera'], blocked
    assert blocked['status'] == 'Deactivate the render setup before navigating the viewport.', blocked

    unlocked = editor.command('site-map-camera', setup='unlock')
    assert unlocked['activeSetup'] is None and unlocked['authoredCamera'] == 1, unlocked
    framed = editor.command('locate-survey-sample', **request)
    assert not framed['failed'], framed
    unchanged_evidence(framed)
    after = editor.command('site-map-camera')
    assert after['authoredCamera'] == -1 and after['status'] != blocked['status'], after
    require_section_point_visible(after, measured)

    center, radius = measured, 1.0
    if matched is not None:
        require_section_point_visible(after, matched)
        center = [(a + b) * 0.5 for a, b in zip(measured, matched, strict=True)]
        radius = max(0.25, math.dist(measured, matched))
    # This fixture looks along -Z. Framing keeps that direction and moves to
    # the prescribed pivot distance, using the existing orthographic fit.
    point(after['camera']['position'], (center[0], center[1], center[2] + radius * 2.5 + 0.05))
    view_projection = after['camera']['unjitteredViewProjColumns']
    close_number(2.0 / abs(view_projection[1][1]), radius * 2.4, 1e-5)
    restored = editor.command('restore-viewpoint', name='survey-camera-control')
    assert restored['viewpointRestored'], restored


def exercise_survey(probe, work, expected_revision):
    models = work / 'models'
    measurements = work / 'measurements'
    reviews = work / 'review'
    for directory in (models, measurements, reviews):
        directory.mkdir(parents=True)
    design = models / 'design.ifc'
    revised = models / 'design-revised.ifc'
    measured = measurements / 'commissioning-échantillon.xyz'
    dense = measurements / 'dense-preview.xyz'
    sidecar = reviews / 'commissioning.vsrsurvey'
    copyfile(FIXTURES / 'federation-architecture-millimetres.ifc', design)
    changed_ifc = design.read_bytes().replace(b'EI 60', b'EI 90')
    assert changed_ifc != design.read_bytes() and len(changed_ifc) == design.stat().st_size
    revised.write_bytes(changed_ifc)
    camera_path = work / 'survey-frame-camera.gltf'
    settings = section_camera_settings(editor_settings(work), camera_path, SURVEY_AUTHORED_EYE)
    camera_digest = digest(camera_path)

    raw_origin = (6_400_000_000_000.125, 5_300_000_000_000.25, 850_000_000.5)
    translation = (2.5, 2, 3)
    # Column-major proper +90 degree Y rotation, after ENH -> X east, Y height, Z south.
    pose = [0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, *translation, 1]
    profile = {'axes': 'enh', 'metresPerUnit': 0.001}

    def raw(delta):
        return tuple(coordinate + change for coordinate, change in zip(raw_origin, delta, strict=True))

    def project(delta):
        east, north, height = delta
        return (translation[0] - 0.001 * north, translation[1] + 0.001 * height, translation[2] - 0.001 * east)

    def record(output, delta, color):
        output.write(' '.join([*(format(value, '.17g') for value in raw(delta)), *map(str, color)]) + '\n')

    omitted = 100001
    dense_count = 100003
    omitted_delta = (1750.125, -650.25, 1375.5)
    omitted_color = (233, 139, 17)
    with dense.open('w', encoding='ascii', newline='\n') as output:
        for index in range(dense_count):
            if index == omitted:
                record(output, omitted_delta, omitted_color)
            else:
                record(output, (index % 17 * 10, index % 53 * 20, index % 41 * 15), (12, 173, 229))

    control_deltas = [(0, 0, 0), (2000, 0, 0), (0, 2000, 0), (0, 0, 2000), omitted_delta, (-1200, 1750, -500)]
    landmarks = [{'sampleIndex': index, 'projectMetres': list(project(delta)), 'checkOnly': index >= 4}
                 for index, delta in enumerate(control_deltas)]
    with measured.open('w', encoding='ascii', newline='\n') as output:
        for delta in control_deltas:
            record(output, delta, (220, 50, 35))
        for row in range(16):
            for column in range(30):
                record(output, (2600, 125 * column - 600, 125 * row - 1750), (30, 215, 220))
    sample_count = len(control_deltas) + 16 * 30
    observed = [0, 4, 5]

    with running_editor(probe, work / 'editor-survey-create', settings, expected_revision) as editor:
        initial = wait_operation(editor, 'add', path=str(design), name='Design')
        target = source(initial, 'Design')
        assert target['placed'] and target['metresPerSourceUnit'] == 0.001, target
        target_key = target['key']

        imported = wait_operation(editor, 'import-survey', sourceKey=target_key, path=str(dense),
                                  surveyProfile=profile, observedSurveySamples=[0, omitted])
        pending = check_survey_draw(imported, dense_count, 0)
        assert pending['bindingValid'] and pending['registration']['method'] == 'unregistered', pending
        assert pending['registration']['origin'] == list(raw_origin), pending
        assert pending['registration']['surveyFingerprint'] == fingerprint(dense), pending
        dense_pose = wait_operation(editor, 'set-survey-pose', surveyTransform=pose)
        dense_render = check_survey_draw(dense_pose, dense_count, 100000)
        scan_origin, withheld = dense_render['samples']
        assert scan_origin['rawXyz'] == list(raw_origin) and scan_origin['inPreview'], scan_origin
        assert withheld['index'] == omitted and not withheld['inPreview'], withheld
        assert withheld['rawXyz'] == list(raw(omitted_delta)) and withheld['rgb'] == list(omitted_color), withheld
        point(withheld['projectMetres'], project(omitted_delta), tolerance=1e-8)
        pick_wall_state(editor, (0, 1.25, 8), 90, target_key, 'EI 60')
        frame_survey_evidence_from_authored(editor, omitted, withheld['projectMetres'])

        small = wait_operation(editor, 'import-survey', sourceKey=target_key, path=str(measured),
                               surveyProfile=profile, observedSurveySamples=observed)
        assert check_survey_draw(small, sample_count, 0)['registration']['profile'] == profile
        fitted = wait_operation(editor, 'fit-survey', surveyLandmarks=landmarks)
        fit = check_survey_draw(fitted, sample_count, sample_count)
        assert fit['bindingValid'] and fit['sourceKey'] == target_key and fit['canUndo'], fit
        registration = fit['registration']
        assert registration['method'] == 'landmark-fit' and registration['landmarks'] == landmarks, registration
        assert registration['target']['fingerprint'] == target['fingerprint'], registration
        assert registration['target']['projectFromIfcMetres'] == target['projectFromSourceMeters'], registration
        assert all(math.isclose(actual, expected, abs_tol=1e-8, rel_tol=0)
                   for actual, expected in zip(registration['projectFromRebasedMetres'], pose, strict=True)), registration
        assert fit['fit']['fitRmsMetres'] < 1e-8 and fit['fit']['checkRmsMetres'] < 1e-8, fit
        for row in fit['samples']:
            delta = control_deltas[row['index']]
            assert row['rawXyz'] == list(raw(delta)) and row['rgb'] == [220, 50, 35], row
            point(row['projectMetres'], project(delta), tolerance=1e-8)
        point(fitted['surveyObjects'][0]['origin'], translation, tolerance=1e-6)
        expect_survey_rollback(editor, fitted, 'fit-survey', 'different IFC source',
                               sourceKey='other-source', surveyLandmarks=landmarks)

        def capture_survey_view(name):
            editor.command('aim', eye=(1, 1.6, 7.25), yaw=90)
            editor.command('snapshot')
            screenshot = work / name
            editor.command('screenshot', path=str(screenshot))
            return wait_for_png(editor, screenshot)

        screenshot = capture_survey_view('registered-ifc-survey-points.png')

        bad_landmarks = [*landmarks]
        bad_target = list(landmarks[3]['projectMetres'])
        bad_target[0] += 0.75
        bad_landmarks[3] = {**landmarks[3], 'projectMetres': bad_target}
        bad = wait_operation(editor, 'fit-survey', surveyLandmarks=bad_landmarks)['survey']
        assert bad['fit']['fitRmsMetres'] > 0.15 and bad['fit']['residuals'][3]['distanceMetres'] > 0.2, bad
        recovered = wait_operation(editor, 'undo-survey')
        assert recovered['survey']['registration'] == registration and recovered['survey']['canRedo'], recovered

        degenerate = [{'sampleIndex': index, 'projectMetres': [index, 0, 0], 'checkOnly': False}
                      for index in range(3)]
        expect_survey_rollback(editor, recovered, 'fit-survey', 'non-collinear', surveyLandmarks=degenerate)
        supplied = list(pose)
        supplied[12] += 0.75
        manual = wait_operation(editor, 'set-survey-pose', surveyTransform=supplied, surveyLandmarks=landmarks)
        manual_state = check_survey_draw(manual, sample_count, sample_count)
        assert manual_state['registration']['method'] == 'manual', manual_state
        assert manual_state['registration']['projectFromRebasedMetres'] == supplied, manual_state
        assert math.isclose(manual_state['fit']['checkRmsMetres'], 0.75, abs_tol=1e-8), manual_state
        point(manual_state['samples'][0]['projectMetres'], (3.25, 2, 3), tolerance=1e-8)
        undo = wait_operation(editor, 'undo-survey')['survey']
        assert undo['registration'] == registration and undo['canRedo'], undo
        redo = wait_operation(editor, 'redo-survey')['survey']
        assert redo['registration'] == manual_state['registration'] and redo['canUndo'], redo
        back = wait_operation(editor, 'undo-survey')
        assert back['survey']['registration'] == registration, back
        hidden = wait_operation(editor, 'survey-visibility', visible=False)
        assert not check_survey_draw(hidden, sample_count, 0)['registration']['visible'], hidden
        hidden_screenshot = capture_survey_view('ifc-survey-hidden.png')
        from PIL import Image
        with Image.open(screenshot) as colored, Image.open(hidden_screenshot) as baseline:
            assert colored.size == baseline.size
            width, height = colored.size
            region = (width // 6, height // 5, width * 5 // 6, height * 4 // 5)
            def rgb_pixels(image):
                channels = iter(image.convert('RGB').crop(region).tobytes())
                return zip(channels, channels, channels, strict=True)

            scan_pixels = rgb_pixels(colored)
            base_pixels = rgb_pixels(baseline)
            colored_witnesses = sum(
                green > red + 25 and blue > red + 25 and
                max(abs(value - base) for value, base in zip((red, green, blue), unadorned, strict=True)) > 20
                for (red, green, blue), unadorned in zip(scan_pixels, base_pixels, strict=True)
            )
            assert colored_witnesses >= 40, (colored_witnesses, screenshot, hidden_screenshot)
        shown = wait_operation(editor, 'survey-visibility', visible=True)
        assert check_survey_draw(shown, sample_count, sample_count)['registration'] == registration, shown

        wait_operation(editor, 'save-survey', path=str(sidecar))
        saved = json.loads(sidecar.read_bytes())
        assert saved['format'] == 'VulkanSceneRendererSurveyRegistration' and saved['version'] == 1, saved
        assert saved['method'] == 'landmark-fit' and saved['landmarks'] == landmarks, saved
        assert saved['origin'] == list(raw_origin) and saved['surveyFingerprint'] == fingerprint(measured), saved
        assert saved['target']['fingerprint'] == fingerprint(design) and saved['target']['metresPerIfcUnit'] == 0.001, saved
        assert saved['projectFromRebasedMetres'] == registration['projectFromRebasedMetres'], saved
        for reference, original in ((saved['surveyPath'], measured), (saved['target']['ifcPath'], design)):
            relative = Path(reference)
            assert not relative.is_absolute() and (sidecar.parent / relative).resolve() == original, saved

    with running_editor(probe, work / 'editor-survey-reopen', settings, expected_revision) as editor:
        wrong = wait_operation(editor, 'add', path=str(revised), name='Revised design')
        expect_survey_rollback(editor, wrong, 'open-survey', 'Open the recorded IFC revision', path=str(sidecar))
        right = wait_operation(editor, 'add', path=str(design), name='Exact design')
        exact_key = source(right, 'Exact design')['key']
        opened = wait_operation(editor, 'open-survey', sourceKey=exact_key, path=str(sidecar),
                                observedSurveySamples=observed)
        restored = check_survey_draw(opened, sample_count, sample_count)
        assert restored['bindingValid'] and restored['sourceKey'] == exact_key, restored
        assert Path(restored['registrationPath']) == sidecar and restored['registration'] == registration, restored
        assert restored['fit']['checkRmsMetres'] < 1e-8, restored

        exact_xyz = measured.read_bytes()
        changed_xyz = exact_xyz.replace(b'220 50 35', b'221 50 35', 1)
        assert changed_xyz != exact_xyz and len(changed_xyz) == len(exact_xyz)
        measured.write_bytes(changed_xyz)
        try:
            expect_survey_rollback(editor, opened, 'open-survey', 'XYZ file differs',
                                   sourceKey=exact_key, path=str(sidecar))
        finally:
            measured.write_bytes(exact_xyz)

    assert digest(camera_path) == camera_digest
    print('Survey replay verified measured XYZ/RGB retention above the native draw cap, guarded sample framing, known rigid fit with '
          'withheld controls, bad and degenerate correspondences, supplied pose and undo/redo, and relative sidecar '
          'reopen with independent stale IFC and XYZ rejection.', flush=True)


def write_deviation_walls(path):
    # An independent analytic fixture, with IFC millimetres and planar bodies.
    lines = [
        'ISO-10303-21;', 'HEADER;', "FILE_DESCRIPTION(('Survey comparison walls'),'2;1');",
        "FILE_NAME('deviation-walls.ifc','2026-11-30T00:00:00',('Container'),('Container'),'Container','Container','');",
        "FILE_SCHEMA(('IFC4'));", 'ENDSEC;', 'DATA;', '#1=IFCSIUNIT(*,.LENGTHUNIT.,.MILLI.,.METRE.);',
        '#2=IFCUNITASSIGNMENT((#1));', "#3=IFCPROJECT('0AAAAAAAAAAAAAAAAAAAAA',$,'Site',$,$,$,$,(#14),#2);",
        '#10=IFCCARTESIANPOINT((0.,0.,0.));', '#11=IFCDIRECTION((0.,0.,1.));', '#12=IFCDIRECTION((1.,0.,0.));',
        '#13=IFCAXIS2PLACEMENT3D(#10,#11,#12);', "#14=IFCGEOMETRICREPRESENTATIONCONTEXT($,'Model',3,1.E-5,#13,$);",
        '#15=IFCLOCALPLACEMENT($,#13);',
    ]
    panels = [('Offset wall', 0, 0), ('Within tolerance', 2000, 0), ('Unscanned wall', 4000, 0),
              ('Nearby A', 6000, 0), ('Nearby B', 6000, -40)]
    for index, (name, x, y) in enumerate(panels):
        step = 100 + index * 10
        guid = f'1{"A" * 19}{index:02}'
        lines.extend([
            f'#{step}=IFCCARTESIANPOINTLIST3D((({x}.,{y}.,0.),({x + 1400}.,{y}.,0.),'
            f'({x + 1400}.,{y}.,2000.),({x}.,{y}.,2000.)));',
            f'#{step + 1}=IFCTRIANGULATEDFACESET(#{step},$,.F.,((1,2,3),(1,3,4)),$);',
            f"#{step + 2}=IFCSHAPEREPRESENTATION(#14,'Body','Tessellation',(#{step + 1}));",
            f'#{step + 3}=IFCPRODUCTDEFINITIONSHAPE($,$,(#{step + 2}));',
            f"#{step + 4}=IFCWALL('{guid}',$,'{name}',$,$,#15,#{step + 3},$,.NOTDEFINED.);",
        ])
    path.write_text('\n'.join([*lines, 'ENDSEC;', 'END-ISO-10303-21;', '']), encoding='ascii')


def exercise_survey_deviation(probe, work, expected_revision):
    work.mkdir(parents=True)
    target_path = work / 'design.ifc'
    other_path = work / 'adjacent-source.ifc'
    scan = work / 'measured.xyz'
    report = work / 'reports' / 'surface-comparison.json'
    report.parent.mkdir()
    write_deviation_walls(target_path)
    copyfile(target_path, other_path)

    def grid(x, offset):
        return [(x + i * 0.075, j * 0.075, offset) for j in range(1, 27) for i in range(1, 19)]

    offset = grid(0, 0.020)
    within = grid(2, 0.006)
    outlier = (0.7, 1.0, 0.2)
    ambiguous = (6.7, 1.0, 0.020)
    unmatched = (9.0, 1.0, 0.0)
    rows = [*offset, *within, outlier, ambiguous, unmatched]
    # Encode the analytic scene in surveyed ENH millimetres. Rebasing and a
    # +90-degree Y rotation must recover the project-space witnesses below.
    origin = (64_131_000, 63_317_000, 300_000)
    x0, y0, z0 = rows[0]
    profile = {'axes': 'enh', 'metresPerUnit': 0.001}

    def raw_xyz(point):
        x, y, z = point
        return (origin[0] - (z - z0) * 1000, origin[1] - (x - x0) * 1000, origin[2] + (y - y0) * 1000)

    scan.write_text(''.join(' '.join(format(value, '.17g') for value in raw_xyz(row)) + '\n'
                            for row in rows), encoding='ascii')
    fit_indices = [0, 17, 18 * 25]
    check_indices = [len(offset) + 18 * 6 + 5, len(offset) + 18 * 12 + 12]
    landmarks = [{'sampleIndex': index, 'projectMetres': list(rows[index]), 'checkOnly': index in check_indices}
                 for index in (*fit_indices, *check_indices)]
    expected_pose = [0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, *rows[0], 1]
    outlier_index = len(rows) - 3
    watched = [0, len(offset), outlier_index, outlier_index + 1, outlier_index + 2]
    settings = {'toleranceMetres': 0.010, 'coverageRadiusMetres': 0.12,
                'searchRadiusMetres': 0.5, 'ambiguityMetres': 0.002}
    camera_path = work / 'survey-pair-camera.gltf'
    review_settings = section_camera_settings(editor_settings(work), camera_path, SURVEY_AUTHORED_EYE)
    camera_digest = digest(camera_path)

    def draw(state, source_id, count):
        item, = state['surveyObjects']
        assert item['sourceId'] == source_id and item['nativeDraws'] > 0 and item['visible'], item
        assert item['nativePoints'] == count and state['survey']['deviation']['displayedPoints'] == count, state

    with running_editor(probe, work / 'editor', review_settings, expected_revision) as editor:
        first = wait_operation(editor, 'add', path=str(target_path), name='Design')
        target = source(first, 'Design')
        assert target['placed'] and target['metresPerSourceUnit'] == 0.001, target
        other = wait_operation(editor, 'add', path=str(other_path), name='Nearby source')
        other_key = source(other, 'Nearby source')['key']
        imported = wait_operation(editor, 'import-survey', path=str(scan), sourceKey=target['key'],
                                  surveyProfile=profile, observedSurveySamples=watched)
        pending = check_survey_draw(imported, len(rows), 0)
        assert pending['registration']['method'] == 'unregistered', pending
        registered = wait_operation(editor, 'fit-survey', surveyLandmarks=landmarks)
        surveyed = check_survey_draw(registered, len(rows), len(rows))
        fitted = surveyed['registration']
        assert surveyed['bindingValid'] and surveyed['sourceKey'] == target['key'], surveyed
        assert fitted['method'] == 'landmark-fit' and fitted['landmarks'] == landmarks, fitted
        assert fitted['profile'] == profile and fitted['origin'] == list(origin), fitted
        pose = fitted['projectFromRebasedMetres']
        assert all(math.isclose(actual, expected, rel_tol=0, abs_tol=1e-8)
                   for actual, expected in zip(pose, expected_pose, strict=True)), fitted
        fit = surveyed['fit']
        assert len(fit['residuals']) == len(landmarks) and fit['maximumMetres'] < 1e-8, fit
        assert fit['fitRmsMetres'] < 1e-8 and fit['checkRmsMetres'] < 1e-8, fit
        (work / 'landmark-fit.json').write_text(json.dumps(fit, indent=2) + '\n', encoding='utf-8')
        expect_survey_rollback(editor, registered, 'analyze-survey-deviation', 'different IFC source',
                               sourceKey=other_key, deviationDisplay='tolerance', deviationSettings=settings)
        analyzed = wait_operation(editor, 'analyze-survey-deviation', sourceKey=target['key'],
                                  deviationDisplay='tolerance', deviationSettings=settings)
        result = analyzed['survey']['deviation']
        elements = {row['name']: row for row in result['elements']}
        shifted = elements['Offset wall']
        inside = elements['Within tolerance']
        unknown = elements['Unscanned wall']
        assert len(elements) == 5 and len({row['id'] for row in elements.values()}) == 5, elements
        assert result['matched'] == len(offset) + len(within) + 1, result
        assert result['ambiguous'] == result['unmatched'] == 1, result
        assert shifted['samples'] == shifted['outside'] == len(offset) + 1, shifted
        assert inside['samples'] == len(within) and inside['outside'] == 0, inside
        assert unknown['samples'] == unknown['observedProbes'] == 0 and unknown['totalProbes'] > 0, unknown
        assert unknown['median'] is None and shifted['observedProbes'] > 0 and inside['observedProbes'] > 0, elements
        # These walls have a plane at z=0 in project coordinates, independently of the engine's BVH.
        point((shifted['median'], shifted['p95'], shifted['maximum']), (0.020, 0.020, 0.2), tolerance=2e-6)
        point((inside['median'], inside['p95'], inside['maximum']), (0.006, 0.006, 0.006), tolerance=2e-6)
        measured, _, isolated, tie, miss = result['samples']
        point(measured['measured'], rows[0], tolerance=1e-10)
        point(measured['match']['design'], (*rows[0][:2], 0.0), tolerance=2e-6)
        assert isolated['match']['id'] == shifted['id'], isolated
        point(isolated['measured'], outlier, tolerance=1e-10)
        point(isolated['match']['design'], (*outlier[:2], 0.0), tolerance=2e-6)
        assert {tie['match']['id'], tie['competitor']['id']} == {elements['Nearby A']['id'], elements['Nearby B']['id']}, tie
        assert miss['match'] is None and miss['competitor'] is None, miss
        assert result['elapsedMilliseconds'] > 0 and result['estimatedPeakBytes'] > 0, result
        draw(analyzed, 'survey:deviation-points', len(rows))

        wait_operation(editor, 'visibility', sourceKey=other_key, visible=False)

        def capture(name):
            editor.command('aim', eye=(3.7, 1, 7), yaw=90)
            editor.command('snapshot')
            image = work / name
            editor.command('screenshot', path=str(image))
            return wait_for_png(editor, image)

        tolerance_image = capture('survey-tolerance.png')
        filtered = wait_operation(editor, 'survey-deviation-display', deviationDisplay='tolerance',
                                  deviationOccurrence=shifted['id'])
        draw(filtered, 'survey:deviation-points', len(offset) + 1)
        frame_survey_evidence_from_authored(editor, outlier_index, outlier, matched=isolated['match']['design'])
        covered = wait_operation(editor, 'survey-deviation-display', deviationDisplay='coverage')
        draw(covered, 'survey:coverage-probes', result['probeCount'])
        coverage_image = capture('survey-coverage.png')
        only_unknown = wait_operation(editor, 'survey-deviation-display', deviationDisplay='coverage',
                                      deviationOccurrence=unknown['id'])
        draw(only_unknown, 'survey:coverage-probes', unknown['totalProbes'])
        unknown_image = capture('survey-coverage-unknown-wall.png')
        hidden = wait_operation(editor, 'survey-visibility', visible=False)
        assert hidden['survey']['deviation']['elements'] == result['elements'] and not hidden['surveyObjects'], hidden
        baseline = capture('survey-evidence-hidden.png')
        visible_again = wait_operation(editor, 'undo-survey')
        assert visible_again['survey']['deviation']['elements'] == result['elements'], visible_again
        draw(visible_again, 'survey:coverage-probes', unknown['totalProbes'])
        hidden_again = wait_operation(editor, 'redo-survey')
        assert hidden_again['survey']['deviation']['elements'] == result['elements'] and not hidden_again['surveyObjects'], hidden_again

        from PIL import Image
        def pixels(image):
            values = iter(image.convert('RGB').tobytes())
            return zip(values, values, values, strict=True)

        def hues(path, base):
            teal = orange = amber = 0
            with Image.open(path) as layer:
                for pixel, reference in zip(pixels(layer), pixels(base), strict=True):
                    if max(abs(a - b) for a, b in zip(pixel, reference, strict=True)) <= 22:
                        continue
                    red, green, blue = pixel
                    teal += green > red + 24 and blue > red + 24
                    orange += red > green + 28 and green > blue + 16
                    amber += red > blue + 30 and green > blue + 24 and red >= green
            return teal, orange, amber

        with Image.open(baseline) as base:
            tolerance_colors = hues(tolerance_image, base)
            coverage_colors = hues(coverage_image, base)
            unknown_colors = hues(unknown_image, base)
            assert tolerance_colors[0] >= 20 and tolerance_colors[1] >= 20, tolerance_colors
            assert coverage_colors[0] >= 20 and coverage_colors[2] >= 20, coverage_colors
            assert unknown_colors[2] >= 20 and unknown_colors[0] < unknown_colors[2] // 5, unknown_colors

        wait_operation(editor, 'export-survey-deviation', path=str(report),
                       surveySampleIndex=outlier_index, surveyDeviationPair=True)
        saved = json.loads(report.read_bytes())
        assert saved['format'] == 'VulkanSceneRendererSurveyDeviation' and saved['settings'] == settings, saved
        assert saved['targetSourceKey'] == target['key'] and saved['distanceConvention'] == 'unsigned-project-metres', saved
        registration = saved['registration']
        assert registration['surveyFingerprint'] == fingerprint(scan), registration
        assert registration['target']['fingerprint'] == fingerprint(target_path), registration
        assert registration['method'] == 'landmark-fit' and registration['landmarks'] == landmarks, registration
        exported_profile = {'axes': 'easting-northing-height', 'metresPerUnit': profile['metresPerUnit']}
        assert registration['profile'] == exported_profile, registration
        assert registration['origin'] == list(origin), registration
        assert registration['projectFromRebasedMetres'] == pose, registration
        for relative, original in ((registration['surveyPath'], scan), (registration['target']['ifcPath'], target_path)):
            assert not Path(relative).is_absolute() and (report.parent / relative).resolve() == original, registration
        inspected = saved['inspectedSample']
        assert inspected['sampleIndex'] == outlier_index and inspected['originalXyz'] == list(raw_xyz(outlier)), inspected
        point(inspected['projectMetres'], outlier, tolerance=1e-10)
        point(inspected['match']['surfaceProjectMetres'], (0.7, 1, 0), tolerance=2e-6)
        exported = {row['name']: row for row in saved['elements']}
        assert exported['Unscanned wall']['coverage']['status'] == 'unknown', exported
        widened = wait_operation(editor, 'analyze-survey-deviation', deviationDisplay='tolerance',
                                 deviationSettings={**settings, 'toleranceMetres': 0.025})
        widened_shift = next(row for row in widened['survey']['deviation']['elements'] if row['id'] == shifted['id'])
        assert widened_shift['outside'] == 1 and widened_shift['median'] == shifted['median'], widened_shift
        changed_pose = pose.copy()
        changed_pose[14] += 0.01
        invalidated = wait_operation(editor, 'set-survey-pose', surveyTransform=changed_pose)
        assert invalidated['survey']['deviation'] is None, invalidated
    assert digest(camera_path) == camera_digest
    print(f'Survey deviation native replay verified landmark fit ({fit["fitRmsMetres"]:.3g} m fit RMS and '
          f'{fit["checkRmsMetres"]:.3g} m held-out RMS), 20 mm shift, known surface, outlier, ambiguous and unknown '
          f'coverage, color layers, isolation, guarded pair framing, JSON and pose invalidation. {result["elapsedMilliseconds"]:.1f} ms, '
          f'{result["estimatedPeakBytes"]} estimated working bytes.', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    parser.add_argument('--validation-layer-dir', type=Path, help='Pin validation layers for the focused terrain replays')
    workflow = parser.add_mutually_exclusive_group()
    workflow.add_argument('--site-only', action='store_true', help='Run only the site reference frame replay')
    workflow.add_argument('--site-review-only', action='store_true', help='Run the combined offline site review and relocation')
    workflow.add_argument('--coordination-survey-only', action='store_true',
                          help='Run the mixed-unit clash review and the registered surface comparison')
    workflow.add_argument('--coordination-history-only', action='store_true',
                          help='Run named coordination checks across two real IFC revisions and reopen')
    workflow.add_argument('--terrain-only', action='store_true', help='Run only the terrain crop replay')
    workflow.add_argument('--terrain-clip-only', action='store_true', help='Run only the Belval clipped terrain picking replay')
    workflow.add_argument('--earthworks-only', action='store_true', help='Run only the terrain cut and fill replay')
    workflow.add_argument('--section-only', action='store_true', help='Run only the shared entrance section replay')
    workflow.add_argument('--survey-section-only', action='store_true', help='Run only registered observations in site sections')
    workflow.add_argument('--geology-only', action='store_true', help='Run only geology evidence in site sections')
    workflow.add_argument('--site-map-only', action='store_true', help='Run only the linked offline site map replay')
    workflow.add_argument('--site-map-rotated-nodata-only', action='store_true',
                          help='Run only the rotated NoData edge and outside Site Map picks')
    workflow.add_argument('--site-map-terrain-provenance-only', action='store_true',
                          help='Run only the linked overlapping DTM and DSM Site Map replay')
    workflow.add_argument('--site-map-budget-only', action='store_true',
                          help='Run only the regional Site Map budget fallback replay')
    workflow.add_argument('--neural-capture-only', action='store_true', help='Run only the georeferenced Gaussian capture replay')
    workflow.add_argument('--survey-only', action='store_true', help='Run only the measured survey registration replay')
    workflow.add_argument('--survey-deviation-only', action='store_true', help='Run only scan-to-IFC deviation evidence')
    parser.add_argument('--large-terrain', action='store_true', help='Also check a 2048×2048 source through the renderer')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-ifc-federation-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    executable = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    executable = executable.resolve(strict=True)
    if args.terrain_clip_only:
        exercise_terrain_clip(executable, work / 'terrain-clip', args.expected_revision, args.validation_layer_dir)
        return
    if args.site_map_rotated_nodata_only:
        exercise_site_map_rotated_nodata(executable, work / 'site-map-rotated-nodata', args.expected_revision,
                                         args.validation_layer_dir)
        return
    if args.coordination_survey_only:
        exercise_coordination_review(executable, work / 'coordination', args.expected_revision)
        exercise_survey_deviation(executable, work / 'survey-deviation', args.expected_revision)
        return
    if args.coordination_history_only:
        exercise_coordination_history(executable, work / 'history', args.expected_revision, args.validation_layer_dir)
        return
    if args.site_review_only:
        exercise_site_review(executable, work / 'site-review', args.expected_revision)
        return
    if args.neural_capture_only:
        exercise_neural_capture(executable, work / 'neural-capture', args.expected_revision)
        return
    if args.survey_section_only:
        exercise_section_survey(executable, work / 'section-survey', args.expected_revision)
        return
    if args.geology_only:
        exercise_section_geology(executable, work / 'section-geology', args.expected_revision)
        return
    if args.site_map_budget_only:
        exercise_site_map_budget(executable, work / 'site-map-budget', args.expected_revision)
        return
    if args.site_map_terrain_provenance_only:
        exercise_site_map_terrain_provenance(executable, work / 'site-map-terrain-provenance', args.expected_revision)
        return
    if args.survey_deviation_only:
        exercise_survey_deviation(executable, work / 'survey-deviation', args.expected_revision)
        return
    if args.survey_only:
        exercise_survey(executable, work / 'survey', args.expected_revision)
        return
    if args.earthworks_only:
        exercise_earthworks(executable, work / 'earthworks', args.expected_revision)
        return
    if not (args.site_only or args.terrain_only or args.section_only or args.site_map_only):
        exercise(executable, work, args.expected_revision)
        exercise_survey(executable, work / 'survey', args.expected_revision)
        exercise_survey_deviation(executable, work / 'survey-deviation', args.expected_revision)
    if not (args.terrain_only or args.section_only or args.site_map_only):
        exercise_site(executable, work / 'site', args.expected_revision)
    if not (args.site_only or args.section_only or args.site_map_only):
        exercise_terrain(executable, work / 'terrain', args.expected_revision, args.large_terrain)
        exercise_earthworks(executable, work / 'earthworks', args.expected_revision)
    if not (args.site_only or args.terrain_only or args.site_map_only):
        exercise_site_section(executable, work / 'section', args.expected_revision)
        exercise_section_survey(executable, work / 'section-survey', args.expected_revision)
        exercise_section_geology(executable, work / 'section-geology', args.expected_revision)
    if not (args.site_only or args.terrain_only or args.section_only):
        exercise_site_map(executable, work / 'site-map', args.expected_revision)
        exercise_site_map_terrain_provenance(executable, work / 'site-map-terrain-provenance', args.expected_revision)
        exercise_site_map_budget(executable, work / 'site-map-budget', args.expected_revision)


if __name__ == '__main__':
    main()
