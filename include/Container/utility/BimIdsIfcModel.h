#pragma once

#include "Container/utility/BimIdsValidation.h"

namespace container::util::ids {

// Read exact native IFC STEP bytes and authored object-definition metadata.
// This operation performs no tessellation and does not access renderer state.
[[nodiscard]] ModelSource LoadIfcModel(
    const std::filesystem::path& path,
    std::optional<ContentFingerprint> expected = {},
    std::stop_token stop = {});

} // namespace container::util::ids
