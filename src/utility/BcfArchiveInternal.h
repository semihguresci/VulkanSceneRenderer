#pragma once

#include "Container/utility/BcfArchiveFiles.h"
#include "Container/utility/BcfViewpoint.h"

namespace container::ui::bcf::detail {

std::string StableUuid(std::string_view identity);
std::vector<BcfArchiveFile> TopicWithViewpoint(const BcfMarkup& markup,
                                               const ViewpointSnapshotState& snapshot);
std::optional<BcfVisualizationInfo> ReadViewpoint(std::string_view xml,
                                                 std::string_view sidecar);

// A null expected revision means exclusive creation. The public archive merge
// UI never replaces an input, even when a destination aliases one.
bool PublishArchiveEntries(std::span<const BcfArchiveFile> files,
                           const std::filesystem::path& path,
                           const util::ContentFingerprint* expected,
                           std::string* error);

}  // namespace container::ui::bcf::detail
