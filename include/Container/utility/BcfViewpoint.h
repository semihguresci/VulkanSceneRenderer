#pragma once

#include "Container/utility/GuiManager.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace container::ui::bcf {

struct BcfTopic {
  std::string guid{};
  std::string title{};
  std::string status{};
  std::string priority{};
  std::vector<std::string> labels{};
  std::vector<std::string> tags{};
  std::string type{};
  std::string creationDate{};
  std::string creationAuthor{};
};

struct BcfComment {
  std::string guid{};
  std::string date{};
  std::string author{};
  std::string text{};
  std::string viewpointGuid{};
};

struct BcfPin {
  std::string guid{};
  std::string label{};
  bool hasLocation{false};
  glm::vec3 location{0.0f};
  std::string ifcGuid{};
  std::string sourceId{};
};

struct BcfMarkupLine {
  std::string guid{};
  glm::vec3 start{0.0f};
  glm::vec3 end{0.0f};
  glm::vec3 color{1.0f};
  std::string label{};
};

struct BcfViewpointMarkup {
  std::string guid{};
  std::string viewpointFile{};
  std::string snapshotFile{};
  std::vector<BcfPin> pins{};
  std::vector<BcfMarkupLine> lines{};
};

struct BcfVisualizationInfo {
  ViewpointSnapshotState snapshot{};
  BcfViewpointMarkup markup{};
};

struct BcfMarkup {
  BcfTopic topic{};
  std::vector<BcfComment> comments{};
  std::vector<BcfViewpointMarkup> viewpoints{};
};

struct BcfTopicViewpoint {
  BcfViewpointMarkup markup{};
  std::optional<ViewpointSnapshotState> snapshot{};
  std::optional<std::string> snapshotImage{};
};

struct BcfArchiveTopicSource;

struct BcfTopicFolder {
  BcfMarkup markup{};
  std::vector<BcfTopicViewpoint> viewpoints{};
  std::shared_ptr<const BcfArchiveTopicSource> archiveSource{};
};

[[nodiscard]] std::string StablePinGuid(std::string_view ifcGuid,
                                        std::string_view sourceId,
                                        std::string_view topicGuid = {});

// The standards XML is available independently of the paired Container state.
[[nodiscard]] std::string ExportVisualizationInfo(
    const ViewpointSnapshotState& snapshot);

[[nodiscard]] std::string ExportVisualizationInfo(
    const ViewpointSnapshotState& snapshot, const BcfViewpointMarkup& markup);

// A single in-memory editor viewpoint for project documents. The native
// snapshot can represent sections and inverted clips outside the BCF subset.
[[nodiscard]] std::string ExportNativeViewpoint(
    const ViewpointSnapshotState& snapshot);

[[nodiscard]] std::optional<ViewpointSnapshotState> ImportVisualizationInfo(
    std::string_view xml);

[[nodiscard]] std::optional<BcfViewpointMarkup> ImportVisualizationInfoMarkup(
    std::string_view xml);

[[nodiscard]] std::optional<BcfViewpointMarkup> ImportVisualizationInfoMarkup(
    std::string_view xml, std::string_view topicGuid);

bool SaveVisualizationInfo(const ViewpointSnapshotState& snapshot,
                           const std::filesystem::path& path);
bool SaveVisualizationInfo(const ViewpointSnapshotState& snapshot,
                           const BcfViewpointMarkup& markup,
                           const std::filesystem::path& path);

[[nodiscard]] std::optional<ViewpointSnapshotState> LoadVisualizationInfo(
    const std::filesystem::path& path);
[[nodiscard]] std::optional<BcfVisualizationInfo>
LoadVisualizationInfoWithMarkup(const std::filesystem::path& path);

[[nodiscard]] std::string ExportMarkup(const BcfMarkup& markup);

[[nodiscard]] std::optional<BcfMarkup> ImportMarkup(std::string_view xml);

bool SaveMarkup(const BcfMarkup& markup, const std::filesystem::path& path);

[[nodiscard]] std::optional<BcfMarkup> LoadMarkup(
    const std::filesystem::path& path);

bool SaveTopicFolder(const BcfTopicFolder& topic,
                     const std::filesystem::path& folder);

[[nodiscard]] std::optional<BcfTopicFolder> LoadTopicFolder(
    const std::filesystem::path& folder);

bool SaveBcfArchive(const BcfTopicFolder& topic,
                    const std::filesystem::path& path);

[[nodiscard]] std::optional<BcfTopicFolder> LoadBcfArchive(
    const std::filesystem::path& path);

[[nodiscard]] std::optional<std::vector<BcfTopicFolder>> LoadBcfProjectArchive(
    const std::filesystem::path& path, std::string* error = nullptr);

bool SaveBcfProjectArchive(std::span<const BcfTopicFolder> topics,
                           const std::filesystem::path& path,
                           std::string* error = nullptr);
bool SaveBcfProjectArchive(std::span<const BcfTopicFolder* const> topics,
                           const std::filesystem::path& path,
                           std::string* error = nullptr);

}  // namespace container::ui::bcf
