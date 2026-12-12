#pragma once

#include <cstdlib>
#include <string_view>

namespace container::util {

// Only set during command line processing, before any worker starts. Trust
// comes from the operator, never from a document, its path or its attachments.
inline bool trustedMetadataLaunch = false;

inline bool trustedMetadata() {
  const char* setting = std::getenv("CONTAINER_TRUSTED_METADATA");
  return trustedMetadataLaunch || (setting && std::string_view(setting) == "1");
}

inline constexpr auto metadataHint = " (use --trusted-metadata only for trusted input)";

} // namespace container::util
