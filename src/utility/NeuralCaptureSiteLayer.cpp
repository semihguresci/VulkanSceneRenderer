#include "Container/utility/NeuralCaptureSiteLayer.h"

#include "Container/utility/GaussianTileManifest.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"
#include "NeuralCaptureSiteLayerJson.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <ranges>
#include <stdexcept>
#include <unordered_set>

#include <nlohmann/json.hpp>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace std::string_view_literals;

constexpr std::array kRepresentations{"gaussianSplats"sv, "nerf"sv, "gaussianTiles"sv};
constexpr std::array kSourceAxes{"yUp"sv, "zUp"sv};
constexpr std::array kSurveyAxes{"eastingNorthingHeight"sv, "northingEastingHeight"sv};
constexpr size_t kMaxSidecarBytes = 2 * 1024 * 1024;
constexpr size_t kMaxCameras = 1024;
constexpr size_t kMaxDependencies = 1024;

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Neural capture: " + std::string(reason));
}

[[nodiscard]] bool SafeText(std::string_view text, size_t limit, bool allowEmpty = false) {
  return (allowEmpty || text.find_first_not_of(' ') != std::string_view::npos) && text.size() <= limit &&
      std::ranges::none_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

[[nodiscard]] std::string GenericPath(const fs::path& path) {
  const auto utf8 = path.generic_u8string();
  return {utf8.begin(), utf8.end()};
}

[[nodiscard]] std::string AsciiLower(std::string text) {
  std::ranges::transform(text, text.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  });
  return text;
}

void ValidatePortablePath(std::string_view text) {
  if (!SafeText(text, 4096) || text.find_first_of("\\:*?\"<>|") != std::string_view::npos)
    Invalid("capture paths must be local and relative");
  for (const auto& part : text | std::views::split('/')) {
    if (part.empty() || part.back() == '.' || part.back() == ' ')
      Invalid("capture paths must use portable, nonempty relative components");
  }
}

[[nodiscard]] fs::path ReadPortablePath(const Json& value) {
  const auto& text = value.get_ref<const std::string&>();
  ValidatePortablePath(text);
  return pathFromUtf8(text);
}

void ValidateFingerprint(const ContentFingerprint& value) {
  if (value.byteSize == 0 || value.digest.size() != 64 || !std::ranges::all_of(value.digest, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    Invalid("capture assets need a positive byte count and lowercase SHA-256");
}

void Fields(const Json& value, size_t count) {
  if (!value.is_object() || value.size() != count) Invalid("unexpected JSON fields");
}

template <typename Enum, size_t Count>
[[nodiscard]] Enum ReadEnum(const Json& value, const std::array<std::string_view, Count>& names) {
  const auto found = std::ranges::find(names, value.get_ref<const std::string&>());
  if (found == names.end()) Invalid("unknown representation or axis convention");
  return static_cast<Enum>(found - names.begin());
}

[[nodiscard]] double ReadNumber(const Json& value) {
  if (!value.is_number()) Invalid("expected a numeric value");
  return value.get<double>();
}

template <size_t Count>
[[nodiscard]] std::array<double, Count> ReadNumbers(const Json& value) {
  if (!value.is_array() || value.size() != Count) Invalid("unexpected numeric array length");
  std::array<double, Count> result;
  for (size_t index = 0; index < result.size(); ++index) result[index] = ReadNumber(value[index]);
  return result;
}

[[nodiscard]] uint32_t ReadCameraDimension(const Json& value) {
  if (!value.is_number_unsigned() || value.get<uint64_t>() > UINT32_MAX)
    Invalid("camera dimensions must be unsigned 32-bit integers");
  return value.get<uint32_t>();
}

[[nodiscard]] Json WriteFile(const SiteNeuralCaptureFile& file) {
  return {{"path", GenericPath(file.path)}, {"fingerprint", {
      {"sha256", file.fingerprint.digest}, {"byteSize", file.fingerprint.byteSize}}}};
}

[[nodiscard]] SiteNeuralCaptureFile ReadFile(const Json& value) {
  Fields(value, 2);
  const auto& fingerprint = value.at("fingerprint");
  Fields(fingerprint, 2);
  const auto& size = fingerprint.at("byteSize");
  if (!size.is_number_unsigned()) Invalid("a file byte count must be unsigned");
  return {ReadPortablePath(value.at("path")),
      {fingerprint.at("sha256").get<std::string>(), size.get<uint64_t>()}};
}

[[nodiscard]] Json ReadSidecar(const fs::path& path) {
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  if (!stream) Invalid("could not open the registration sidecar");
  const auto size = stream.tellg();
  if (size < 0 || static_cast<uintmax_t>(size) > kMaxSidecarBytes)
    Invalid("the registration sidecar exceeds the 2 MiB limit");
  std::string bytes(static_cast<size_t>(size), '\0');
  stream.seekg(0);
  if (!stream.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      stream.peek() != std::char_traits<char>::eof() || stream.bad())
    Invalid("the registration sidecar could not be read consistently");
  std::vector<std::unordered_set<std::string>> keys;
  using Event = Json::parse_event_t;
  return Json::parse(bytes, [&](int depth, Event event, Json& partial) {
    if (depth > 16) Invalid("the registration sidecar is nested too deeply");
    if (event == Event::object_start) keys.emplace_back();
    else if (event == Event::object_end) keys.pop_back();
    else if (event == Event::key && !keys.back().insert(partial.get<std::string>()).second)
      Invalid("duplicate JSON field");
    return true;
  });
}

[[nodiscard]] fs::path CaptureFile(const fs::path& directory, const fs::path& file) {
  const auto display = GenericPath(file);
  std::error_code error;
  const auto resolved = fs::canonical(directory / file, error);
  if (error || !fs::is_regular_file(resolved, error)) Invalid("asset is missing or unreadable: " + display);
  const auto relative = resolved.lexically_relative(directory);
  if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
    Invalid("asset resolves outside the capture directory: " + display);
  return resolved;
}

void CheckCaptureFile(const fs::path& directory, const fs::path& file,
                      const ContentFingerprint& expected, std::stop_token stop) {
  checkModelImportCancellation(stop);
  if (FingerprintFileContent(CaptureFile(directory, file), stop) != expected)
    Invalid("asset fingerprint changed: " + GenericPath(file));
}

[[nodiscard]] const SiteNeuralCapture& Capture(const SiteLayer& layer) {
  if (layer.kind != SiteLayerKind::NeuralCapture || !layer.neuralCapture)
    Invalid("a neural capture layer requires capture metadata");
  return *layer.neuralCapture;
}

[[nodiscard]] SitePoint SurveyMetres(const SiteLayer& layer, SitePoint point) {
  if (layer.axisOrder == SiteAxisOrder::NorthingEastingHeight) std::swap(point[0], point[1]);
  else if (layer.axisOrder != SiteAxisOrder::EastingNorthingHeight) Invalid("unknown survey axis order");
  for (auto& coordinate : point) coordinate *= layer.metresPerUnit;
  return point;
}

[[nodiscard]] std::vector<NeuralCaptureControl> ProjectControls(const SiteFrame& frame, const SiteLayer& layer) {
  const auto& capture = Capture(layer);
  std::vector<NeuralCaptureControl> controls;
  controls.reserve(capture.controls.size());
  for (const auto& control : capture.controls)
    controls.push_back({CanonicalNeuralCapturePoint(capture.sourceAxes, control.source),
        ProjectCoordinates(frame, SurveyMetres(layer, control.surveyTarget)), control.checkOnly});
  return controls;
}

void ValidateMetadata(const SiteFrame& frame, const SiteLayer& layer) {
  ValidateSiteFrame(frame);
  const auto& capture = Capture(layer);
  const auto horizontal = NormalizeSiteReference(layer.horizontalReference);
  if (!SafeText(layer.horizontalReference, 1024) || horizontal != NormalizeSiteReference(frame.horizontalReference) ||
      (horizontal.starts_with("EPSG:") && !IsSiteMapEpsgLabel(horizontal)))
    Invalid("survey and site require the same declared projected horizontal reference");
  if (!SafeText(layer.verticalReference, 1024, true) ||
      (!layer.verticalReference.empty() && NormalizeSiteReference(layer.verticalReference).empty()))
    Invalid("height reference must be a named datum or explicitly unresolved");
  if (!std::isfinite(layer.metresPerUnit) || layer.metresPerUnit <= 0.0)
    Invalid("survey units require a positive finite metre scale");
  if (layer.axisOrder != SiteAxisOrder::EastingNorthingHeight &&
      layer.axisOrder != SiteAxisOrder::NorthingEastingHeight)
    Invalid("unknown survey axis order");
  if (layer.terrain || layer.map || layer.heightConversion)
    Invalid("a capture uses its surveyed registration metadata");
  if (!SafeText(layer.key, 128) || !SafeText(layer.name, 512, true) ||
      layer.path.empty() || layer.path.filename().empty() ||
      layer.path.filename() == "." || layer.path.filename() == "..")
    Invalid("a capture requires a valid key, name, and source path");
  ValidateFingerprint(layer.fingerprint);
  if (capture.representation == NeuralCaptureRepresentation::GaussianSplats) {
    const auto extension = AsciiLower(GenericPath(layer.path.extension()));
    if (extension != ".ply" && extension != ".spz") Invalid("Gaussian splat sources require .ply or .spz files");
  } else if (capture.representation == NeuralCaptureRepresentation::GaussianTiles) {
    if (AsciiLower(GenericPath(layer.path.extension())) != ".vsrtiles" ||
        capture.sourceAxes != NeuralCaptureSourceAxes::YUp || capture.sourceUnits != "metres")
      Invalid("Gaussian tile sources require a .vsrtiles manifest in Y-up metres");
  } else if (capture.representation != NeuralCaptureRepresentation::NeRF) {
    Invalid("unknown capture representation");
  }
  if (capture.sourceAxes != NeuralCaptureSourceAxes::YUp && capture.sourceAxes != NeuralCaptureSourceAxes::ZUp)
    Invalid("unknown source axis convention");
  if (!SafeText(capture.sourceUnits, 128) || !std::ranges::all_of(capture.sourceOrigin,
      [](double coordinate) { return std::isfinite(coordinate); }))
    Invalid("a capture requires native units and a finite canonical source origin");
  const auto& placement = capture.placement;
  const auto finite = [](double value) { return std::isfinite(value); };
  if (!std::ranges::all_of(placement.translationMetres, finite) ||
      !std::ranges::all_of(placement.rotationDegrees, finite) ||
      !std::isfinite(placement.scale) || placement.scale <= 0.0)
    Invalid("preview placement requires finite axes and a positive uniform scale");
  if (capture.representation != NeuralCaptureRepresentation::NeRF &&
      placement != SiteNeuralCapturePlacement{})
    Invalid("editable preview placement requires a radiance field");
  ValidateSiteNeuralCaptureExclusionRegions(capture.exclusionRegions);

  const auto& provenance = capture.provenance;
  if (!SafeText(provenance.captureId, 512) || !SafeText(provenance.method, 512) ||
      !SafeText(provenance.capturedAt, 128, true) || !SafeText(provenance.producer, 512, true) ||
      !SafeText(provenance.notes, 4096, true))
    Invalid("capture provenance requires an identifier, method and valid descriptive text");
  if (capture.controls.size() > kMaxSiteChecks || capture.cameras.size() > kMaxCameras ||
      capture.dependencies.size() > kMaxDependencies)
    Invalid("too many survey controls, cameras or dependencies");

  std::unordered_set<std::string> dependencyNames;
  std::unordered_set<std::string> portableNames{AsciiLower(GenericPath(layer.path.filename()))};
  for (const auto& dependency : capture.dependencies) {
    const auto name = GenericPath(dependency.path);
    ValidatePortablePath(name);
    ValidateFingerprint(dependency.fingerprint);
    if (!portableNames.insert(AsciiLower(name)).second) Invalid("duplicate capture asset path");
    dependencyNames.insert(name);
  }
  std::unordered_set<std::string_view> cameraIds;
  for (const auto& camera : capture.cameras) {
    if (!SafeText(camera.id, 128) || !cameraIds.insert(camera.id).second)
      Invalid("calibrated cameras require unique identifiers");
    if (camera.image && !dependencyNames.contains(GenericPath(*camera.image)))
      Invalid("camera images require a fingerprinted dependency");
    if (!IsRigidSiteTransform(camera.sourceFromCamera) || !camera.width || !camera.height ||
        !std::isfinite(camera.fx) || !std::isfinite(camera.fy) || camera.fx <= 0.0 || camera.fy <= 0.0 ||
        !std::isfinite(camera.cx) || !std::isfinite(camera.cy) ||
        (camera.distortion && !std::ranges::all_of(*camera.distortion, [](double x) { return std::isfinite(x); })))
      Invalid("invalid calibrated camera pose or intrinsics");
  }
}

} // namespace

namespace detail {

Json WriteSiteNeuralCapture(const SiteNeuralCapture& capture) {
  Json transform = nullptr;
  if (capture.surveyTransform) transform = {{"origin", capture.surveyTransform->origin},
      {"surveyFromRebasedSource", capture.surveyTransform->surveyFromRebasedSource}};
  auto controls = Json::array();
  for (const auto& control : capture.controls)
    controls.push_back({{"source", control.source}, {"surveyTarget", control.surveyTarget},
        {"checkOnly", control.checkOnly}});
  auto dependencies = Json::array();
  for (const auto& dependency : capture.dependencies) dependencies.push_back(WriteFile(dependency));
  auto cameras = Json::array();
  for (const auto& camera : capture.cameras)
    cameras.push_back({{"id", camera.id}, {"image", camera.image ? Json(GenericPath(*camera.image)) : Json(nullptr)},
        {"sourceFromCamera", camera.sourceFromCamera}, {"width", camera.width}, {"height", camera.height},
        {"fx", camera.fx}, {"fy", camera.fy}, {"cx", camera.cx}, {"cy", camera.cy},
        {"distortion", camera.distortion ? Json(*camera.distortion) : Json(nullptr)}});
  const auto& provenance = capture.provenance;
  Json result{{"representation", kRepresentations.at(static_cast<size_t>(capture.representation))},
      {"sourceAxes", kSourceAxes.at(static_cast<size_t>(capture.sourceAxes))}, {"sourceUnits", capture.sourceUnits},
      {"sourceOrigin", capture.sourceOrigin}, {"surveyTransform", std::move(transform)},
      {"controls", std::move(controls)}, {"provenance", {{"captureId", provenance.captureId},
          {"method", provenance.method}, {"capturedAt", provenance.capturedAt}, {"producer", provenance.producer},
          {"notes", provenance.notes}}}, {"dependencies", std::move(dependencies)}, {"cameras", std::move(cameras)},
      {"visible", capture.visible}};
  if (capture.placement != SiteNeuralCapturePlacement{})
    result["placement"] = {{"translationMetres", capture.placement.translationMetres},
        {"rotationDegrees", capture.placement.rotationDegrees}, {"scale", capture.placement.scale}};
  if (!capture.exclusionRegions.empty()) {
    auto regions = Json::array();
    for (const auto& region : capture.exclusionRegions)
      regions.push_back({{"boundsMinMetres", region.boundsMinMetres}, {"boundsMaxMetres", region.boundsMaxMetres}});
    result["exclusionRegions"] = std::move(regions);
  }
  return result;
}

SiteNeuralCapture ReadSiteNeuralCapture(const Json& value, bool workspace, bool allowPlacement,
    bool allowExclusionRegions) {
  const bool hasPlacement = workspace && allowPlacement && value.contains("placement");
  const bool hasExclusionRegions = workspace && allowExclusionRegions && value.contains("exclusionRegions");
  if (workspace) Fields(value, 10u + hasPlacement + hasExclusionRegions);
  SiteNeuralCapture capture{.representation = ReadEnum<NeuralCaptureRepresentation>(value.at("representation"),
      kRepresentations), .sourceAxes = ReadEnum<NeuralCaptureSourceAxes>(value.at("sourceAxes"), kSourceAxes),
      .sourceUnits = value.at("sourceUnits").get<std::string>(), .sourceOrigin = ReadNumbers<3>(value.at("sourceOrigin"))};
  const auto& transform = value.at("surveyTransform");
  if (!transform.is_null()) {
    Fields(transform, 2);
    capture.surveyTransform = SiteNeuralCaptureSurveyTransform{ReadNumbers<3>(transform.at("origin")),
        ReadNumbers<16>(transform.at("surveyFromRebasedSource"))};
  }
  const auto& provenance = value.at("provenance");
  Fields(provenance, 5);
  capture.provenance = {provenance.at("captureId").get<std::string>(), provenance.at("method").get<std::string>(),
      provenance.at("capturedAt").get<std::string>(), provenance.at("producer").get<std::string>(),
      provenance.at("notes").get<std::string>()};
  const auto& controls = value.at("controls");
  const auto& dependencies = value.at("dependencies");
  const auto& cameras = value.at("cameras");
  if (!controls.is_array() || controls.size() > kMaxSiteChecks ||
      !dependencies.is_array() || dependencies.size() > kMaxDependencies ||
      !cameras.is_array() || cameras.size() > kMaxCameras)
    Invalid("invalid capture control, camera or dependency list");
  for (const auto& control : controls) {
    Fields(control, 3);
    capture.controls.push_back({ReadNumbers<3>(control.at("source")), ReadNumbers<3>(control.at("surveyTarget")),
        control.at("checkOnly").get<bool>()});
  }
  for (const auto& dependency : dependencies) capture.dependencies.push_back(ReadFile(dependency));
  for (const auto& camera : cameras) {
    Fields(camera, 10);
    const auto& image = camera.at("image");
    const auto& distortion = camera.at("distortion");
    capture.cameras.push_back({.id = camera.at("id").get<std::string>(),
        .image = image.is_null() ? std::nullopt : std::optional{ReadPortablePath(image)},
        .sourceFromCamera = ReadNumbers<16>(camera.at("sourceFromCamera")),
        .width = ReadCameraDimension(camera.at("width")), .height = ReadCameraDimension(camera.at("height")),
        .fx = ReadNumber(camera.at("fx")), .fy = ReadNumber(camera.at("fy")),
        .cx = ReadNumber(camera.at("cx")), .cy = ReadNumber(camera.at("cy")),
        .distortion = distortion.is_null() ? std::nullopt : std::optional{ReadNumbers<5>(distortion)}});
  }
  if (workspace) capture.visible = value.at("visible").get<bool>();
  if (hasPlacement) {
    const auto& placement = value.at("placement");
    Fields(placement, 3);
    capture.placement = {ReadNumbers<3>(placement.at("translationMetres")),
        ReadNumbers<3>(placement.at("rotationDegrees")), ReadNumber(placement.at("scale"))};
  }
  if (hasExclusionRegions) {
    const auto& regions = value.at("exclusionRegions");
    if (!regions.is_array() || regions.size() > kMaxSiteNeuralCaptureExclusionRegions)
      Invalid("invalid capture exclusion region list");
    for (const auto& region : regions) {
      Fields(region, 2);
      capture.exclusionRegions.push_back({ReadNumbers<3>(region.at("boundsMinMetres")),
          ReadNumbers<3>(region.at("boundsMaxMetres"))});
    }
  }
  return capture;
}

} // namespace detail

SitePoint CanonicalNeuralCapturePoint(NeuralCaptureSourceAxes axes, SitePoint point) {
  switch (axes) {
  case NeuralCaptureSourceAxes::YUp: return point;
  case NeuralCaptureSourceAxes::ZUp: return {point[0], point[2], -point[1]};
  }
  Invalid("unknown source axis convention");
}

NeuralCaptureTransform SiteNeuralCaptureTransform(const SiteLayer& layer) {
  return {Capture(layer).sourceOrigin, layer.projectFromSource};
}

NeuralCaptureHeightStatus SiteNeuralCaptureHeightStatus(const SiteFrame& frame, const SiteLayer& layer) {
  const auto site = NormalizeSiteReference(frame.verticalReference);
  const auto capture = NormalizeSiteReference(layer.verticalReference);
  if (site.empty() || capture.empty()) return NeuralCaptureHeightStatus::Unknown;
  return site == capture ? NeuralCaptureHeightStatus::Compatible : NeuralCaptureHeightStatus::Mismatch;
}

NeuralCaptureFit EvaluateSiteNeuralCapture(const SiteFrame& frame, const SiteLayer& layer) {
  auto report = EvaluateNeuralCaptureControls(ProjectControls(frame, layer), SiteNeuralCaptureTransform(layer),
      SiteNeuralCaptureHeightStatus(frame, layer));
  if (Capture(layer).surveyTransform && report.fit.count < 3) {
    report.weakGeometry = false;
    report.geometryDiagnostic.clear();
  }
  return report;
}

SiteMatrix BuildSiteNeuralCaptureTransform(const SiteFrame& frame, const SiteLayer& layer) {
  ValidateMetadata(frame, layer);
  const auto& capture = Capture(layer);
  const auto controls = ProjectControls(frame, layer);
  const auto heightStatus = SiteNeuralCaptureHeightStatus(frame, layer);
  if (!capture.surveyTransform)
    return FitNeuralCaptureControls(controls, capture.sourceOrigin, heightStatus).transform.projectFromRebasedSource;

  const auto& survey = *capture.surveyTransform;
  ValidateNeuralCaptureTransform({capture.sourceOrigin, survey.surveyFromRebasedSource});
  const auto origin = ProjectCoordinates(frame, SurveyMetres(layer, survey.origin));
  auto offsetFrame = frame;
  offsetFrame.originMetres = {};
  auto matrix = survey.surveyFromRebasedSource;
  for (size_t column = 0; column < 4; ++column) {
    const auto index = 4 * column;
    const auto rotated = ProjectCoordinates(offsetFrame, {matrix[index], -matrix[index + 2], matrix[index + 1]});
    for (size_t axis = 0; axis < 3; ++axis) matrix[index + axis] = rotated[axis];
  }
  for (size_t axis = 0; axis < 3; ++axis) matrix[12 + axis] += origin[axis];
  (void)EvaluateNeuralCaptureControls(controls, {capture.sourceOrigin, matrix}, heightStatus);
  return matrix;
}

void RebuildSiteNeuralCaptureLayer(const SiteFrame& frame, SiteLayer& layer) {
  layer.projectFromSource = BuildSiteNeuralCaptureTransform(frame, layer);
}

bool IsValidSiteNeuralCaptureExclusionRegion(const SiteNeuralCaptureExclusionRegion& region) {
  return std::ranges::equal(region.boundsMinMetres, region.boundsMaxMetres, [](double low, double high) {
    return std::isfinite(low) && std::isfinite(high) && low < high;
  });
}

void ValidateSiteNeuralCaptureExclusionRegions(std::span<const SiteNeuralCaptureExclusionRegion> regions) {
  if (regions.size() > kMaxSiteNeuralCaptureExclusionRegions)
    Invalid("too many capture exclusion regions");
  if (!std::ranges::all_of(regions, IsValidSiteNeuralCaptureExclusionRegion))
    Invalid("capture exclusion regions require finite increasing bounds on each project axis");
}

void ValidateSiteNeuralCapture(const SiteFrame& frame, const SiteLayer& layer) {
  ValidateNeuralCaptureTransform(SiteNeuralCaptureTransform(layer));
  const auto expected = BuildSiteNeuralCaptureTransform(frame, layer);
  for (size_t index = 0; index < expected.size(); ++index) {
    const auto scale = (std::max)({1.0, std::abs(expected[index]), std::abs(layer.projectFromSource[index])});
    if (std::abs(layer.projectFromSource[index] - expected[index]) > 1e-10 * scale)
      Invalid("the stored capture placement does not match its survey registration");
  }
}

void InspectSiteNeuralCaptureAssets(const SiteLayer& layer, std::stop_token stop) {
  checkModelImportCancellation(stop);
  const auto& capture = Capture(layer);
  if (!layer.path.is_absolute()) Invalid("capture asset path is unavailable on this computer: " + GenericPath(layer.path));
  std::error_code error;
  const auto directory = fs::canonical(layer.path.parent_path(), error);
  if (error) Invalid("capture asset directory is missing or unreadable: " + GenericPath(layer.path.parent_path()));
  if (capture.representation == NeuralCaptureRepresentation::GaussianTiles) {
    const auto manifest = LoadGaussianTileManifest(CaptureFile(directory, layer.path.filename()), stop);
    if (manifest.sourceFingerprint != layer.fingerprint)
      Invalid("Gaussian tile manifest fingerprint changed");
  } else {
    CheckCaptureFile(directory, layer.path.filename(), layer.fingerprint, stop);
  }
  for (const auto& dependency : capture.dependencies) {
    ValidatePortablePath(GenericPath(dependency.path));
    CheckCaptureFile(directory, dependency.path, dependency.fingerprint, stop);
  }
}

SiteLayer LoadNeuralCaptureSiteLayer(const fs::path& path, const SiteFrame& frame, std::stop_token stop) {
  checkModelImportCancellation(stop);
  try {
    const auto root = ReadSidecar(path);
    Fields(root, 18);
    const auto& version = root.at("version");
    if (root.at("format").get_ref<const std::string&>() != "VulkanSceneRendererNeuralCapture" ||
        !version.is_number_unsigned() || version.get<uint64_t>() != 1)
      Invalid("unsupported registration format or version");
    const auto source = ReadFile(root.at("source"));
    const auto directory = fs::absolute(path).parent_path();
    const auto& height = root.at("verticalReference");
    SiteLayer layer{.key = root.at("key").get<std::string>(), .name = root.at("name").get<std::string>(),
        .kind = SiteLayerKind::NeuralCapture, .path = (directory / source.path).lexically_normal(),
        .fingerprint = source.fingerprint, .horizontalReference = root.at("horizontalReference").get<std::string>(),
        .verticalReference = height.is_null() ? std::string{} : height.get<std::string>(),
        .axisOrder = ReadEnum<SiteAxisOrder>(root.at("axisOrder"), kSurveyAxes),
        .metresPerUnit = ReadNumber(root.at("metresPerSurveyUnit")),
        .neuralCapture = detail::ReadSiteNeuralCapture(root, false)};
    if (!height.is_null() && layer.verticalReference.empty())
      Invalid("use null for an unresolved height reference");
    RebuildSiteNeuralCaptureLayer(frame, layer);
    (void)CaptureFile(fs::canonical(directory), source.path);
    InspectSiteNeuralCaptureAssets(layer, stop);
    return layer;
  } catch (const Json::exception& error) {
    Invalid("invalid registration JSON: " + std::string(error.what()));
  }
}

} // namespace container::util
