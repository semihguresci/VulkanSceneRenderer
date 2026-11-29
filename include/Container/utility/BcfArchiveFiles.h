#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace container::ui::bcf {

struct BcfArchiveFile {
  std::string path;
  std::string bytes;
};

// Read normalized relative ZIP entry paths with their original payload bytes.
[[nodiscard]] std::optional<std::vector<BcfArchiveFile>> LoadBcfArchiveEntries(
    const std::filesystem::path& path, std::string* error = nullptr);

// Publish only to a new destination, including when the name is an input alias.
bool SaveMergedBcfArchive(std::span<const BcfArchiveFile> files,
                          const std::filesystem::path& path,
                          std::string* error = nullptr);

}  // namespace container::ui::bcf
