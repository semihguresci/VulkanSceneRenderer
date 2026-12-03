#include "Container/utility/DatasetRecipeDocument.h"

#include "../../capture/CaptureRecipe.h"
#include "../../capture/CaptureWorker.h"
#include "Container/robotics/GltfSensorLabels.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>

namespace container::dataset {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using capture::detail::Recipe;
using capture::detail::serializeRecipeDocument;

constexpr std::string_view recipeSchema = "container.sensor-capture-recipe";
constexpr std::string_view sidecarDirectory = "capture-sidecars";

std::string portablePath(const fs::path& path) {
  const auto utf8 = path.generic_u8string();
  return {utf8.begin(), utf8.end()};
}

fs::path destination(const fs::path& path) {
  const auto filename = path.filename();
  if (filename.empty() || filename.extension() != ".json")
    throw std::invalid_argument("Recipe path: choose a .json file in an existing directory.");
  const auto parent = path.parent_path().empty() ? fs::current_path() : path.parent_path();
  return fs::canonical(parent) / filename;
}

bool isContainedReference(const fs::path& path) {
  if (path.empty() || path.has_root_path()) return false;
  for (const auto& part : path)
    if (part.empty() || part == ".." || part == ".") return false;
  return true;
}

std::vector<Json> synchronizedLabels(const RecipeDraft& draft) {
  std::map<Json, const Json*> classes;
  for (const auto& entry : draft.taxonomy.at("classes"))
    classes.try_emplace(entry.at("semanticId"), &entry);

  auto labels = draft.labels;
  for (size_t source = 0; source < labels.size(); ++source) {
    auto& labelDocument = labels[source];
    std::set<Json> included;
    auto updated = Json::array();
    const auto includeClass = [&](const Json& id) {
      const auto entry = classes.find(id);
      if (entry == classes.end()) return false;
      if (included.insert(id).second) updated.push_back(*entry->second);
      return true;
    };
    for (const auto& entry : labelDocument.at("classes"))
      includeClass(entry.at("semanticId"));
    for (const auto& instance : labelDocument.at("instances")) {
      if (!includeClass(instance.at("semanticId")))
        throw std::invalid_argument("sources[" + std::to_string(source) +
                                    "].labels: an instance uses an undefined class.");
    }
    labelDocument["classes"] = std::move(updated);
  }
  return labels;
}

Recipe validate(const RecipeDraft& draft) {
  auto plan = Recipe(draft.path.parent_path(), draft.recipe, draft.taxonomy, draft.labels);
  for (size_t source = 0; source < draft.labels.size(); ++source) {
    try {
      static_cast<void>(robotics::parseGltfSensorLabels(serializeRecipeDocument(draft.labels[source])));
    } catch (const std::exception& error) {
      throw std::invalid_argument("sources[" + std::to_string(source) + "].labels: " + error.what());
    }
  }
  return plan;
}

util::ContentFingerprint fingerprint(std::string_view bytes) {
  return util::FingerprintContent(std::span(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()));
}

std::string storedReference(std::string_view role, std::string_view bytes) {
  return std::string(sidecarDirectory) + '/' + std::string(role) + '-' + fingerprint(bytes).digest + ".json";
}

void publishSidecar(const fs::path& root, std::string_view relative, std::string_view bytes) {
  const auto path = root / util::pathFromUtf8(relative);
  const auto matches = [&] {
    return fs::is_regular_file(fs::symlink_status(path)) && util::FingerprintFileContent(path) == fingerprint(bytes);
  };
  if (fs::exists(fs::symlink_status(path))) {
    if (!matches()) throw std::runtime_error("Recipe sidecar conflicts with " + util::pathToUtf8(path));
    return;
  }
  try {
    util::writeFileAtomically(path, bytes, util::AtomicFilePublication::CreateNew);
  } catch (...) {
    // Another writer may have published the same immutable bytes first.
    if (!matches()) throw;
  }
}

bool checkRecipeDestination(const fs::path& path) {
  const auto status = fs::symlink_status(path);
  if (!fs::exists(status)) return false;
  std::error_code error;
  const auto size = fs::file_size(path, error);
  if (!fs::is_regular_file(status) || error || size > 16 * 1024 * 1024)
    throw std::runtime_error("Recipe path: cannot replace an unrelated file or link.");
  std::ifstream input(path, std::ios::binary);
  const auto existing = Json::parse(input, nullptr, false);
  if (!existing.is_object() || existing.value("schema", Json{}) != Json(recipeSchema) ||
      !existing.contains("version") || !existing["version"].is_number_integer() || existing["version"] != 1)
    throw std::runtime_error("Recipe path: cannot replace a file that is not a version 1 capture recipe.");
  return true;
}

class PreviewDirectory {
public:
  PreviewDirectory() {
    static std::atomic_uint64_t serial{};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto parent = fs::temp_directory_path();
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
      auto candidate = parent / ("container-recipe-preview-" + std::to_string(stamp) + '-' + std::to_string(++serial));
      if (fs::create_directory(candidate)) {
        path = std::move(candidate);
        return;
      }
    }
    throw std::runtime_error("Could not reserve a temporary recipe preview directory.");
  }

  PreviewDirectory(const PreviewDirectory&) = delete;
  PreviewDirectory& operator=(const PreviewDirectory&) = delete;
  ~PreviewDirectory() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }

  fs::path path;
};

} // namespace

RecipeDraft createRecipeDraft(const fs::path& asset, const Json& labelManifest, const Json& camera) {
  const auto file = fs::canonical(asset);
  const auto parent = file.parent_path();
  auto stem = util::pathToUtf8(file.stem());
  auto path = parent / util::pathFromUtf8(stem + "-capture.json");
  for (unsigned index = 2; fs::exists(fs::symlink_status(path)); ++index)
    path = parent / util::pathFromUtf8(stem + "-capture-" + std::to_string(index) + ".json");

  const auto& source = labelManifest.at("source");
  Json sourceEntry{{"id", "assembly"}, {"group", "assembly"}, {"asset", portablePath(file.filename())},
                   {"labels", "assembly-labels.json"}, {"sceneIndex", source.at("sceneIndex")},
                   {"metersPerSourceUnit", source.at("metersPerSourceUnit")}, {"sampleCount", 1}};
  Json recipe{{"schema", recipeSchema}, {"version", 1},
      {"units", {{"length", "meters"}, {"angle", "radians"}, {"worldFrame", "REP-103"}}},
      {"seed", "0"}, {"classMap", "classes.json"}, {"channels", {"RGB", "Z", "InstanceID", "ClassID"}},
      {"camera", camera}, {"sources", Json::array({std::move(sourceEntry)})}, {"splits", {{"assembly", "train"}}},
      {"appearance", {{"lighting", Json::array({{{"name", "default"}}})}, {"backgrounds", Json::array({nullptr})}}}};
  Json taxonomy{{"schema", "container.sensor-class-map"}, {"version", 1}, {"classes", labelManifest.at("classes")}};
  return {std::move(path), std::move(recipe), std::move(taxonomy), {labelManifest}};
}

RecipeDraft loadRecipeDraft(const fs::path& path) {
  const auto file = fs::canonical(path);
  capture::detail::RecipeDocuments documents;
  static_cast<void>(Recipe(file, &documents));
  return {file, std::move(documents.recipe), std::move(documents.taxonomy), std::move(documents.labels)};
}

RecipeDraft saveRecipeDraft(const RecipeDraft& draft, const fs::path& path) {
  RecipeDraft saved = draft;
  saved.path = destination(path);
  saved.labels = synchronizedLabels(draft);
  const auto root = saved.path.parent_path();
  auto classBytes = serializeRecipeDocument(saved.taxonomy);
  const auto classReference = storedReference("classes", classBytes);
  saved.recipe["classMap"] = classReference;
  std::vector<std::pair<std::string, std::string>> files;
  files.emplace_back(classReference, std::move(classBytes));
  auto& sources = saved.recipe.at("sources");
  if (!sources.is_array() || sources.size() != saved.labels.size())
    throw std::invalid_argument("sources: expected one label map per source.");
  for (size_t index = 0; index < sources.size(); ++index) {
    auto& source = sources[index];
    const auto originalReference = util::pathFromUtf8(source.at("asset").get_ref<const std::string&>());
    if (!isContainedReference(originalReference))
      throw std::invalid_argument("source.asset: expected a relative asset inside the recipe directory.");
    const auto asset = fs::canonical(draft.path.parent_path() / originalReference);
    const auto relative = fs::relative(asset, root);
    if (!isContainedReference(relative))
      throw std::invalid_argument("source.asset: save the recipe in a folder containing its assets and dependencies.");
    source["asset"] = portablePath(relative);
    auto bytes = serializeRecipeDocument(saved.labels[index]);
    auto reference = storedReference("labels", bytes);
    source["labels"] = reference;
    files.emplace_back(std::move(reference), std::move(bytes));
  }

  static_cast<void>(validate(saved));
  const bool replace = checkRecipeDestination(saved.path);
  const auto sidecars = root / sidecarDirectory;
  fs::create_directory(sidecars);
  if (!fs::is_directory(fs::symlink_status(sidecars)) || fs::canonical(sidecars) != sidecars)
    throw std::runtime_error("Recipe sidecar directory must be a regular directory inside the package.");

  for (const auto& [reference, bytes] : files) publishSidecar(root, reference, bytes);
  // Publish the entry point last; old recipes continue to reference their original sidecars.
  util::writeFileAtomically(saved.path, serializeRecipeDocument(saved.recipe), replace
      ? util::AtomicFilePublication::ReplaceExisting : util::AtomicFilePublication::CreateNew);
  return saved;
}

std::string validateRecipeDraft(const RecipeDraft& draft) {
  try {
    auto working = draft;
    working.labels = synchronizedLabels(draft);
    static_cast<void>(validate(working));
    return {};
  } catch (const std::exception& error) {
    return error.what();
  }
}

RecipePreview previewRecipeDraft(const RecipeDraft& draft, const fs::path& renderer, uint32_t ordinal,
                                 bool validation) {
  auto working = draft;
  working.labels = synchronizedLabels(draft);
  const auto plan = validate(working);
  const auto sampleId = plan.sampleId(ordinal);
  auto sample = plan.sample(sampleId);
  // The planner orders samples by source ID and the editable sidecars remain in document order.
  const auto& sources = working.recipe.at("sources");
  const auto& sourceId = sample.receipt.at("source").at("id");
  const auto source = std::ranges::find_if(sources, [&](const Json& entry) { return entry.at("id") == sourceId; });
  if (source == sources.end()) throw std::runtime_error("The preview sample lost its recipe source.");

  auto directory = std::make_shared<PreviewDirectory>();
  sample.labelsPath = directory->path / "labels.json";
  const auto labelIndex = static_cast<size_t>(source - sources.begin());
  util::writeFileAtomically(sample.labelsPath, serializeRecipeDocument(working.labels.at(labelIndex)),
                            util::AtomicFilePublication::CreateNew);
  const auto executable = fs::canonical(renderer);
  const auto identity = capture::detail::rendererIdentity(executable);
  static_cast<void>(capture::detail::stageSample(sample, executable, directory->path, identity,
      directory->path / "renderer.log", true, validation));
  return {directory->path / "dataset/frame-00000000.exr", sampleId, std::move(directory)};
}

} // namespace container::dataset
