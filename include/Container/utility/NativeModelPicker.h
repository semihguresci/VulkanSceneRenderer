#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <vector>

struct GLFWwindow;

namespace container::ui {

enum class NativeModelPickerMode { OpenModel, SelectFolder };

// Opens a modal system dialog on the window thread. Cancellation returns no
// path. Platform and filesystem failures are reported as exceptions.
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeModelPath(GLFWwindow* owner, NativeModelPickerMode mode);

// Opens a local BCF review archive using the same native picker.
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeBcfArchivePath(GLFWwindow* owner);

// Checks the extension against the loader capabilities of the current build.
[[nodiscard]] bool IsSupportedModelFile(const std::filesystem::path& path);

struct ModelFolderIndex {
  std::vector<std::filesystem::path> files;
  std::size_t skippedEntries = 0;
  bool truncated = false;
};

// Suitable for a worker thread. Returns sorted files without following directory
// aliases. An unreadable root fails; unreadable descendants are counted.
[[nodiscard]] ModelFolderIndex
IndexModelFolder(const std::filesystem::path& folder, std::stop_token stop = {},
                 std::size_t maxFiles = 50'000);

} // namespace container::ui
