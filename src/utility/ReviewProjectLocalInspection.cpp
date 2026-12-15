#include "ReviewProjectLocalInspection.h"

#include <fstream>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#include <Windows.h>
#endif

namespace container::util::detail {
namespace fs = std::filesystem;

bool IsLocalReviewPath(const fs::path &path) {
  if (!path.is_absolute()) return false;
#ifdef _WIN32
  const auto drive = path.root_name().native();
  if (drive.size() != 2 || drive.back() != L':' || path.relative_path().native().find(L':') != std::wstring::npos)
    return false; // UNC paths, device namespaces and alternate data streams.
  const auto type = GetDriveTypeW(path.root_path().c_str());
  if (type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR || type == DRIVE_REMOTE) return false;
#else
  const auto &text = path.native();
  if (text.starts_with("//") || text.find("\\\\") != std::string::npos || text.find(":/") != std::string::npos)
    return false;
#endif

  // Match the loader's lexical normalization before checking each parent.
  // Canonicalizing instead would already follow links and junctions.
  auto current = path.root_path();
  for (const auto &part : path.lexically_normal().relative_path()) {
    current /= part;
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(current.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
      const auto error = GetLastError();
      return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_DIRECTORY;
    }
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return false;
#else
    std::error_code error;
    const auto status = fs::symlink_status(current, error);
    if (error) return error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory;
    if (fs::is_symlink(status)) return false;
#endif
  }
  return true;
}

namespace {

using Check = ReviewProjectLocalCheck;
using Status = ReviewProjectLocalStatus;
constexpr auto kNonLocal = "Cannot verify a direct local path. Check for network paths, links or inaccessible folders.";

Check InspectSource(std::string pointer, ReviewProjectSource source) {
  if (!IsLocalReviewPath(source.path)) return {std::move(pointer), Status::Unreadable, source.path, kNonLocal};

  // Never hand the canonical inspector a blocked dependency. Keep the safe
  // prefix so an earlier failure (including a changed primary file) wins.
  fs::path blocked;
  for (size_t i = 0; i < source.dependencies.size(); ++i) {
    const auto &dependency = source.dependencies[i].path;
    const auto path = dependency.has_root_path() ? dependency :
        (source.path.parent_path() / dependency).lexically_normal();
    if (!IsLocalReviewPath(path)) {
      blocked = path;
      source.dependencies.resize(i);
      break;
    }
  }
  auto result = InspectReviewProjectSource(source);
  Status status = Status::Unreadable;
  switch (result.status) {
    case ReviewProjectSourceStatus::Identical:
      if (!blocked.empty()) return {std::move(pointer), Status::Unreadable, blocked, kNonLocal};
      return {std::move(pointer), Status::Identical, result.path, "File and recorded dependencies match."};
    case ReviewProjectSourceStatus::Missing: status = Status::Missing; break;
    case ReviewProjectSourceStatus::Changed: status = Status::Changed; break;
    case ReviewProjectSourceStatus::Unreadable: break;
  }
  return {std::move(pointer), status, result.problemPath, std::move(result.message)};
}

Check InspectAnnotation(std::string pointer, const fs::path &path) {
  if (!IsLocalReviewPath(path)) return {std::move(pointer), Status::Unreadable, path, kNonLocal};
  std::error_code error;
  const auto status = fs::status(path, error);
  if (status.type() == fs::file_type::not_found || error == std::errc::no_such_file_or_directory ||
      error == std::errc::not_a_directory)
    return {std::move(pointer), Status::Missing, path, "Annotation file is missing."};
  if (!fs::is_regular_file(status) || !std::ifstream(path, std::ios::binary))
    return {std::move(pointer), Status::Unreadable, path, "Annotation is not a readable regular file."};
  return {std::move(pointer), Status::Available, path, "Annotation is readable. No fingerprint is recorded."};
}

struct Target {
  const fs::path &path;
  ContentFingerprint revision;
  Status status;
};

using Targets = std::unordered_map<std::string_view, Target>;
using Instances = std::unordered_map<uint64_t, std::string_view>;

Check InspectRevision(std::string pointer, const Targets &targets, std::string_view key,
                      const ContentFingerprint &revision, const char *matched) {
  const auto found = targets.find(key);
  if (found == targets.end())
    return {std::move(pointer), Status::Unresolved, {}, "The recorded source is unavailable."};
  const auto &target = found->second;
  if (target.status == Status::Changed || target.revision != revision)
    return {std::move(pointer), Status::Changed, target.path, "The reference uses a different source revision."};
  if (target.status != Status::Identical)
    return {std::move(pointer), Status::Unresolved, target.path, "The source could not be verified."};
  return {std::move(pointer), Status::Identical, target.path, matched};
}

Check InspectAttachment(std::string pointer, const ReviewSceneAttachment &attachment, const Targets &sources,
                        const Targets &assets, const Instances &instances) {
  if (attachment.instance) {
    const auto instance = instances.find(*attachment.instance);
    if (instance == instances.end())
      return {std::move(pointer), Status::Unresolved, {}, "The recorded model instance is unavailable."};
    if (instance->second != attachment.sourceKey)
      return {std::move(pointer), Status::Changed, {}, "The model instance now references another asset."};
  }
  return InspectRevision(std::move(pointer), attachment.instance ? assets : sources, attachment.sourceKey,
                         attachment.revision, "Source revision matches. Occurrence was not checked.");
}

} // namespace

std::vector<ReviewProjectLocalCheck> InspectLocalReviewFiles(const ReviewProject &project) {
  std::vector<Check> checks;
  // Source keys and authored asset IDs have independent scopes. Verify each
  // revision once, even when many instances or overlays refer to it.
  Targets sources, assets;
  for (size_t i = 0; i < project.sources.size(); ++i) {
    const auto &source = project.sources[i];
    checks.push_back(InspectSource("/sources/" + std::to_string(i), source));
    sources.emplace(source.key, Target{source.path, ReviewProjectSourceRevision(source), checks.back().status});
  }
  const auto &scene = project.sceneObjects;
  for (size_t i = 0; i < scene.assets.size(); ++i) {
    const auto &asset = scene.assets[i];
    checks.push_back(InspectSource("/sceneObjects/assets/" + std::to_string(i),
        {.key = asset.id, .path = asset.path, .fingerprint = asset.fingerprint, .dependencies = asset.dependencies}));
    assets.emplace(asset.id, Target{asset.path, ReviewSceneAssetRevision(asset), checks.back().status});
  }
  Instances instances;
  for (const auto &node : scene.nodes)
    if (node.kind == ReviewSceneNodeKind::Model && node.asset) instances.emplace(node.id, *node.asset);
  for (size_t i = 0; i < scene.nodes.size(); ++i) {
    if (const auto &attachment = scene.nodes[i].attachment)
      checks.push_back(InspectAttachment("/sceneObjects/nodes/" + std::to_string(i) + "/attachment",
                                         *attachment, sources, assets, instances));
  }
  for (size_t i = 0; i < project.annotationPaths.size(); ++i)
    checks.push_back(InspectAnnotation("/annotationPaths/" + std::to_string(i), project.annotationPaths[i]));
  for (size_t i = 0; i < project.inspectionEvidence.size(); ++i) {
    const auto &row = project.inspectionEvidence[i];
    checks.push_back(InspectRevision("/inspectionEvidence/" + std::to_string(i), assets, row.sessionAsset,
                                     row.revision, "Session revision matches. Playback was not checked."));
  }
  if (project.takeoff) {
    for (size_t i = 0; i < project.takeoff->revisions.size(); ++i) {
      const auto &input = project.takeoff->revisions[i];
      checks.push_back(InspectRevision("/takeoff/revisions/" + std::to_string(i), sources, input.sourceKey,
                                       input.fingerprint, "Source revision matches. Quantities were not recomputed."));
    }
  }
  // Only the most recent attempt represents the input to a rerun. Older
  // evidence and review comments intentionally refer to previous revisions.
  for (size_t i = 0; i < project.coordinationChecks.size(); ++i) {
    const auto &run = project.coordinationChecks[i].latest;
    if (!run) continue;
    for (size_t j = 0; j < run->sources.size(); ++j) {
      const auto &input = run->sources[j];
      checks.push_back(InspectRevision("/coordinationChecks/" + std::to_string(i) + "/latest/sources/" +
                                         std::to_string(j), sources, input.sourceKey, input.fingerprint,
                                       "Source revision matches. Placement and geometry were not rechecked."));
    }
  }
  return checks;
}

} // namespace container::util::detail
