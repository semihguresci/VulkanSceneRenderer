#include "Container/utility/ReviewProject.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr std::string_view kFormat = "VulkanSceneRendererReviewProject";
constexpr uint32_t kVersion = 1;
constexpr size_t kMaxProjectBytes = 32 * 1024 * 1024;
constexpr size_t kMaxPathBytes = 32768;
constexpr size_t kMaxSources = 1024;
constexpr size_t kMaxDependencies = 65536;
constexpr size_t kMaxAnnotations = 4096;

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Review project: " + std::string(reason));
}

bool SafeText(std::string_view text, size_t limit) {
  return !text.empty() && text.size() <= limit &&
         std::ranges::none_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

std::string GenericPath(const fs::path &path) {
  const auto encoded = path.generic_u8string();
  return {encoded.begin(), encoded.end()};
}

// A fully rooted path from another OS can be kept for manual relinking. It
// must never be joined to the local project directory as a relative path.
bool IsAbsoluteSpelling(std::string_view text) {
  if (text.starts_with('/')) return true;
  if (text.size() < 3 || text[1] != ':' || text[2] != '/') return false;
  const char drive = text[0];
  return (drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z');
}

void ValidatePath(const fs::path &path) {
  const auto text = GenericPath(path);
  if (!SafeText(text, kMaxPathBytes) || path.filename().empty() || path.filename() == "." ||
      path.filename() == ".." || (path.has_root_name() && !IsAbsoluteSpelling(text)))
    Invalid("expected a file path with a complete root or a relative path");
}

fs::path ResolvePath(const fs::path &path, const fs::path &directory) {
  const auto text = GenericPath(path);
  if (!path.is_absolute() && IsAbsoluteSpelling(text)) return path;
  return (directory / path).lexically_normal();
}

std::string StorePath(const fs::path &path, const fs::path &directory) {
  const auto absolute = ResolvePath(path, directory);
  const auto relative = absolute.lexically_relative(directory);
  return GenericPath(!absolute.is_absolute() || relative.empty() ? absolute : relative);
}

fs::path ReadPath(const Json &value) {
  const auto &text = value.get_ref<const std::string &>();
  if (!SafeText(text, kMaxPathBytes)) Invalid("file path is empty, too long, or contains control characters");
  auto path = pathFromUtf8(text);
  ValidatePath(path);
  return path.lexically_normal();
}

fs::path ProjectFile(const fs::path &path) {
  ValidatePath(path);
  return fs::absolute(path).lexically_normal();
}

void ValidateFingerprint(const ContentFingerprint &fingerprint) {
  if (fingerprint.digest.size() != 64 || !std::ranges::all_of(fingerprint.digest, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
      })) Invalid("expected a lowercase SHA-256 fingerprint");
}

void Fields(const Json &object, size_t count, std::string_view name) {
  if (!object.is_object() || object.size() != count) Invalid("invalid " + std::string(name) + " fields");
}

template <typename Integer>
Integer ReadUnsigned(const Json &value) {
  if (!value.is_number_unsigned() || value.get<uint64_t>() > std::numeric_limits<Integer>::max())
    Invalid("invalid unsigned index, size, or version");
  return value.get<Integer>();
}

std::optional<uint32_t> ReadIndex(const Json &value) {
  if (value.is_null()) return std::nullopt;
  return ReadUnsigned<uint32_t>(value);
}

double ReadNumber(const Json &value) {
  if (!value.is_number()) Invalid("expected a numeric field");
  const double number = value.get<double>();
  if (!std::isfinite(number)) Invalid("expected a finite number");
  return number;
}

template <typename T>
Json WriteOptional(std::optional<T> number) {
  return number ? Json(*number) : Json(nullptr);
}

ContentFingerprint ReadFingerprint(const Json &value) {
  Fields(value, 2, "fingerprint");
  return {value.at("sha256").get<std::string>(), ReadUnsigned<uint64_t>(value.at("byteSize"))};
}

Json WriteFingerprint(const ContentFingerprint &fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

std::string_view KindName(ReviewProjectSourceKind kind) {
  switch (kind) {
    case ReviewProjectSourceKind::PrimaryGltf: return "primaryGltf";
    case ReviewProjectSourceKind::BimModel: return "bimModel";
  }
  Invalid("unsupported source type");
}

ReviewProjectSourceKind ReadKind(const Json &value) {
  const auto &kind = value.get_ref<const std::string &>();
  if (kind == KindName(ReviewProjectSourceKind::PrimaryGltf)) return ReviewProjectSourceKind::PrimaryGltf;
  if (kind == KindName(ReviewProjectSourceKind::BimModel)) return ReviewProjectSourceKind::BimModel;
  Invalid("unsupported source type");
}

ReviewProjectSource ReadSource(const Json &value, const fs::path &directory, size_t &remainingDeps) {
  Fields(value, 10, "source");
  ReviewProjectSource source;
  source.key = value.at("key").get<std::string>();
  source.kind = ReadKind(value.at("kind"));
  source.path = ResolvePath(ReadPath(value.at("path")), directory);
  source.fingerprint = ReadFingerprint(value.at("fingerprint"));
  source.importScale = ReadNumber(value.at("importScale"));
  const auto &unit = value.at("metresPerSourceUnit");
  if (!unit.is_null()) source.metresPerSourceUnit = ReadNumber(unit);
  const auto &placement = value.at("placementTranslation");
  if (!placement.is_array() || placement.size() != source.placementTranslation.size())
    Invalid("placement translation requires three numeric coordinates");
  for (size_t i = 0; i < placement.size(); ++i) source.placementTranslation[i] = ReadNumber(placement[i]);
  source.gltfScene = ReadIndex(value.at("gltfScene"));
  const auto &matrix = value.at("placementMatrix");
  if (!matrix.is_null()) {
    auto &entries = source.placementMatrix.emplace();
    if (!matrix.is_array() || matrix.size() != entries.size()) Invalid("placement matrix requires 16 numbers");
    for (size_t i = 0; i < entries.size(); ++i) entries[i] = ReadNumber(matrix[i]);
  }

  const auto &dependencies = value.at("dependencies");
  if (!dependencies.is_array() || dependencies.size() > remainingDeps) Invalid("too many dependencies");
  remainingDeps -= dependencies.size();
  for (const auto &dependency : dependencies) {
    Fields(dependency, 2, "dependency");
    source.dependencies.push_back({ReadPath(dependency.at("path")), ReadFingerprint(dependency.at("fingerprint"))});
  }
  return source;
}

Json WriteSource(const ReviewProjectSource &source, const fs::path &directory) {
  Json dependencies = Json::array();
  for (const auto &dependency : source.dependencies) {
    dependencies.push_back({{"path", GenericPath(dependency.path.lexically_normal())},
                            {"fingerprint", WriteFingerprint(dependency.fingerprint)}});
  }
  return {{"key", source.key}, {"kind", KindName(source.kind)}, {"path", StorePath(source.path, directory)},
          {"fingerprint", WriteFingerprint(source.fingerprint)}, {"importScale", source.importScale},
          {"metresPerSourceUnit", WriteOptional(source.metresPerSourceUnit)},
          {"placementTranslation", source.placementTranslation}, {"gltfScene", WriteOptional(source.gltfScene)},
          {"placementMatrix", WriteOptional(source.placementMatrix)}, {"dependencies", std::move(dependencies)}};
}

ReviewProjectSelection ReadSelection(const Json &value) {
  Fields(value, 8, "selection");
  return {.sourceKey = value.at("sourceKey").get<std::string>(),
          .fingerprint = ReadFingerprint(value.at("fingerprint")),
          .ifcGuid = value.at("ifcGuid").get<std::string>(), .ifcSourceId = value.at("ifcSourceId").get<std::string>(),
          .gltfSourceNode = ReadIndex(value.at("gltfSourceNode")), .gltfPrimitive = ReadIndex(value.at("gltfPrimitive")),
          .gltfInstance = ReadIndex(value.at("gltfInstance")), .gltfScene = ReadIndex(value.at("gltfScene"))};
}

Json WriteSelection(const ReviewProjectSelection &selection) {
  return {{"sourceKey", selection.sourceKey}, {"fingerprint", WriteFingerprint(selection.fingerprint)},
          {"ifcGuid", selection.ifcGuid}, {"ifcSourceId", selection.ifcSourceId},
          {"gltfSourceNode", WriteOptional(selection.gltfSourceNode)}, {"gltfPrimitive", WriteOptional(selection.gltfPrimitive)},
          {"gltfInstance", WriteOptional(selection.gltfInstance)}, {"gltfScene", WriteOptional(selection.gltfScene)}};
}

void ValidateProject(const ReviewProject &project) {
  if (project.sources.size() > kMaxSources || project.annotationPaths.size() > kMaxAnnotations)
    Invalid("too many sources or annotation references");
  size_t remainingDeps = kMaxDependencies;
  std::unordered_map<std::string_view, ReviewProjectSourceKind> sourceKinds;
  for (const auto &source : project.sources) {
    (void)KindName(source.kind);
    if (!SafeText(source.key, 128) || !sourceKinds.emplace(source.key, source.kind).second)
      Invalid("source keys must be unique and nonempty");
    ValidatePath(source.path);
    ValidateFingerprint(source.fingerprint);
    if (!std::isfinite(source.importScale) || source.importScale <= 0.0) Invalid("import scale must be positive and finite");
    if (source.metresPerSourceUnit && (!std::isfinite(*source.metresPerSourceUnit) || *source.metresPerSourceUnit <= 0.0))
      Invalid("source unit scale must be positive and finite");
    if (!std::ranges::all_of(source.placementTranslation, [](double value) { return std::isfinite(value); }))
      Invalid("placement translation must be finite");
    if (source.kind != ReviewProjectSourceKind::PrimaryGltf && (source.gltfScene || source.placementMatrix))
      Invalid("a glTF scene or root placement matrix requires a glTF source");
    if (source.placementMatrix) {
      const auto &matrix = *source.placementMatrix;
      if (!std::ranges::all_of(matrix, [](double value) { return std::isfinite(value); }) ||
          matrix[3] != 0.0 || matrix[7] != 0.0 || matrix[11] != 0.0 || matrix[15] != 1.0)
        Invalid("placement matrix must be finite and affine");
    }
    if (source.dependencies.size() > remainingDeps) Invalid("too many dependencies");
    remainingDeps -= source.dependencies.size();
    std::unordered_set<std::string> dependencies;
    for (const auto &dependency : source.dependencies) {
      ValidatePath(dependency.path);
      ValidateFingerprint(dependency.fingerprint);
      if (!dependencies.insert(GenericPath(dependency.path.lexically_normal())).second) Invalid("duplicate source dependency");
    }
  }
  for (const auto &annotation : project.annotationPaths) ValidatePath(annotation);
  if (!project.selection) return;
  const auto &selection = *project.selection;
  const auto source = sourceKinds.find(selection.sourceKey);
  if (source == sourceKinds.end()) Invalid("selection references an unknown source key");
  ValidateFingerprint(selection.fingerprint);
  if (source->second == ReviewProjectSourceKind::PrimaryGltf) {
    if (!selection.gltfSourceNode || !selection.ifcGuid.empty() || !selection.ifcSourceId.empty())
      Invalid("glTF selection requires an authored source node");
  } else if ((selection.ifcGuid.empty() && selection.ifcSourceId.empty()) ||
             (!selection.ifcGuid.empty() && !SafeText(selection.ifcGuid, 256)) ||
             (!selection.ifcSourceId.empty() && !SafeText(selection.ifcSourceId, 1024)) ||
             selection.gltfSourceNode || selection.gltfPrimitive || selection.gltfInstance || selection.gltfScene) {
    Invalid("BIM selection requires an IFC GUID or a source ID");
  }
}

bool FileAlias(const fs::path &first, const fs::path &second) {
  std::error_code error;
  return first == second || (second.is_absolute() && fs::equivalent(first, second, error));
}

fs::path DependencyDirectory(const fs::path &source) {
  const auto parent = fs::absolute(source).parent_path();
  std::error_code error;
  const auto canonical = fs::weakly_canonical(parent, error);
  return error ? parent : canonical;
}

void ValidateSaveTarget(const fs::path &target, const ReviewProject &project) {
  for (const auto &source : project.sources) {
    const auto path = ResolvePath(source.path, target.parent_path());
    if (FileAlias(target, path)) Invalid("the project destination is a model source file");
    for (const auto &dependency : source.dependencies) {
      if (FileAlias(target, ResolvePath(dependency.path, DependencyDirectory(path))))
        Invalid("the project destination is a model dependency file");
    }
  }
  for (const auto &annotation : project.annotationPaths) {
    if (FileAlias(target, ResolvePath(annotation, target.parent_path())))
      Invalid("the project destination is a review annotation file");
  }
}

Json ReadDocument(const fs::path &path) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) Invalid("the file could not be opened");
  const auto size = file.tellg();
  if (size < 0 || size > static_cast<std::streamoff>(kMaxProjectBytes)) Invalid("the file exceeds the 32 MiB size limit");
  std::string bytes(static_cast<size_t>(size), '\0');
  file.seekg(0);
  if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) || file.peek() != std::char_traits<char>::eof())
    Invalid("the file could not be read completely");
  std::array<std::unordered_set<std::string>, 12> keys;
  return Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json &value) {
    if (depth < 0 || static_cast<size_t>(depth + 1) >= keys.size()) Invalid("unexpected project nesting");
    if (event == Json::parse_event_t::object_start) keys[depth + 1].clear();
    if (event == Json::parse_event_t::key) {
      const auto &key = value.get_ref<const std::string &>();
      if (key.size() > 64 || keys[depth].size() >= 16 || !keys[depth].insert(key).second)
        Invalid("duplicate or unexpected project field");
    }
    return true;
  });
}

std::optional<ContentFingerprint> ProbeFile(const fs::path &path, ReviewProjectSourceInspection &inspection,
                                            std::stop_token stop) {
  checkModelImportCancellation(stop);
  if (!path.is_absolute()) {
    inspection.status = ReviewProjectSourceStatus::Missing;
    inspection.problemPath = path;
    inspection.message = "This file path is unavailable on this computer";
    return std::nullopt;
  }
  std::error_code error;
  const auto status = fs::status(path, error);
  if (!fs::is_regular_file(status)) {
    inspection.problemPath = path;
    if (status.type() == fs::file_type::not_found || error == std::errc::no_such_file_or_directory ||
        error == std::errc::not_a_directory) {
      inspection.status = ReviewProjectSourceStatus::Missing;
      inspection.message = "File is missing";
    } else {
      inspection.status = ReviewProjectSourceStatus::Unreadable;
      inspection.message = "File is not a readable regular file";
    }
    return std::nullopt;
  }
  try {
    return FingerprintFileContent(path, stop);
  } catch (const std::invalid_argument &error) {
    inspection.status = ReviewProjectSourceStatus::Unreadable;
    inspection.problemPath = path;
    inspection.message = error.what();
    return std::nullopt;
  }
}

}  // namespace

ContentFingerprint ReviewProjectSourceRevision(const ReviewProjectSource &source) {
  if (source.dependencies.empty()) return source.fingerprint;
  std::vector<std::pair<std::string, const ContentFingerprint *>> dependencies;
  dependencies.reserve(source.dependencies.size());
  for (const auto &dependency : source.dependencies)
    dependencies.emplace_back(GenericPath(dependency.path.lexically_normal()), &dependency.fingerprint);
  std::ranges::sort(dependencies, {}, &decltype(dependencies)::value_type::first);
  std::string revision = "VulkanSceneRenderer review source revision 1\n";
  const auto appendFingerprint = [&](const ContentFingerprint &fingerprint) {
    revision += fingerprint.digest;
    revision += '\n';
    revision += std::to_string(fingerprint.byteSize);
    revision += '\n';
  };
  appendFingerprint(source.fingerprint);
  for (const auto &[path, fingerprint] : dependencies) {
    revision += std::to_string(path.size());
    revision += ':';
    revision += path;
    revision += '\n';
    appendFingerprint(*fingerprint);
  }
  return FingerprintContent({reinterpret_cast<const unsigned char *>(revision.data()), revision.size()});
}

ReviewProjectSourceInspection InspectReviewProjectSource(const ReviewProjectSource &source,
                                                         const fs::path &proposedPath, std::stop_token stop) {
  ReviewProjectSourceInspection inspection;
  inspection.path = source.path;
  if (!proposedPath.empty()) {
    ValidatePath(proposedPath);
    inspection.path = ResolvePath(proposedPath, fs::current_path());
  }
  inspection.fingerprint = ProbeFile(inspection.path, inspection, stop);
  if (!inspection.fingerprint) return inspection;
  if (*inspection.fingerprint != source.fingerprint) {
    inspection.status = ReviewProjectSourceStatus::Changed;
    inspection.problemPath = inspection.path;
    inspection.message = "Source contents differ from the saved revision";
    return inspection;
  }
  const auto directory = source.dependencies.empty() ? fs::path{} : DependencyDirectory(inspection.path);
  for (const auto &dependency : source.dependencies) {
    const auto dependencyPath = ResolvePath(dependency.path, directory);
    const auto actual = ProbeFile(dependencyPath, inspection, stop);
    if (!actual) return inspection;
    if (*actual != dependency.fingerprint) {
      inspection.status = ReviewProjectSourceStatus::Changed;
      inspection.problemPath = dependencyPath;
      inspection.message = "A source dependency differs from the saved revision";
      return inspection;
    }
  }
  inspection.status = ReviewProjectSourceStatus::Identical;
  return inspection;
}

ReviewProject LoadReviewProject(const fs::path &path) {
  const auto file = ProjectFile(path);
  try {
    const auto root = ReadDocument(file);
    Fields(root, 7, "manifest");
    if (root.at("format").get_ref<const std::string &>() != kFormat ||
        ReadUnsigned<uint32_t>(root.at("version")) != kVersion)
      Invalid("unsupported project format or version");
    const auto &sources = root.at("sources");
    const auto &annotations = root.at("annotationPaths");
    if (!sources.is_array() || sources.size() > kMaxSources || !annotations.is_array() || annotations.size() > kMaxAnnotations)
      Invalid("too many source or annotation entries");
    ReviewProject project;
    project.viewpointXml = root.at("viewpointXml").get<std::string>();
    project.viewpointStateXml = root.at("viewpointStateXml").get<std::string>();
    const auto &selection = root.at("selection");
    if (!selection.is_null()) project.selection = ReadSelection(selection);
    size_t remainingDeps = kMaxDependencies;
    for (const auto &source : sources) project.sources.push_back(ReadSource(source, file.parent_path(), remainingDeps));
    for (const auto &annotation : annotations) project.annotationPaths.push_back(ResolvePath(ReadPath(annotation), file.parent_path()));
    ValidateProject(project);
    return project;
  } catch (const Json::exception &error) {
    Invalid(error.what());
  }
}

void SaveReviewProject(const fs::path &path, const ReviewProject &project) {
  const auto file = ProjectFile(path);
  ValidateProject(project);
  ValidateSaveTarget(file, project);
  try {
    Json sources = Json::array();
    Json annotations = Json::array();
    for (const auto &source : project.sources) sources.push_back(WriteSource(source, file.parent_path()));
    for (const auto &annotation : project.annotationPaths) annotations.push_back(StorePath(annotation, file.parent_path()));
    const Json root{{"format", kFormat}, {"version", kVersion}, {"sources", std::move(sources)},
                    {"viewpointXml", project.viewpointXml}, {"viewpointStateXml", project.viewpointStateXml},
                    {"selection", project.selection ? WriteSelection(*project.selection) : Json(nullptr)},
                    {"annotationPaths", std::move(annotations)}};
    const auto bytes = root.dump(2) + '\n';
    if (bytes.size() > kMaxProjectBytes) Invalid("the file exceeds the 32 MiB size limit");
    writeFileAtomically(file, bytes);
  } catch (const Json::exception &error) {
    Invalid(error.what());
  }
}

}  // namespace container::util
