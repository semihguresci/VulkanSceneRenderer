#include "Container/utility/BcfCoordination.h"

#include "BcfArchiveInternal.h"
#include "Container/geometry/IfcFederationIdentity.h"
#include "Container/utility/BcfArchiveMerge.h"
#include "Container/utility/ContentFingerprint.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace container::ui::bcf {
namespace {

// Length framing keeps punctuation in source keys and opaque check IDs safe.
std::string field(std::string_view value) {
  return std::to_string(value.size()) + ":" + std::string(value);
}

std::string topicId(std::string_view checkId, const ViewpointSnapshotState& snapshot) {
  if (checkId.empty() || snapshot.additionalBimSelections.size() != 1) return {};
  const auto& second = snapshot.additionalBimSelections.front();
  const auto a = geometry::ifc::SplitIfcFederationSourceId(snapshot.selectedBimSourceId);
  const auto b = geometry::ifc::SplitIfcFederationSourceId(second.sourceId);
  if (!a || !b || snapshot.selectedBimGuid.empty() || second.guid.empty() ||
      (a->sourceKey == b->sourceKey && a->rawSourceId == b->rawSourceId)) return {};

  // STEP record numbers and mesh indices can change between revisions.
  auto firstKey = field(a->sourceKey) + field(snapshot.selectedBimGuid);
  auto secondKey = field(b->sourceKey) + field(second.guid);
  if (firstKey == secondKey) return {};
  if (secondKey < firstKey) std::swap(firstKey, secondKey);
  return detail::StableUuid("coordination:" + field(checkId) + firstKey + secondKey);
}

std::string lower(std::string value) {
  for (auto& ch : value)
    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
  return value;
}

// Verify the link against a prior viewpoint before appending. A returned
// archive may contain other reviewers' views, arbitrary attachments and
// folders whose names differ from the standard topic GUID.
std::optional<BcfMarkup> previousTopic(std::span<const BcfArchiveFile> files,
                                       std::string_view checkId, std::string_view id) {
  std::unordered_map<std::string, std::string_view> entries;
  for (const auto& file : files) entries.emplace(lower(file.path), file.bytes);
  for (const auto& [name, xml] : entries) {
    if (name != "markup.bcf" && !name.ends_with("/markup.bcf")) continue;
    auto old = ImportMarkup(xml);
    if (!old || lower(old->topic.guid) != id) continue;

    const auto prefix = name.substr(0, name.size() - std::string_view("markup.bcf").size());
    for (const auto& view : old->viewpoints) {
      auto path = prefix + lower(view.viewpointFile);
      std::ranges::replace(path, '\\', '/');
      const auto main = entries.find(path);
      if (main == entries.end()) continue;
      const auto extra = entries.find(path + ".container.xml");
      const auto info = detail::ReadViewpoint(main->second,
          extra == entries.end() ? std::string_view{} : extra->second);
      if (info && topicId(checkId, info->snapshot) == id) return old;
    }
    throw std::runtime_error("Existing BCF topic has no matching source-qualified pair. "
                             "Export to a new archive and compare with BCF archive merge.");
  }
  return std::nullopt;
}

}  // namespace

std::optional<std::array<ViewpointBimComponent, 2>> StandaloneCoordinationPair(
    const ViewpointSnapshotState& snapshot, std::string_view sourceKey,
    std::span<const util::ContentFingerprint> fingerprints) {
  if (fingerprints.empty() || !std::ranges::equal(snapshot.bimModelSourceFingerprints, fingerprints) ||
      snapshot.additionalBimSelections.size() != 1) return std::nullopt;
  const auto& second = snapshot.additionalBimSelections.front();
  const auto a = geometry::ifc::SplitIfcFederationSourceId(snapshot.selectedBimSourceId);
  const auto b = geometry::ifc::SplitIfcFederationSourceId(second.sourceId);
  if (!a || !b || a->sourceKey != sourceKey || b->sourceKey != sourceKey ||
      a->rawSourceId == b->rawSourceId || snapshot.selectedBimGuid.empty() ||
      second.guid.empty() || second.guid == snapshot.selectedBimGuid) return std::nullopt;
  return std::array{ViewpointBimComponent{snapshot.selectedBimGuid, std::string(a->rawSourceId)},
                    ViewpointBimComponent{second.guid, std::string(b->rawSourceId)}};
}

std::string SaveCoordinationTopic(const std::filesystem::path& path, std::string_view checkId,
                                  std::string_view linkedTopicGuid, const ViewpointSnapshotState& snapshot,
                                  const BcfViewpointMarkup& markup, std::string_view comment) {
  const auto id = topicId(checkId, snapshot);
  if (id.empty())
    throw std::runtime_error("Select two distinct, source-qualified IFC occurrences from a named check.");
  if (!linkedTopicGuid.empty() && id != linkedTopicGuid)
    throw std::runtime_error("The linked BCF topic belongs to another check or product pair.");
  if (path.empty() || !path.has_filename())
    throw std::runtime_error("Choose a filename for the BCF coordination archive.");

  std::string error;
  std::optional<util::ContentFingerprint> expected;
  std::optional<std::vector<BcfArchiveFile>> original;
  std::optional<BcfMarkup> old;
  const auto status = std::filesystem::symlink_status(path);
  if (std::filesystem::exists(status)) {
    if (!std::filesystem::is_regular_file(status))
      throw std::runtime_error("Choose a regular file for the BCF coordination archive.");
    expected = util::FingerprintFileContent(path);
    original = LoadBcfArchiveEntries(path, &error);
    if (!original) throw std::runtime_error(error);
    old = previousTopic(*original, checkId, id);
  }

  const auto now = std::format("{:%FT%TZ}",
      std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
  BcfMarkup evidence;
  // Keep the title, status and other authored metadata on later exports.
  evidence.topic = old ? old->topic : BcfTopic{
      .guid = id, .title = snapshot.label, .status = "Open", .labels = {"Coordination"},
      .type = "Issue", .creationDate = now, .creationAuthor = "Container"};
  evidence.topic.guid = id;
  auto& view = evidence.viewpoints.emplace_back(markup);
  view.guid.clear();
  view.viewpointFile.clear();
  view.snapshotFile.clear();
  auto camera = snapshot;
  camera.selectedMeshNode = std::numeric_limits<uint32_t>::max();
  camera.selectedBimObjectIndex = std::numeric_limits<uint32_t>::max();
  // Evidence is append-only. Clip planes and visibility are represented in
  // standard XML, while the paired sidecar holds the editor state and pins.
  BcfMarkup geometry;
  geometry.viewpoints.push_back(view);
  view.guid = detail::StableUuid("view:" + id + field(ExportVisualizationInfo(camera, view)) +
                                 field(ExportNativeViewpoint(camera)) + ExportMarkup(geometry));
  view.viewpointFile = view.guid + ".bcfv";
  bool addedComment = false;
  if (!comment.empty()) {
    const auto commentId = detail::StableUuid("comment:" + view.guid + field(comment));
    auto date = now;
    addedComment = true;
    if (old) {
      const auto prior = std::ranges::find_if(old->comments,
          [&](const auto& row) { return lower(row.guid) == commentId; });
      if (prior != old->comments.end()) {
        date = prior->date;
        addedComment = false;
      }
    }
    evidence.comments.push_back({.guid = commentId, .date = date, .author = "Container",
        .text = std::string(comment), .viewpointGuid = view.guid});
  }
  auto entries = detail::TopicWithViewpoint(evidence, camera);
  if (original) {
    auto result = MergeBcfArchiveEntries(*original, entries);
    if (!result.unresolved.empty()) throw std::runtime_error(result.unresolved.front());
    if (!result.conflicts.empty())
      throw std::runtime_error("BCF edits conflict at " + result.conflicts.front().location +
          ". Export to a new archive and resolve the difference with BCF archive merge.");
    if (old && !addedComment && std::ranges::any_of(old->viewpoints,
        [&](const auto& existing) { return lower(existing.guid) == view.guid; })) {
      if (util::FingerprintFileContent(path) != *expected)
        throw std::runtime_error("BCF archive changed during update. Reload before retrying.");
      return id;
    }
    entries = std::move(result.files);
  }
  if (!detail::PublishArchiveEntries(entries, path, expected ? &*expected : nullptr, &error))
    throw std::runtime_error(error);
  return id;
}

}  // namespace container::ui::bcf
