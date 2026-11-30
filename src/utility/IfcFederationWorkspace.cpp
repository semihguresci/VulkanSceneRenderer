#include "Container/utility/IfcFederationWorkspace.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <array>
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

constexpr auto kFormat = "VulkanSceneRendererIfcFederation"sv;
constexpr uint32_t kVersion = 1;
constexpr size_t kMaxWorkspaceBytes = 2 * 1024 * 1024;
constexpr size_t kMaxPathBytes = 32768;
constexpr size_t kMaxKeyBytes = 128;
constexpr size_t kMaxNameBytes = 512;
constexpr size_t kMaxReferenceBytes = 1024;
constexpr size_t kMaxEvidenceBytes = 4096;
constexpr std::array kUnitEvidence{"unknown"sv, "ifc"sv, "manual"sv};
constexpr std::array kCoordinateEvidence{"unknown"sv, "sharedEngineering"sv, "ifcMapConversion"sv, "manual"sv};

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("IFC federation workspace: " + std::string(reason));
}

[[nodiscard]] bool SafeText(std::string_view text, size_t limit, bool allowEmpty = false) {
  return (allowEmpty || !text.empty()) && text.size() <= limit &&
      std::ranges::none_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

[[nodiscard]] std::string GenericPath(const fs::path& path) {
  const auto utf8 = path.generic_u8string();
  return {utf8.begin(), utf8.end()};
}

[[nodiscard]] bool DrivePrefix(std::string_view text) {
  if (text.size() < 2 || text[1] != ':') return false;
  const char prefix = text.front();
  return (prefix >= 'A' && prefix <= 'Z') || (prefix >= 'a' && prefix <= 'z');
}

[[nodiscard]] bool AbsoluteSpelling(std::string_view text) {
  return text.starts_with('/') || (DrivePrefix(text) && text.size() > 2 && text[2] == '/');
}

void ValidatePath(const fs::path& path) {
  const auto text = GenericPath(path);
  if (!SafeText(text, kMaxPathBytes) || path.filename().empty() ||
      path.filename() == "." || path.filename() == ".." ||
      ((path.has_root_name() || DrivePrefix(text)) && !AbsoluteSpelling(text)))
    Invalid("expected a complete file path or a relative filename");
}

[[nodiscard]] fs::path ResolvePath(const fs::path& path, const fs::path& directory) {
  // Retain a rooted path from another OS as a relinking reference.
  if (!path.is_absolute() && AbsoluteSpelling(GenericPath(path))) return path;
  return (directory / path).lexically_normal();
}

[[nodiscard]] std::string StorePath(const fs::path& path, const fs::path& directory) {
  auto resolved = ResolvePath(path, directory);
  if (!resolved.is_absolute()) return GenericPath(resolved);
  const auto relative = resolved.lexically_relative(directory);
  return GenericPath(relative.empty() ? resolved : relative);
}

[[nodiscard]] bool HasExtension(const fs::path& path, std::string_view wanted) {
  auto extension = GenericPath(path.extension());
  std::ranges::transform(extension, extension.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  });
  return extension == wanted;
}

[[nodiscard]] fs::path WorkspaceFile(const fs::path& path) {
  ValidatePath(path);
  if (!HasExtension(path, ".vsrfederation")) Invalid("choose a .vsrfederation file");
  if (!path.is_absolute() && AbsoluteSpelling(GenericPath(path)))
    Invalid("the workspace destination is on an unavailable root");
  return fs::absolute(path).lexically_normal();
}

void ValidateFingerprint(const ContentFingerprint& fingerprint) {
  if (fingerprint.byteSize == 0 || fingerprint.digest.size() != 64 ||
      !std::ranges::all_of(fingerprint.digest, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    Invalid("a nonempty IFC revision requires a lowercase SHA-256 fingerprint");
}

template <typename Enum, size_t Count>
[[nodiscard]] std::string_view EnumName(Enum value, const std::array<std::string_view, Count>& names) {
  const auto index = static_cast<size_t>(value);
  if (index >= names.size()) Invalid("unknown alignment or unit evidence");
  return names[index];
}

template <typename Enum, size_t Count>
[[nodiscard]] Enum ReadEnum(const Json& value, const std::array<std::string_view, Count>& names) {
  const auto& name = value.get_ref<const std::string&>();
  const auto found = std::ranges::find(names, name);
  if (found == names.end()) Invalid("unknown alignment or unit evidence");
  return static_cast<Enum>(found - names.begin());
}

void Fields(const Json& value, size_t count) {
  if (!value.is_object() || value.size() != count) Invalid("unexpected JSON fields");
}

[[nodiscard]] Json WriteFingerprint(const ContentFingerprint& fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

[[nodiscard]] ContentFingerprint ReadFingerprint(const Json& value) {
  Fields(value, 2);
  const auto& size = value.at("byteSize");
  if (!size.is_number_unsigned()) Invalid("a source byte count must be unsigned");
  return {value.at("sha256").get<std::string>(), size.get<uint64_t>()};
}

template <typename T>
[[nodiscard]] Json WriteOptional(const std::optional<T>& value) {
  return value ? Json(*value) : Json(nullptr);
}

[[nodiscard]] std::optional<double> ReadScale(const Json& value) {
  if (value.is_null()) return std::nullopt;
  if (!value.is_number()) Invalid("a source unit scale must be numeric");
  return value.get<double>();
}

[[nodiscard]] std::optional<IfcFederationMatrix> ReadMatrix(const Json& value) {
  if (value.is_null()) return std::nullopt;
  IfcFederationMatrix matrix;
  if (!value.is_array() || value.size() != matrix.size())
    Invalid("a source placement matrix must have 16 column-major entries");
  for (size_t index = 0; index < matrix.size(); ++index) {
    if (!value[index].is_number()) Invalid("a matrix entry must be numeric");
    matrix[index] = value[index].get<double>();
  }
  return matrix;
}

[[nodiscard]] Json WriteSource(const IfcFederationSource& source, const fs::path& directory) {
  return {{"key", source.key}, {"name", source.name}, {"path", StorePath(source.path, directory)},
          {"fingerprint", WriteFingerprint(source.fingerprint)}, {"visible", source.visible},
          {"metresPerSourceUnit", WriteOptional(source.metresPerSourceUnit)},
          {"unitEvidence", EnumName(source.unitEvidence, kUnitEvidence)},
          {"coordinateEvidence", EnumName(source.coordinateEvidence, kCoordinateEvidence)},
          {"coordinateReference", source.coordinateReference},
          {"projectFromSourceMeters", WriteOptional(source.projectFromSourceMeters)},
          {"evidenceNote", source.evidenceNote}};
}

[[nodiscard]] IfcFederationSource ReadSource(const Json& value, const fs::path& directory) {
  Fields(value, 11);
  const auto& storedPath = value.at("path").get_ref<const std::string&>();
  if (!SafeText(storedPath, kMaxPathBytes)) Invalid("invalid IFC path");
  const auto path = pathFromUtf8(storedPath);
  ValidatePath(path);
  return {
      .key = value.at("key").get<std::string>(),
      .name = value.at("name").get<std::string>(),
      .path = ResolvePath(path, directory),
      .fingerprint = ReadFingerprint(value.at("fingerprint")),
      .visible = value.at("visible").get<bool>(),
      .metresPerSourceUnit = ReadScale(value.at("metresPerSourceUnit")),
      .unitEvidence = ReadEnum<IfcFederationUnitEvidence>(value.at("unitEvidence"), kUnitEvidence),
      .coordinateEvidence = ReadEnum<IfcFederationCoordinateEvidence>(value.at("coordinateEvidence"), kCoordinateEvidence),
      .coordinateReference = value.at("coordinateReference").get<std::string>(),
      .projectFromSourceMeters = ReadMatrix(value.at("projectFromSourceMeters")),
      .evidenceNote = value.at("evidenceNote").get<std::string>(),
  };
}

[[nodiscard]] Json WriteSelection(const IfcFederationSelection& selected) {
  return {{"sourceKey", selected.sourceKey}, {"fingerprint", WriteFingerprint(selected.fingerprint)},
          {"ifcGuid", selected.ifcGuid}, {"ifcSourceId", selected.ifcSourceId}};
}

[[nodiscard]] IfcFederationSelection ReadSelection(const Json& value) {
  Fields(value, 4);
  return {.sourceKey = value.at("sourceKey").get<std::string>(),
          .fingerprint = ReadFingerprint(value.at("fingerprint")),
          .ifcGuid = value.at("ifcGuid").get<std::string>(),
          .ifcSourceId = value.at("ifcSourceId").get<std::string>()};
}

[[nodiscard]] Json ReadDocument(const fs::path& path) {
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  if (!stream) Invalid("the workspace file could not be opened");
  const auto size = stream.tellg();
  if (size < 0 || static_cast<uintmax_t>(size) > kMaxWorkspaceBytes)
    Invalid("the workspace file exceeds the 2 MiB limit");
  std::string bytes(static_cast<size_t>(size), '\0');
  stream.seekg(0);
  if (!stream.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      stream.peek() != std::char_traits<char>::eof() || stream.bad())
    Invalid("the workspace file could not be read consistently");

  std::vector<std::unordered_set<std::string>> objectKeys;
  using Event = Json::parse_event_t;
  return Json::parse(bytes, [&](int depth, Event event, Json& partial) {
    if (depth > 16) Invalid("the workspace JSON is nested too deeply");
    if (event == Event::object_start) objectKeys.emplace_back();
    else if (event == Event::object_end) objectKeys.pop_back();
    else if (event == Event::key && !objectKeys.back().insert(partial.get<std::string>()).second)
      Invalid("duplicate JSON field");
    return true;
  });
}

void GuardSaveDestination(const fs::path& target, const IfcFederationWorkspace& workspace) {
  for (const auto& source : workspace.sources) {
    const auto resolved = ResolvePath(source.path, target.parent_path());
    std::error_code error;
    if (resolved == target || (resolved.is_absolute() && fs::equivalent(target, resolved, error)))
      Invalid("the workspace destination aliases an IFC source file");
  }
}

} // namespace

bool IsRigidIfcFederationPlacement(const IfcFederationMatrix& matrix) {
  if (!std::ranges::all_of(matrix, [](double value) { return std::isfinite(value); }) ||
      matrix[3] != 0.0 || matrix[7] != 0.0 || matrix[11] != 0.0 || matrix[15] != 1.0)
    return false;

  constexpr double tolerance = 1e-8;
  for (size_t column = 0; column < 3; ++column) {
    for (size_t other = column; other < 3; ++other) {
      double dot = 0.0;
      for (size_t row = 0; row < 3; ++row)
        dot += matrix[4 * column + row] * matrix[4 * other + row];
      if (!(std::abs(dot - (column == other ? 1.0 : 0.0)) <= tolerance))
        return false;
    }
  }
  const double determinant =
      matrix[0] * (matrix[5] * matrix[10] - matrix[6] * matrix[9]) +
      matrix[1] * (matrix[6] * matrix[8] - matrix[4] * matrix[10]) +
      matrix[2] * (matrix[4] * matrix[9] - matrix[5] * matrix[8]);
  return determinant > 0.0;
}

void ValidateIfcFederationWorkspace(const IfcFederationWorkspace& workspace) {
  if (!SafeText(workspace.key, kMaxKeyBytes)) Invalid("invalid workspace key");
  if (workspace.sources.size() > kMaxIfcFederationSources) Invalid("too many IFC sources");

  std::unordered_set<std::string_view> sourceKeys;
  for (const auto& source : workspace.sources) {
    if (!SafeText(source.key, kMaxKeyBytes) || !sourceKeys.insert(source.key).second)
      Invalid("source keys must be unique and nonempty");
    if (!SafeText(source.name, kMaxNameBytes, true))
      Invalid("invalid source name");
    ValidatePath(source.path);
    if (!HasExtension(source.path, ".ifc")) Invalid("federation sources must be .ifc files");
    ValidateFingerprint(source.fingerprint);

    (void)EnumName(source.unitEvidence, kUnitEvidence);
    const bool unitsKnown = source.unitEvidence != IfcFederationUnitEvidence::Unknown;
    if (source.metresPerSourceUnit.has_value() != unitsKnown)
      Invalid("source unit evidence and scale do not agree");
    if (source.metresPerSourceUnit &&
        (!std::isfinite(*source.metresPerSourceUnit) || *source.metresPerSourceUnit <= 0.0))
      Invalid("the source unit scale must be positive and finite");

    (void)EnumName(source.coordinateEvidence, kCoordinateEvidence);
    if (!SafeText(source.coordinateReference, kMaxReferenceBytes, true) ||
        !SafeText(source.evidenceNote, kMaxEvidenceBytes, true))
      Invalid("invalid coordinate evidence text");
    const bool placed = source.coordinateEvidence != IfcFederationCoordinateEvidence::Unknown;
    if (source.projectFromSourceMeters.has_value() != placed)
      Invalid("coordinate evidence and the source placement do not agree");
    if (source.projectFromSourceMeters && !IsRigidIfcFederationPlacement(*source.projectFromSourceMeters))
      Invalid("source placement must be a finite proper rigid matrix");
  }
  if (workspace.selection) {
    const auto& selection = *workspace.selection;
    if (!sourceKeys.contains(selection.sourceKey))
      Invalid("the selection references an unknown source key");
    ValidateFingerprint(selection.fingerprint);
    if ((!selection.ifcGuid.empty() && !SafeText(selection.ifcGuid, kMaxReferenceBytes)) ||
        (!selection.ifcSourceId.empty() && !SafeText(selection.ifcSourceId, kMaxReferenceBytes)) ||
        (selection.ifcGuid.empty() && selection.ifcSourceId.empty()))
      Invalid("the selection requires a source-qualified IFC occurrence");
  }
}

IfcFederationWorkspace LoadIfcFederationWorkspace(const fs::path& path) {
  const auto file = WorkspaceFile(path);
  try {
    const auto root = ReadDocument(file);
    Fields(root, 5);
    const auto& version = root.at("version");
    if (root.at("format").get_ref<const std::string&>() != kFormat ||
        !version.is_number_unsigned() || version.get<uint64_t>() != kVersion)
      Invalid("unsupported format or version");
    const auto& sources = root.at("sources");
    if (!sources.is_array() || sources.size() > kMaxIfcFederationSources)
      Invalid("invalid source list or too many IFC sources");
    IfcFederationWorkspace workspace{.key = root.at("key").get<std::string>()};
    workspace.sources.reserve(sources.size());
    for (const auto& source : sources)
      workspace.sources.push_back(ReadSource(source, file.parent_path()));
    const auto& selection = root.at("selection");
    if (!selection.is_null()) workspace.selection = ReadSelection(selection);
    ValidateIfcFederationWorkspace(workspace);
    return workspace;
  } catch (const Json::exception&) {
    Invalid("invalid workspace JSON");
  }
}

void SaveIfcFederationWorkspace(const fs::path& path, const IfcFederationWorkspace& workspace) {
  const auto file = WorkspaceFile(path);
  ValidateIfcFederationWorkspace(workspace);
  GuardSaveDestination(file, workspace);
  auto sources = Json::array();
  for (const auto& source : workspace.sources)
    sources.push_back(WriteSource(source, file.parent_path()));
  const Json root{{"format", kFormat}, {"version", kVersion}, {"key", workspace.key},
                  {"sources", std::move(sources)},
                  {"selection", workspace.selection ? WriteSelection(*workspace.selection) : Json(nullptr)}};
  const auto bytes = root.dump(2) + '\n';
  if (bytes.size() > kMaxWorkspaceBytes) Invalid("the workspace file exceeds the 2 MiB limit");
  writeFileAtomically(file, bytes);
}

IfcFederationSourceInspection InspectIfcFederationSource(
    const IfcFederationSource& source, const fs::path& proposedPath, std::stop_token stop) {
  checkModelImportCancellation(stop);
  IfcFederationSourceInspection result{.path = source.path};
  if (!proposedPath.empty()) {
    ValidatePath(proposedPath);
    result.path = ResolvePath(proposedPath, fs::current_path());
  }
  if (!result.path.is_absolute()) {
    result.status = IfcFederationSourceStatus::Missing;
    result.message = "This IFC path is unavailable on this computer.";
    return result;
  }
  std::error_code error;
  const auto status = fs::status(result.path, error);
  if (!fs::is_regular_file(status)) {
    const bool missing = status.type() == fs::file_type::not_found ||
        error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory;
    result.status = missing ? IfcFederationSourceStatus::Missing : IfcFederationSourceStatus::Unreadable;
    result.message = missing ? "IFC source file is missing." : "IFC source is not a readable regular file.";
    return result;
  }
  try {
    result.fingerprint = FingerprintFileContent(result.path, stop);
  } catch (const std::invalid_argument& failure) {
    result.message = failure.what();
    return result;
  }
  if (result.fingerprint == source.fingerprint) {
    result.status = IfcFederationSourceStatus::Identical;
  } else {
    result.status = IfcFederationSourceStatus::Changed;
    result.message = "IFC contents differ from the saved source revision.";
  }
  return result;
}

} // namespace container::util
