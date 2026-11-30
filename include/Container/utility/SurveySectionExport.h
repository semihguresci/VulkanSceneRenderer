#pragma once

#include <filesystem>
#include <stop_token>
#include <string_view>

namespace container::util {

struct SiteFrame;
struct SiteLayer;
struct SiteSection;
struct SurveySectionResult;

// Export exact corridor rows even when the plot previews a subset. For the
// deviation-only layer, keep both unique and ambiguous matches.
void SaveSurveySectionCsv(const std::filesystem::path& path, const SurveySectionResult& result,
    const SiteFrame& frame, const SiteSection& section, const SiteLayer& terrain,
    std::string_view targetSourceKey, bool matchedOnly, std::stop_token stop = {});

} // namespace container::util
