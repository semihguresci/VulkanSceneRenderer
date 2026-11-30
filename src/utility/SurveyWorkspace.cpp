#include "Container/utility/SurveyRegistration.h"
#include "Container/utility/SurveyDeviationReport.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include <nlohmann/json.hpp>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace std::string_view_literals;

constexpr auto kRegistrationFormat = "VulkanSceneRendererSurveyRegistration"sv;
constexpr uint32_t kRegistrationVersion = 1;
constexpr uint64_t kMaxXyzBytes = 256 * 1024 * 1024;
constexpr size_t kMaxXyzLineBytes = 256;
constexpr size_t kMaxSidecarBytes = 128 * 1024;
constexpr size_t kMaxPathBytes = 4096;
constexpr std::array kAxisNames{"xyz-y-up"sv, "easting-northing-height"sv};
constexpr std::array kMethodNames{"unregistered"sv, "manual"sv, "landmark-fit"sv};

[[noreturn]] void Invalid(std::string_view message) {
  throw std::invalid_argument("Survey registration: " + std::string(message));
}

[[noreturn]] void InvalidLine(size_t line, std::string_view message) {
  Invalid("XYZ line " + std::to_string(line) + ": " + std::string(message));
}

std::string GenericPath(const fs::path& path) {
  const auto encoded = path.generic_u8string();
  return {encoded.begin(), encoded.end()};
}

bool DrivePrefix(std::string_view path) {
  if (path.size() < 2 || path[1] != ':') return false;
  return (path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z');
}

bool AbsoluteSpelling(std::string_view path) {
  return path.starts_with('/') || (DrivePrefix(path) && path.size() > 2 && path[2] == '/');
}

void ValidateFilePath(const fs::path& path, std::string_view extension) {
  const auto text = GenericPath(path);
  const auto colon = text.find(':', DrivePrefix(text) ? 2 : 0);
  if (text.empty() || text.size() > kMaxPathBytes || path.filename().empty() ||
      path.filename() == "." || path.filename() == ".." || text.find('\\') != std::string::npos ||
      colon != std::string::npos || ((path.has_root_name() || DrivePrefix(text)) && !AbsoluteSpelling(text)) ||
      std::ranges::any_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; }))
    Invalid("expected a portable file path");
  auto actual = GenericPath(path.extension());
  std::ranges::transform(actual, actual.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  });
  if (actual != extension) Invalid("expected a " + std::string(extension) + " file");
}

fs::path LocalFile(const fs::path& path, std::string_view extension) {
  ValidateFilePath(path, extension);
  if (!path.is_absolute() && AbsoluteSpelling(GenericPath(path)))
    Invalid("the selected file is rooted on another platform");
  return fs::absolute(path).lexically_normal();
}

fs::path ResolveFile(const fs::path& path, const fs::path& parent) {
  // A foreign absolute path survives a move as a reference for relinking.
  if (!path.is_absolute() && AbsoluteSpelling(GenericPath(path))) return path;
  return (parent / path).lexically_normal();
}

std::string StoreFile(const fs::path& path, const fs::path& parent) {
  const auto resolved = ResolveFile(path, parent);
  if (!resolved.is_absolute()) return GenericPath(resolved);
  const auto relative = resolved.lexically_relative(parent);
  auto text = GenericPath(relative);
  if (text.empty() || text.size() > kMaxPathBytes) text = GenericPath(resolved);
  if (text.size() > kMaxPathBytes) Invalid("the stored path exceeds its byte limit");
  return text;
}

fs::path ReadFilePath(const Json& value, const fs::path& parent, std::string_view extension) {
  const auto& text = value.get_ref<const std::string&>();
  if (text.find('\\') != std::string::npos || text.find('\0') != std::string::npos)
    Invalid("expected a UTF-8 path with forward slashes");
  const auto path = pathFromUtf8(text);
  ValidateFilePath(path, extension);
  return ResolveFile(path, parent);
}

void GuardInputFile(const fs::path& destination, const fs::path& source) {
  const auto resolved = ResolveFile(source, destination.parent_path());
  std::error_code error;
  if (resolved == destination || (resolved.is_absolute() && fs::equivalent(resolved, destination, error)))
    Invalid("the sidecar destination aliases a measured or IFC input");
}

void ValidateFingerprint(const ContentFingerprint& fingerprint) {
  if (fingerprint.byteSize == 0 || fingerprint.digest.size() != 64 ||
      !std::ranges::all_of(fingerprint.digest, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    Invalid("expected a nonempty source and a lowercase SHA-256 fingerprint");
}

bool FinitePoint(const SitePoint& point) {
  return std::ranges::all_of(point, [](double coordinate) { return std::isfinite(coordinate); });
}

template <typename Enum, size_t Count>
std::string_view EnumName(Enum value, const std::array<std::string_view, Count>& names) {
  const auto index = static_cast<size_t>(value);
  if (index >= names.size()) Invalid("unknown survey enumeration");
  return names[index];
}

template <typename Enum, size_t Count>
Enum ReadEnum(const Json& value, const std::array<std::string_view, Count>& names) {
  const auto& name = value.get_ref<const std::string&>();
  const auto found = std::ranges::find(names, name);
  if (found == names.end()) Invalid("unknown survey enumeration");
  return static_cast<Enum>(found - names.begin());
}

void Fields(const Json& object, size_t count) {
  if (!object.is_object() || object.size() != count) Invalid("unexpected JSON fields");
}

uint64_t ReadUnsigned(const Json& value) {
  if (!value.is_number_unsigned()) Invalid("expected an unsigned integer");
  return value.get<uint64_t>();
}

double ReadNumber(const Json& value) {
  if (!value.is_number()) Invalid("expected a numeric survey field");
  return value.get<double>();
}

template <size_t Count>
std::array<double, Count> ReadCoordinates(const Json& value) {
  if (!value.is_array() || value.size() != Count) Invalid("unexpected coordinate or matrix dimensions");
  std::array<double, Count> numbers;
  std::ranges::transform(value, numbers.begin(), ReadNumber);
  return numbers;
}

Json WriteFingerprint(const ContentFingerprint& fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

ContentFingerprint ReadFingerprint(const Json& value) {
  Fields(value, 2);
  return {value.at("sha256").get<std::string>(), ReadUnsigned(value.at("byteSize"))};
}

Json ParseSidecar(std::istream& input) {
  std::string bytes(kMaxSidecarBytes + 1, '\0');
  input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (input.bad() || !input.eof() || static_cast<size_t>(input.gcount()) > kMaxSidecarBytes)
    Invalid("could not read a sidecar within the 128 KiB limit");
  bytes.resize(static_cast<size_t>(input.gcount()));
  std::array<std::unordered_set<std::string>, 12> keys;
  return Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json& parsed) {
    if (depth < 0 || static_cast<size_t>(depth + 1) >= keys.size()) Invalid("JSON nesting limit exceeded");
    if (event == Json::parse_event_t::object_start) keys[static_cast<size_t>(depth + 1)].clear();
    if (event == Json::parse_event_t::key &&
        !keys[static_cast<size_t>(depth)].insert(parsed.get_ref<const std::string&>()).second)
      Invalid("duplicate JSON field");
    return true;
  });
}

bool FieldSpace(char character) {
  return character == ' ' || character == '\t' || character == '\r' || character == '\v' || character == '\f';
}

std::span<const std::string_view> SplitXyzLine(std::string_view line,
                                             std::array<std::string_view, 6>& fields, size_t lineNumber) {
  size_t count = 0;
  while (!line.empty()) {
    const auto start = std::ranges::find_if_not(line, FieldSpace);
    if (start == line.end()) break;
    if (count == fields.size()) InvalidLine(lineNumber, "expected exactly three or six fields");
    const auto end = std::find_if(start, line.end(), FieldSpace);
    fields[count++] = std::string_view(start, end);
    line.remove_prefix(static_cast<size_t>(end - line.begin()));
  }
  return std::span{fields}.first(count);
}

double DecodeCoordinate(std::string_view text, size_t line) {
  if (text.starts_with('+')) {
    text.remove_prefix(1);
    if (text.empty() || text.starts_with('-')) InvalidLine(line, "expected finite decimal XYZ coordinates");
  }
  const auto end = text.data() + text.size();
  double value{};
  const auto result = std::from_chars(text.data(), end, value, std::chars_format::general);
  if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value))
    InvalidLine(line, "expected finite decimal XYZ coordinates");
  return value;
}

uint8_t DecodeColor(std::string_view text, size_t line) {
  const auto end = text.data() + text.size();
  unsigned value{};
  const auto result = std::from_chars(text.data(), end, value);
  if (result.ec != std::errc{} || result.ptr != end || value > 255)
    InvalidLine(line, "expected integer RGB values from 0 to 255");
  return static_cast<uint8_t>(value);
}

void ReadXyzRecords(std::istream& input, std::vector<SurveySample>& points, std::stop_token stop) {
  std::array<char, kMaxXyzLineBytes + 2> line{};
  std::array<std::string_view, 6> fields;
  size_t lineNumber = 0, columns = 0;
  uint64_t bytes = 0;
  while (input.getline(line.data(), static_cast<std::streamsize>(line.size()))) {
    ++lineNumber;
    checkModelImportCancellation(stop);
    const auto consumed = static_cast<size_t>(input.gcount());
    const auto length = consumed - (input.eof() ? 0u : 1u);
    bytes += consumed;
    if (bytes > kMaxXyzBytes) Invalid("XYZ file exceeds the 256 MiB limit");
    if (length > kMaxXyzLineBytes) InvalidLine(lineNumber, "line exceeds 256 bytes");
    const auto tokens = SplitXyzLine(std::string_view(line.data(), length), fields, lineNumber);
    if (tokens.empty()) continue;
    if (columns == 0) columns = tokens.size();
    if ((tokens.size() != 3 && tokens.size() != 6) || tokens.size() != columns)
      InvalidLine(lineNumber, "use three XYZ fields or six XYZ/RGB fields consistently");
    if (points.size() >= kMaxSurveySamples) Invalid("XYZ file exceeds the survey point limit");
    SurveySample point{.xyz = {DecodeCoordinate(tokens[0], lineNumber), DecodeCoordinate(tokens[1], lineNumber),
                              DecodeCoordinate(tokens[2], lineNumber)}};
    if (columns == 6)
      point.rgb = std::array{DecodeColor(tokens[3], lineNumber), DecodeColor(tokens[4], lineNumber),
                             DecodeColor(tokens[5], lineNumber)};
    points.push_back(point);
  }
  if (input.bad()) {
    checkModelImportCancellation(stop);
    Invalid("could not read XYZ records");
  }
  if (!input.eof()) InvalidLine(lineNumber + 1, "line exceeds 256 bytes");
  if (points.empty()) Invalid("XYZ file contains no measured points");
}

} // namespace

SurveyCloud ReadSurveyXyz(const fs::path& path, std::stop_token stop) {
  checkModelImportCancellation(stop);
  SurveyCloud cloud{.path = LocalFile(path, ".xyz")};
  std::error_code error;
  if (!fs::is_regular_file(cloud.path, error)) Invalid("XYZ source is not a readable file");
  if (const auto size = fs::file_size(cloud.path, error); !error && size > kMaxXyzBytes)
    Invalid("XYZ file exceeds the 256 MiB limit");
  cloud.fingerprint = FingerprintFileWhileReading(cloud.path, [&](std::istream& input) {
    ReadXyzRecords(input, cloud.samples, stop);
  }, stop);
  return cloud;
}

void ValidateSurveyRegistration(const SurveyRegistration& value) {
  ValidateFilePath(value.surveyPath, ".xyz");
  ValidateFilePath(value.target.ifcPath, ".ifc");
  ValidateFingerprint(value.surveyFingerprint);
  if (value.surveyFingerprint.byteSize > kMaxXyzBytes) Invalid("XYZ fingerprint exceeds the file byte limit");
  ValidateFingerprint(value.target.fingerprint);
  ValidateSurveyProfile(value.profile);
  if (!std::isfinite(value.target.metresPerIfcUnit) || value.target.metresPerIfcUnit <= 0)
    Invalid("expected positive finite IFC metres per source unit");
  if (!FinitePoint(value.origin)) Invalid("expected a finite raw survey origin");
  if (!IsRigidSiteTransform(value.target.projectFromIfcMetres) ||
      !IsRigidSiteTransform(value.projectFromRebasedMetres))
    Invalid("expected proper rigid project transforms in metres");
  (void)EnumName(value.method, kMethodNames);
  if (value.landmarks.size() > kMaxSurveyLandmarks) Invalid("too many survey landmarks");
  std::unordered_set<uint32_t> samples;
  size_t fitCount = 0;
  for (const auto& landmark : value.landmarks) {
    if (landmark.sampleIndex >= kMaxSurveySamples || !samples.insert(landmark.sampleIndex).second ||
        !FinitePoint(landmark.projectMetres))
      Invalid("landmarks need distinct measured sample indices and finite project coordinates");
    if (!landmark.checkOnly) ++fitCount;
  }
  if (value.method == SurveyRegistrationMethod::LandmarkFit && fitCount < 3)
    Invalid("a fitted registration requires at least three fitting landmarks");
}

SurveyRegistration LoadSurveyRegistration(const fs::path& path) {
  const auto file = LocalFile(path, ".vsrsurvey");
  std::error_code error;
  if (!fs::is_regular_file(file, error)) Invalid("sidecar is not a readable file");
  std::ifstream input(file, std::ios::binary);
  if (!input) Invalid("could not open the sidecar");
  const auto parent = file.parent_path();
  try {
    const auto root = ParseSidecar(input);
    Fields(root, 11);
    if (root.at("format").get_ref<const std::string&>() != kRegistrationFormat ||
        ReadUnsigned(root.at("version")) != kRegistrationVersion)
      Invalid("unsupported sidecar format or version");
    const auto& target = root.at("target");
    const auto& profile = root.at("profile");
    const auto& landmarks = root.at("landmarks");
    Fields(target, 4);
    Fields(profile, 2);
    if (!landmarks.is_array() || landmarks.size() > kMaxSurveyLandmarks) Invalid("unexpected landmark array");
    SurveyRegistration result{
        .surveyPath = ReadFilePath(root.at("surveyPath"), parent, ".xyz"),
        .surveyFingerprint = ReadFingerprint(root.at("surveyFingerprint")),
        .target = {.ifcPath = ReadFilePath(target.at("ifcPath"), parent, ".ifc"),
                   .fingerprint = ReadFingerprint(target.at("fingerprint")),
                   .projectFromIfcMetres = ReadCoordinates<16>(target.at("projectFromIfcMetres")),
                   .metresPerIfcUnit = ReadNumber(target.at("metresPerIfcUnit"))},
        .profile = {.axes = ReadEnum<SurveyAxisOrder>(profile.at("axes"), kAxisNames),
                    .metresPerUnit = ReadNumber(profile.at("metresPerUnit"))},
        .origin = ReadCoordinates<3>(root.at("origin")),
        .projectFromRebasedMetres = ReadCoordinates<16>(root.at("projectFromRebasedMetres")),
        .method = ReadEnum<SurveyRegistrationMethod>(root.at("method"), kMethodNames),
        .visible = root.at("visible").get<bool>()};
    for (const auto& landmark : landmarks) {
      Fields(landmark, 3);
      const auto index = ReadUnsigned(landmark.at("sampleIndex"));
      if (index >= kMaxSurveySamples) Invalid("landmark sample index exceeds the survey point limit");
      result.landmarks.push_back({.sampleIndex = static_cast<uint32_t>(index),
                                  .projectMetres = ReadCoordinates<3>(landmark.at("projectMetres")),
                                  .checkOnly = landmark.at("checkOnly").get<bool>()});
    }
    ValidateSurveyRegistration(result);
    return result;
  } catch (const Json::exception&) {
    Invalid("invalid sidecar JSON or required field type");
  }
}

namespace {
Json RegistrationJson(const SurveyRegistration& value, const fs::path& parent) {
  Json landmarks = Json::array();
  for (const auto& landmark : value.landmarks) {
    landmarks.push_back({{"sampleIndex", landmark.sampleIndex}, {"projectMetres", landmark.projectMetres},
                         {"checkOnly", landmark.checkOnly}});
  }
  return {{"format", kRegistrationFormat}, {"version", kRegistrationVersion},
      {"surveyPath", StoreFile(value.surveyPath, parent)}, {"surveyFingerprint", WriteFingerprint(value.surveyFingerprint)},
      {"target", {{"ifcPath", StoreFile(value.target.ifcPath, parent)},
                  {"fingerprint", WriteFingerprint(value.target.fingerprint)},
                  {"projectFromIfcMetres", value.target.projectFromIfcMetres},
                  {"metresPerIfcUnit", value.target.metresPerIfcUnit}}},
      {"profile", {{"axes", EnumName(value.profile.axes, kAxisNames)}, {"metresPerUnit", value.profile.metresPerUnit}}},
      {"origin", value.origin}, {"projectFromRebasedMetres", value.projectFromRebasedMetres},
      {"method", EnumName(value.method, kMethodNames)}, {"landmarks", std::move(landmarks)}, {"visible", value.visible}};
}

Json OptionalDistance(std::optional<double> value) { return value ? Json(*value) : Json(nullptr); }

Json SurveyEvidenceJson(const SurveyCloud& cloud, const SurveyDeviationResult& result, uint32_t index) {
  const auto& sample = result.samples.at(index);
  const auto matchJson = [&](const std::optional<SurveySurfaceMatch>& match) -> Json {
    if (!match) return nullptr;
    return {{"occurrenceId", result.elements.at(match->occurrenceIndex).occurrence.id},
            {"surfaceProjectMetres", match->surfaceMetres}, {"unsignedDistanceMetres", match->distanceMetres}};
  };
  return {{"sampleIndex", index}, {"originalXyz", cloud.samples.at(index).xyz},
          {"projectMetres", sample.projectMetres}, {"match", matchJson(sample.match)},
          {"competingMatch", matchJson(sample.competingMatch)}};
}
} // namespace

void SaveSurveyRegistration(const fs::path& path, const SurveyRegistration& value) {
  ValidateSurveyRegistration(value);
  const auto file = LocalFile(path, ".vsrsurvey");
  GuardInputFile(file, value.surveyPath);
  GuardInputFile(file, value.target.ifcPath);
  const auto bytes = RegistrationJson(value, file.parent_path()).dump(2) + '\n';
  if (bytes.size() > kMaxSidecarBytes) Invalid("sidecar exceeds the 128 KiB limit");
  writeFileAtomically(file, bytes);
}

void SaveSurveyDeviationReport(const fs::path& path, const SurveyCloud& cloud,
    const SurveyRegistration& registration, std::string_view targetSourceKey,
    const SurveyDeviationResult& result, std::optional<uint32_t> inspectedSample, std::stop_token stop) {
  ValidateSurveyRegistration(registration);
  if (registration.method == SurveyRegistrationMethod::Unregistered ||
      cloud.fingerprint != registration.surveyFingerprint || result.samples.size() != cloud.samples.size())
    throw std::invalid_argument("The deviation report requires the recorded registered survey.");
  const auto file = LocalFile(path, ".json");
  GuardInputFile(file, cloud.path);
  GuardInputFile(file, registration.target.ifcPath);
  const auto& settings = result.settings;
  const Json header = {{"format", "VulkanSceneRendererSurveyDeviation"}, {"version", 1},
      {"targetSourceKey", targetSourceKey}, {"distanceConvention", "unsigned-project-metres"},
      {"sampleIndexConvention", "zero-based data row in the original XYZ"},
      {"coverageConvention", "area-weighted design probes supported by unique matches to the same occurrence"},
      {"registration", RegistrationJson(registration, file.parent_path())},
      {"settings", {{"toleranceMetres", settings.toleranceMetres}, {"searchRadiusMetres", settings.searchRadiusMetres},
                     {"ambiguityMetres", settings.ambiguityMetres}, {"coverageRadiusMetres", settings.coverageRadiusMetres}}},
      {"summary", {{"sampleCount", result.samples.size()}, {"matchedSampleCount", result.matchedSampleCount},
                   {"ambiguousSampleCount", result.ambiguousSampleCount}, {"unmatchedSampleCount", result.unmatchedSampleCount},
                   {"triangleCount", result.triangleCount}, {"degenerateTriangleCount", result.degenerateTriangleCount},
                   {"coverageProbeCount", result.coverage.size()},
                   {"coverageTargetAreaSquareMetres", result.coverageTargetAreaSquareMetres},
                   {"elapsedMilliseconds", result.elapsedMilliseconds},
                   {"estimatedPeakBytes", result.estimatedPeakBytes}}},
      {"inspectedSample", inspectedSample ? SurveyEvidenceJson(cloud, result, *inspectedSample) : Json(nullptr)}};
  streamFileAtomically(file, [&](const auto& append) {
    auto prefix = header.dump(2);
    prefix.pop_back(); // append the streamed element array before the closing brace
    prefix.pop_back();
    append(prefix);
    append(",\n  \"elements\": [");
    bool first = true;
    for (const auto& element : result.elements) {
      checkModelImportCancellation(stop);
      const Json row = {{"occurrenceId", element.occurrence.id}, {"globalId", element.occurrence.globalId},
          {"name", element.occurrence.name}, {"sampleCount", element.sampleCount},
          {"aboveToleranceCount", element.aboveToleranceCount}, {"ambiguousCount", element.ambiguousCount},
          {"medianMetres", OptionalDistance(element.medianMetres)}, {"p95Metres", OptionalDistance(element.p95Metres)},
          {"maximumMetres", OptionalDistance(element.maximumMetres)},
          {"coverage", {{"status", element.observedProbeCount ? "sampled" : "unknown"},
                        {"observedProbes", element.observedProbeCount}, {"totalProbes", element.probeCount},
                        {"observedAreaSquareMetres", element.observedAreaSquareMetres},
                        {"totalAreaSquareMetres", element.totalAreaSquareMetres}}},
          {"representativeSample", element.representativeSampleIndex
              ? SurveyEvidenceJson(cloud, result, *element.representativeSampleIndex) : Json(nullptr)}};
      append(first ? "\n    " : ",\n    ");
      append(row.dump());
      first = false;
    }
    checkModelImportCancellation(stop);
    append("\n  ]\n}\n");
  });
}

} // namespace container::util
