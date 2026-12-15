#pragma once

#include "Container/utility/BcfViewpoint.h"

#include <array>

namespace container::ui::bcf {

// Append the selected pair's evidence to a BCF 3.0 archive. Both selections
// must have source-qualified AuthoringToolIds. Store the returned topic UUID
// only on success. A changed input, conflict or invalid link throws.
[[nodiscard]] std::string SaveCoordinationTopic(
    const std::filesystem::path& path, std::string_view checkId,
    std::string_view linkedTopicGuid, const ViewpointSnapshotState& snapshot,
    const BcfViewpointMarkup& markup, std::string_view comment);

// Standalone models index their components by local STEP IDs. Strip the
// qualification only after verifying both owners and the saved input bytes.
[[nodiscard]] std::optional<std::array<ViewpointBimComponent, 2>>
StandaloneCoordinationPair(const ViewpointSnapshotState& snapshot, std::string_view sourceKey,
                           std::span<const util::ContentFingerprint> fingerprints);

}  // namespace container::ui::bcf
