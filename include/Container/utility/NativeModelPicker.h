#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <vector>

struct GLFWwindow;

namespace container::ui {

enum class NativeModelPickerMode { OpenModel, SelectFolder };
enum class NativeReviewProjectPickerMode { Open, Save };
enum class NativeSurveyRegistrationPickerMode { Open, Save };
enum class NativePhotoRegistrationPickerMode { Open, Save };
enum class NativeDatasetRecipePickerMode { Open, Save };
enum class NativeBimEquipmentPickerMode { OpenBindings, SaveBindings, OpenRecording };
inline constexpr char kReviewProjectExtension[] = ".vsrproject";
inline constexpr char kSurveyRegistrationExtension[] = ".vsrsurvey";
inline constexpr char kPhotoRegistrationExtension[] = ".vsrphotoregistration";

// Opens a modal system dialog on the window thread. Cancellation returns no
// path. Platform and filesystem failures are reported as exceptions.
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeModelPath(GLFWwindow* owner, NativeModelPickerMode mode);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeVideoPath(GLFWwindow* owner);
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeVideoExportJobPath(GLFWwindow* owner);

// Opens a local BCF review archive using the same native picker.
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeBcfArchivePath(GLFWwindow* owner);
[[nodiscard]] bool IsBcfArchivePath(const std::filesystem::path& path);

// The project picker selects a manifest path. The project writer owns creation
// and atomic replacement of the file.
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeReviewProjectPath(GLFWwindow* owner, NativeReviewProjectPickerMode mode);
[[nodiscard]] bool IsReviewProjectPath(const std::filesystem::path& path);

// Selects a text report destination and confirms replacement in the system dialog.
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeDiagnosticsReportPath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeInspectionSurveyPath(GLFWwindow* owner);
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeInspectionCsvPath(GLFWwindow* owner);
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeAssemblyPartsCsvPath(GLFWwindow* owner);
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeBimScheduleCsvPath(GLFWwindow* owner);
[[nodiscard]] std::optional<std::filesystem::path>
PickNativeBimIdsPath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeTerrainPath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeSiteGeologyPath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeNeuralCapturePath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeSiteMapPath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeSurveyXyzPath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeSurveyRegistrationPath(GLFWwindow* owner, NativeSurveyRegistrationPickerMode mode);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeSitePhotoPath(GLFWwindow* owner);
[[nodiscard]] std::optional<std::filesystem::path>
PickNativePhotoRegistrationPath(GLFWwindow* owner, NativePhotoRegistrationPickerMode mode);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeDatasetRecipePath(GLFWwindow* owner, NativeDatasetRecipePickerMode mode);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeBimEquipmentPath(GLFWwindow* owner, NativeBimEquipmentPickerMode mode);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeSurveyDeviationReportPath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeSurveySectionCsvPath(GLFWwindow* owner);

[[nodiscard]] std::optional<std::filesystem::path>
PickNativeEarthworksReportPath(GLFWwindow* owner);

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
