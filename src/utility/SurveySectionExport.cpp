#include "Container/utility/SurveySectionExport.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SurveySection.h"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace std::string_view_literals;

constexpr std::array kColumns{
    "record_type"sv, "metadata_json"sv, "sample_index"sv, "original_x"sv, "original_y"sv, "original_z"sv,
    "original_red"sv, "original_green"sv, "original_blue"sv,
    "project_x_m"sv, "project_y_m"sv, "project_z_m"sv,
    "station_m"sv, "elevation_m"sv, "lateral_offset_m"sv, "terrain_centerline_elevation_m"sv,
    "survey_minus_terrain_m"sv, "ifc_match_status"sv,
    "ifc_occurrence_id"sv, "ifc_global_id"sv, "ifc_surface_x_m"sv, "ifc_surface_y_m"sv, "ifc_surface_z_m"sv,
    "ifc_unsigned_distance_m"sv, "competing_ifc_occurrence_id"sv, "competing_ifc_global_id"sv,
    "competing_ifc_surface_x_m"sv, "competing_ifc_surface_y_m"sv, "competing_ifc_surface_z_m"sv,
    "competing_ifc_unsigned_distance_m"sv};

fs::path ReportFile(const fs::path& path) {
  auto extension = pathToUtf8(path.extension());
  std::ranges::transform(extension, extension.begin(), [](char value) {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
  });
  if (extension != ".csv" || (path.has_root_name() && !path.is_absolute()))
    throw std::invalid_argument("Choose a local .csv destination for the section observations.");
  return fs::absolute(path).lexically_normal();
}

void GuardInputFile(const fs::path& destination, const fs::path& source) {
  const auto input = fs::absolute(source).lexically_normal();
  std::error_code error;
  if (input == destination || fs::equivalent(input, destination, error))
    throw std::invalid_argument("The section CSV destination aliases an input file.");
}

std::string ReportReference(const fs::path& source, const fs::path& directory) {
  const auto relative = source.lexically_relative(directory);
  const auto utf8 = (relative.empty() ? source : relative).generic_u8string();
  return {utf8.begin(), utf8.end()};
}

Json FingerprintJson(const ContentFingerprint& fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

Json ReportMetadata(const SurveySectionResult& result, const SiteFrame& frame, const SiteSection& section,
                    const SiteLayer& terrain, std::string_view targetSourceKey, bool matchedOnly,
                    const fs::path& directory) {
  const auto& registration = result.registration;
  const auto axis = registration.profile.axes == SurveyAxisOrder::XyzYUp ? "xyz-y-up" : "easting-northing-height";
  const auto method = registration.method == SurveyRegistrationMethod::LandmarkFit ? "landmark-fit" : "manual";
  Json landmarks = Json::array();
  for (const auto& landmark : registration.landmarks) {
    landmarks.push_back({{"sampleIndex", landmark.sampleIndex}, {"projectMetres", landmark.projectMetres},
                         {"checkOnly", landmark.checkOnly}});
  }
  Json analysis;
  if (result.deviation) {
    const auto& settings = result.deviation->settings;
    analysis = {{"toleranceMetres", settings.toleranceMetres}, {"searchRadiusMetres", settings.searchRadiusMetres},
                {"ambiguityMetres", settings.ambiguityMetres}, {"coverageRadiusMetres", settings.coverageRadiusMetres}};
  }
  Json conversion;
  if (terrain.heightConversion) {
    conversion = {{"offsetMetres", terrain.heightConversion->offsetMetres}, {"method", terrain.heightConversion->method}};
  }
  const auto& raster = *terrain.terrain;
  const auto& window = raster.window;
  return {{"format", "VulkanSceneRendererSurveySection"}, {"version", 1},
      {"selection", matchedOnly ? "corridor-with-ifc-candidate" : "all-corridor-observations"},
      {"sampleIndexConvention", "Zero-based observation index in the original XYZ"},
      {"section", {{"startEastNorthMetres", section.startEastNorthMetres},
                   {"endEastNorthMetres", section.endEastNorthMetres},
                   {"lengthMetres", result.lengthMetres}, {"surveyHalfWidthMetres", result.halfWidthMetres},
                   {"clipConvention", "Closed A-B endpoint planes and perpendicular corridor boundaries"},
                   {"lateralOffsetConvention", "Positive to the left looking from A to B in east/north coordinates"}}},
      {"siteFrame", {{"horizontalReference", frame.horizontalReference}, {"verticalReference", frame.verticalReference},
                     {"originMetres", frame.originMetres}, {"projectXAngleDegrees", frame.projectXAngleDegrees}}},
      {"registration", {{"method", method}, {"surveyPath", ReportReference(registration.surveyPath, directory)},
                        {"surveyFingerprint", FingerprintJson(registration.surveyFingerprint)},
                        {"profile", {{"axes", axis}, {"metresPerUnit", registration.profile.metresPerUnit}}},
                        {"origin", registration.origin}, {"projectFromRebasedMetres", registration.projectFromRebasedMetres},
                        {"landmarks", std::move(landmarks)},
                        {"target", {{"sourceKey", targetSourceKey}, {"ifcPath", ReportReference(registration.target.ifcPath, directory)},
                                    {"fingerprint", FingerprintJson(registration.target.fingerprint)},
                                    {"metresPerIfcUnit", registration.target.metresPerIfcUnit},
                                    {"projectFromIfcMetres", registration.target.projectFromIfcMetres}}}}},
      {"terrain", {{"layerKey", terrain.key}, {"name", terrain.name}, {"path", ReportReference(terrain.path, directory)},
                   {"fingerprint", FingerprintJson(terrain.fingerprint)},
                   {"horizontalReference", terrain.horizontalReference}, {"verticalReference", terrain.verticalReference},
                   {"heightConversion", std::move(conversion)}, {"projectFromSource", terrain.projectFromSource},
                   {"role", raster.role == SiteTerrainRole::Ground ? "ground" : "surface"},
                   {"elevationMetresPerUnit", raster.metresPerElevationUnit ? Json(*raster.metresPerElevationUnit) : Json(nullptr)},
                   {"crop", std::array{window.x, window.y, window.width, window.height}},
                   {"residualQualified", result.terrainResidualQualified},
                   {"residualConvention", "Survey elevation minus qualified terrain elevation at the projected centerline station"}}},
      {"ifcAnalysisSettings", std::move(analysis)},
      {"ifcDistanceConvention", "Unsigned 3D point-to-IFC surface distance in project metres"}};
}

void AppendQuotedCsv(std::string& out, std::string_view value) {
  out.push_back('"');
  for (const char character : value) {
    if (character == '"') out.push_back('"');
    out.push_back(character);
  }
  out.push_back('"');
}

void AppendSurface(std::string& out, const SurveyDeviationResult* deviation, const SurveySurfaceMatch* hit) {
  if (!hit) {
    out.append(",,,,,,");
    return;
  }
  const auto& occurrence = deviation->elements.at(hit->occurrenceIndex).occurrence;
  out.push_back(',');
  AppendQuotedCsv(out, occurrence.id);
  out.push_back(',');
  // A valid IFC GlobalId is plain text. A malformed authored value cannot
  // become a formula when the CSV is opened in a spreadsheet.
  const bool plainGlobalId = std::ranges::all_of(occurrence.globalId, [](unsigned char value) {
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'z') ||
           (value >= 'A' && value <= 'Z') || value == '_' || value == '$';
  });
  if (plainGlobalId) AppendQuotedCsv(out, occurrence.globalId);
  const auto& surface = hit->surfaceMetres;
  std::format_to(std::back_inserter(out), ",{:.17g},{:.17g},{:.17g},{:.17g}",
                 surface[0], surface[1], surface[2], hit->distanceMetres);
}

void AppendObservation(std::string& out, const SurveySectionObservation& observation, const SurveySample& raw,
                       const SurveyDeviationResult* deviation, const SurveyDeviationSample* analyzed) {
  std::format_to(std::back_inserter(out), "observation,,{},{:.17g},{:.17g},{:.17g},",
                 observation.sampleIndex, raw.xyz[0], raw.xyz[1], raw.xyz[2]);
  if (raw.rgb) std::format_to(std::back_inserter(out), "{},{},{}", (*raw.rgb)[0], (*raw.rgb)[1], (*raw.rgb)[2]);
  else out.append(",,");
  const auto& point = observation.projectMetres;
  std::format_to(std::back_inserter(out), ",{:.17g},{:.17g},{:.17g},{:.17g},{:.17g},{:.17g},",
                 point[0], point[1], point[2], observation.stationMetres,
                 observation.elevationMetres, observation.lateralOffsetMetres);
  if (observation.terrainElevationMetres)
    std::format_to(std::back_inserter(out), "{:.17g}", *observation.terrainElevationMetres);
  out.push_back(',');
  if (observation.terrainResidualMetres)
    std::format_to(std::back_inserter(out), "{:.17g}", *observation.terrainResidualMetres);
  const auto* match = analyzed && analyzed->match ? &*analyzed->match : nullptr;
  const auto* competitor = analyzed && analyzed->competingMatch ? &*analyzed->competingMatch : nullptr;
  out.push_back(',');
  out.append(competitor ? "ambiguous" : match ? "unique" : analyzed ? "unmatched" : "not_analyzed");
  AppendSurface(out, deviation, match);
  AppendSurface(out, deviation, competitor);
  out.append("\r\n");
}

} // namespace

void SaveSurveySectionCsv(const fs::path& path, const SurveySectionResult& result, const SiteFrame& frame,
    const SiteSection& section, const SiteLayer& terrain, std::string_view targetSourceKey,
    bool matchedOnly, std::stop_token stop) {
  checkModelImportCancellation(stop);
  ValidateSurveyRegistration(result.registration);
  if (!result.cloud || result.registration.method == SurveyRegistrationMethod::Unregistered ||
      result.cloud->fingerprint != result.registration.surveyFingerprint || !terrain.terrain ||
      terrain.key != section.terrainLayerKey || section.surveyHalfWidthMetres != result.halfWidthMetres ||
      targetSourceKey.empty() || (matchedOnly && !result.deviation))
    throw std::invalid_argument("The section CSV requires current registered survey and section evidence.");

  const auto file = ReportFile(path);
  GuardInputFile(file, result.cloud->path);
  GuardInputFile(file, result.registration.target.ifcPath);
  GuardInputFile(file, terrain.path);
  const auto metadata = ReportMetadata(result, frame, section, terrain, targetSourceKey, matchedOnly, file.parent_path());
  streamFileAtomically(file, [&](const auto& write) {
    std::string chunk;
    constexpr size_t chunkBytes = 64 * 1024;
    chunk.reserve(chunkBytes);
    for (const auto column : kColumns) {
      if (!chunk.empty()) chunk.push_back(',');
      chunk.append(column);
    }
    chunk.append("\r\nmetadata,");
    AppendQuotedCsv(chunk, metadata.dump());
    chunk.append(kColumns.size() - 2u, ',');
    chunk.append("\r\n");
    for (const auto& observation : result.observations) {
      checkModelImportCancellation(stop);
      const auto index = observation.sampleIndex;
      const auto* analyzed = result.deviation ? &result.deviation->samples.at(index) : nullptr;
      if (matchedOnly && (!analyzed || !analyzed->match)) continue;
      AppendObservation(chunk, observation, result.cloud->samples.at(index), result.deviation.get(), analyzed);
      if (chunk.size() >= chunkBytes) {
        write(chunk);
        chunk.clear();
      }
    }
    checkModelImportCancellation(stop);
    if (!chunk.empty()) write(chunk);
  });
}

} // namespace container::util
