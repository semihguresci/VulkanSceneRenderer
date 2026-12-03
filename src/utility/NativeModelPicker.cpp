#include "Container/utility/NativeModelPicker.h"

#include "Container/geometry/OpenVdbLoader.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>
#include <shobjidl.h>

#include <memory>
#elif defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace container::ui {
namespace {

namespace fs = std::filesystem;

enum class PickerMode {
  OpenModel, SelectFolder, OpenBcfArchive, OpenReviewProject, SaveReviewProject, SaveDiagnosticsReport,
  OpenInspectionSurvey, SaveInspectionCsv, SaveAssemblyPartsCsv, OpenBimScheduleCsv, OpenBimIds, OpenTerrain,
  OpenSiteMap, OpenSurveyXyz, OpenSurveyRegistration, SaveSurveyRegistration, SaveSurveyDeviationReport,
  SaveSurveySectionCsv, SaveEarthworksReport, OpenSiteGeology, OpenNeuralCapture,
  OpenSitePhoto, OpenPhotoRegistration, SavePhotoRegistration, OpenDatasetRecipe, SaveDatasetRecipe,
  OpenEquipmentBindings, SaveEquipmentBindings, OpenTwinRecording, OpenVideo, OpenVideoExportJob
};

constexpr std::array<std::string_view, 12> modelExtensions{
    ".gltf", ".glb", ".ply", ".spz", ".ifc", ".ifcx", ".bim",
    ".usd", ".usda", ".usdc", ".usdz", ".vdb"};

bool modelExtensionAvailable(std::string_view extension) {
  return extension != ".vdb" || container::geometry::vdb::IsAvailable();
}

bool hasPickerExtension(const fs::path& path, std::string_view expected) {
  const auto extension = container::util::pathToUtf8(path.extension());
  return std::ranges::equal(extension, expected, [](char actual, char desired) {
    if (actual >= 'A' && actual <= 'Z') actual = static_cast<char>(actual - 'A' + 'a');
    return actual == desired;
  });
}

std::string modelFilter(char separator) {
  std::string filter;
  for (const auto extension : modelExtensions) {
    if (!modelExtensionAvailable(extension)) continue;
    if (!filter.empty()) filter += separator;
    filter += '*';
    filter += extension;
  }
  return filter;
}

bool isDirectoryAlias(const fs::path& path) {
#ifdef _WIN32
  const auto attributes = GetFileAttributesW(path.c_str());
  // A junction or volume mount can report directory status through the standard
  // filesystem API even though it leads outside the chosen directory tree.
  return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
  (void)path;
  return false;
#endif
}

#ifdef _WIN32

void checkPickerResult(HRESULT result, const char* action) {
  if (FAILED(result)) throw std::system_error(result, std::system_category(), action);
}

class PickerApartment {
public:
  PickerApartment() {
    checkPickerResult(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE),
                      "Initialize the Windows file picker");
  }
  ~PickerApartment() { CoUninitialize(); }

  PickerApartment(const PickerApartment&) = delete;
  PickerApartment& operator=(const PickerApartment&) = delete;
};

template<class Interface>
void releasePickerInterface(Interface* instance) { instance->Release(); }

std::optional<fs::path> pickDialog(GLFWwindow* owner, PickerMode mode) {
  const PickerApartment apartment;
  const bool video = mode == PickerMode::OpenVideo;
  const bool videoJob = mode == PickerMode::OpenVideoExportJob;
  const bool report = mode == PickerMode::SaveDiagnosticsReport;
  const bool assemblyParts = mode == PickerMode::SaveAssemblyPartsCsv;
  const bool schedule = mode == PickerMode::OpenBimScheduleCsv;
  const bool ids = mode == PickerMode::OpenBimIds;
  const bool terrain = mode == PickerMode::OpenTerrain;
  const bool geology = mode == PickerMode::OpenSiteGeology;
  const bool neuralCapture = mode == PickerMode::OpenNeuralCapture;
  const bool siteMap = mode == PickerMode::OpenSiteMap;
  const bool sitePhoto = mode == PickerMode::OpenSitePhoto;
  const bool savePhotoRegistration = mode == PickerMode::SavePhotoRegistration;
  const bool photoRegistration = savePhotoRegistration || mode == PickerMode::OpenPhotoRegistration;
  const bool saveRecipe = mode == PickerMode::SaveDatasetRecipe;
  const bool recipe = saveRecipe || mode == PickerMode::OpenDatasetRecipe;
  const bool saveEquipment = mode == PickerMode::SaveEquipmentBindings;
  const bool equipment = saveEquipment || mode == PickerMode::OpenEquipmentBindings;
  const bool twinRecording = mode == PickerMode::OpenTwinRecording;
  const bool surveyXyz = mode == PickerMode::OpenSurveyXyz;
  const bool saveSurveyRegistration = mode == PickerMode::SaveSurveyRegistration;
  const bool surveyRegistration = saveSurveyRegistration || mode == PickerMode::OpenSurveyRegistration;
  const bool surveyDeviation = mode == PickerMode::SaveSurveyDeviationReport;
  const bool earthworksReport = mode == PickerMode::SaveEarthworksReport;
  const bool surveySection = mode == PickerMode::SaveSurveySectionCsv;
  const bool saveCsv = surveySection || assemblyParts || mode == PickerMode::SaveInspectionCsv;
  const bool csv = schedule || saveCsv;
  const bool survey = mode == PickerMode::OpenInspectionSurvey;
  const bool saving = report || saveCsv || saveSurveyRegistration || savePhotoRegistration || saveRecipe || saveEquipment ||
      surveyDeviation || earthworksReport || mode == PickerMode::SaveReviewProject;
  const bool project = mode == PickerMode::SaveReviewProject || mode == PickerMode::OpenReviewProject;
  IFileDialog* rawDialog = nullptr;
  checkPickerResult(CoCreateInstance(saving ? CLSID_FileSaveDialog : CLSID_FileOpenDialog,
                                     nullptr, CLSCTX_INPROC_SERVER,
                                     IID_PPV_ARGS(&rawDialog)), "Create the Windows file picker");
  const std::unique_ptr<IFileDialog, decltype(&releasePickerInterface<IFileDialog>)>
      dialog(rawDialog, releasePickerInterface<IFileDialog>);

  const bool folder = mode == PickerMode::SelectFolder;
  const bool bcf = mode == PickerMode::OpenBcfArchive;
  FILEOPENDIALOGOPTIONS options{};
  checkPickerResult(dialog->GetOptions(&options), "Read file picker options");
  options |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST;
  options |= folder ? FOS_PICKFOLDERS : saving ? FOS_OVERWRITEPROMPT | FOS_STRICTFILETYPES : FOS_FILEMUSTEXIST;
  checkPickerResult(dialog->SetOptions(options), "Configure file picker options");
  const auto title = folder ? L"Choose a model folder" : bcf ? L"Open BCF review archive" :
      video ? L"Open local video" :
      videoJob ? L"Open video export job" :
      report ? L"Save Renderer Diagnostics" : schedule ? L"Open Construction Schedule" :
      ids ? L"Open IFC Information Requirements" :
      terrain ? L"Choose a local elevation GeoTIFF" :
      geology ? L"Open site geology evidence" :
      neuralCapture ? L"Open surveyed neural capture manifest" :
      siteMap ? L"Open site map overlay" :
      sitePhoto ? L"Open site photograph" :
      photoRegistration ? (savePhotoRegistration ? L"Save photograph registration" : L"Open photograph registration") :
      recipe ? (saveRecipe ? L"Save dataset recipe" : L"Open dataset recipe") :
      equipment ? (saveEquipment ? L"Save BIM equipment bindings" : L"Open BIM equipment bindings") :
      twinRecording ? L"Open BIM twin recording" :
      surveyXyz ? L"Open measured XYZ points" :
      surveyRegistration ? (saveSurveyRegistration ? L"Save survey registration" : L"Open survey registration") :
      surveyDeviation ? L"Export scan-to-IFC deviations" :
      earthworksReport ? L"Export cut-and-fill report" :
      surveySection ? L"Export survey section observations" :
      assemblyParts ? L"Export Assembly Parts" : saveCsv ? L"Export Inspection Results" :
      survey ? L"Open Registered Survey Observation" : saving ? L"Save Project As" :
      project ? L"Open Project" : L"Open model";
  checkPickerResult(dialog->SetTitle(title),
                    "Set the file picker title");
  if (!folder) {
    const auto pattern = report ? std::string("*.txt") : csv ? std::string("*.csv") :
        video ? std::string("*.mp4;*.mkv") :
        videoJob ? std::string("*.json") :
        twinRecording ? std::string("*.json;*.sqlite;*.sqlite3;*.db") :
        (survey || surveyDeviation || earthworksReport || recipe || equipment) ? std::string("*.json") :
        ids ? std::string("*.ids") : terrain ? std::string("*.tif;*.tiff") :
        geology ? std::string("*.vsrgeology") :
        neuralCapture ? std::string("*.json") :
        siteMap ? std::string("*.png;*.geojson") :
        sitePhoto ? std::string("*.png;*.jpg;*.jpeg") :
        photoRegistration ? std::string("*") + kPhotoRegistrationExtension :
        surveyXyz ? std::string("*.xyz") :
        surveyRegistration ? std::string("*") + kSurveyRegistrationExtension :
        bcf ? std::string("*.bcfzip;*.bcf") :
        project ? std::string("*") + kReviewProjectExtension : modelFilter(';');
    const std::wstring widePattern(pattern.begin(), pattern.end());
    const COMDLG_FILTERSPEC filter{report ? L"Text documents" : csv ? L"CSV tables" : survey ? L"JSON observations" :
                                  video ? L"MP4 and Matroska video" :
                                  videoJob ? L"Video export jobs" :
                                  ids ? L"buildingSMART IDS" :
                                  terrain ? L"Elevation GeoTIFF" :
                                  geology ? L"Site geology evidence" :
                                  neuralCapture ? L"Neural capture manifests" :
                                  siteMap ? L"PNG or projected GeoJSON" :
                                  sitePhoto ? L"PNG or JPEG photographs" :
                                  photoRegistration ? L"Photograph registrations" :
                                  recipe ? L"Dataset recipes" :
                                  equipment ? L"BIM equipment bindings" :
                                  twinRecording ? L"BIM twin recordings and SQLite histories" :
                                  surveyXyz ? L"Survey XYZ points" :
                                  surveyRegistration ? L"Survey registration sidecars" :
                                  surveyDeviation ? L"JSON deviation reports" :
                                  earthworksReport ? L"JSON cut-and-fill reports" :
                                  bcf ? L"BCF archives" : project ? L"Review projects" : L"Scene models",
                                  widePattern.c_str()};
    checkPickerResult(dialog->SetFileTypes(1, &filter), "Set file picker filter");
    if (saving) {
      const auto extension = widePattern.substr(2);
      checkPickerResult(dialog->SetDefaultExtension(extension.c_str()), "Set the default file extension");
      if (report)
        checkPickerResult(dialog->SetFileName(L"renderer-diagnostics.txt"), "Set the default report name");
      if (saveCsv)
        checkPickerResult(dialog->SetFileName(surveySection ? L"survey-section.csv" :
                              assemblyParts ? L"assembly-parts.csv" : L"inspection-results.csv"),
                          "Set the default CSV name");
      if (saveSurveyRegistration)
        checkPickerResult(dialog->SetFileName(L"survey-registration.vsrsurvey"), "Set the default survey sidecar name");
      if (savePhotoRegistration)
        checkPickerResult(dialog->SetFileName(L"photo-registration.vsrphotoregistration"), "Set the default photograph registration name");
      if (saveRecipe)
        checkPickerResult(dialog->SetFileName(L"capture.json"), "Set the default recipe name");
      if (saveEquipment)
        checkPickerResult(dialog->SetFileName(L"equipment-bindings.json"), "Set the default equipment binding name");
      if (surveyDeviation)
        checkPickerResult(dialog->SetFileName(L"survey-deviations.json"), "Set the default deviation report name");
      if (earthworksReport)
        checkPickerResult(dialog->SetFileName(L"terrain-cut-fill.json"), "Set the default cut-and-fill report name");
    }
  }

  const HRESULT shown = dialog->Show(owner ? glfwGetWin32Window(owner) : nullptr);
  if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return std::nullopt;
  checkPickerResult(shown, "Show the Windows file picker");
  IShellItem* rawItem = nullptr;
  checkPickerResult(dialog->GetResult(&rawItem), "Read the selected file picker item");
  const std::unique_ptr<IShellItem, decltype(&releasePickerInterface<IShellItem>)>
      item(rawItem, releasePickerInterface<IShellItem>);
  PWSTR rawPath = nullptr;
  checkPickerResult(item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath), "Read the selected filesystem path");
  const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(rawPath, CoTaskMemFree);
  return fs::path(path.get());
}

#elif defined(__linux__)

class PickerPipe {
public:
  PickerPipe() {
    if (pipe2(fds_.data(), O_CLOEXEC) < 0)
      throw std::system_error(errno, std::generic_category(), "Open file picker output pipe");
  }
  ~PickerPipe() {
    closeWriteEnd();
    close(readEnd());
  }

  PickerPipe(const PickerPipe&) = delete;
  PickerPipe& operator=(const PickerPipe&) = delete;

  [[nodiscard]] int readEnd() const { return fds_[0]; }
  [[nodiscard]] int writeEnd() const { return fds_[1]; }
  void closeWriteEnd() {
    if (fds_[1] >= 0) close(fds_[1]);
    fds_[1] = -1;
  }

private:
  std::array<int, 2> fds_{};
};

int startZenity(pid_t& pid, PickerPipe& pipe, PickerMode mode) {
  const bool video = mode == PickerMode::OpenVideo;
  const bool videoJob = mode == PickerMode::OpenVideoExportJob;
  std::string name = "zenity";
  std::string selector = "--file-selection";
  const bool folder = mode == PickerMode::SelectFolder;
  const bool bcf = mode == PickerMode::OpenBcfArchive;
  const bool report = mode == PickerMode::SaveDiagnosticsReport;
  const bool assemblyParts = mode == PickerMode::SaveAssemblyPartsCsv;
  const bool schedule = mode == PickerMode::OpenBimScheduleCsv;
  const bool ids = mode == PickerMode::OpenBimIds;
  const bool terrain = mode == PickerMode::OpenTerrain;
  const bool geology = mode == PickerMode::OpenSiteGeology;
  const bool neuralCapture = mode == PickerMode::OpenNeuralCapture;
  const bool siteMap = mode == PickerMode::OpenSiteMap;
  const bool sitePhoto = mode == PickerMode::OpenSitePhoto;
  const bool savePhotoRegistration = mode == PickerMode::SavePhotoRegistration;
  const bool photoRegistration = savePhotoRegistration || mode == PickerMode::OpenPhotoRegistration;
  const bool saveRecipe = mode == PickerMode::SaveDatasetRecipe;
  const bool recipe = saveRecipe || mode == PickerMode::OpenDatasetRecipe;
  const bool saveEquipment = mode == PickerMode::SaveEquipmentBindings;
  const bool equipment = saveEquipment || mode == PickerMode::OpenEquipmentBindings;
  const bool twinRecording = mode == PickerMode::OpenTwinRecording;
  const bool surveyXyz = mode == PickerMode::OpenSurveyXyz;
  const bool saveSurveyRegistration = mode == PickerMode::SaveSurveyRegistration;
  const bool surveyRegistration = saveSurveyRegistration || mode == PickerMode::OpenSurveyRegistration;
  const bool surveyDeviation = mode == PickerMode::SaveSurveyDeviationReport;
  const bool earthworksReport = mode == PickerMode::SaveEarthworksReport;
  const bool surveySection = mode == PickerMode::SaveSurveySectionCsv;
  const bool saveCsv = surveySection || assemblyParts || mode == PickerMode::SaveInspectionCsv;
  const bool csv = schedule || saveCsv;
  const bool survey = mode == PickerMode::OpenInspectionSurvey;
  const bool saving = report || saveCsv || saveSurveyRegistration || savePhotoRegistration || saveRecipe || saveEquipment ||
      surveyDeviation || earthworksReport || mode == PickerMode::SaveReviewProject;
  const bool project = mode == PickerMode::SaveReviewProject || mode == PickerMode::OpenReviewProject;
  std::string title = folder ? "--title=Choose a model folder" : bcf ? "--title=Open BCF review archive" :
      video ? "--title=Open local video" :
      videoJob ? "--title=Open video export job" :
      report ? "--title=Save Renderer Diagnostics" : assemblyParts ? "--title=Export Assembly Parts" :
      schedule ? "--title=Open Construction Schedule" : ids ? "--title=Open IFC Information Requirements" :
      terrain ? "--title=Choose a local elevation GeoTIFF" :
      geology ? "--title=Open site geology evidence" :
      neuralCapture ? "--title=Open surveyed neural capture manifest" :
      siteMap ? "--title=Open site map overlay" :
      sitePhoto ? "--title=Open site photograph" :
      photoRegistration ? (savePhotoRegistration ? "--title=Save photograph registration" : "--title=Open photograph registration") :
      recipe ? (saveRecipe ? "--title=Save dataset recipe" : "--title=Open dataset recipe") :
      equipment ? (saveEquipment ? "--title=Save BIM equipment bindings" : "--title=Open BIM equipment bindings") :
      twinRecording ? "--title=Open BIM twin recording" :
      surveyXyz ? "--title=Open measured XYZ points" :
      surveyRegistration ? (saveSurveyRegistration ? "--title=Save survey registration" : "--title=Open survey registration") :
      surveyDeviation ? "--title=Export scan-to-IFC deviations" :
      earthworksReport ? "--title=Export cut-and-fill report" :
      surveySection ? "--title=Export survey section observations" :
      saveCsv ? "--title=Export Inspection Results" :
      survey ? "--title=Open Registered Survey Observation" : saving ? "--title=Save Project As" :
      project ? "--title=Open Project" : "--title=Open model";
  std::string option = folder ? "--directory"
      : report ? "--file-filter=Text documents | *.txt"
      : video ? "--file-filter=MP4 and Matroska video | *.mp4 *.mkv *.MP4 *.MKV"
      : videoJob ? "--file-filter=Video export jobs | *.json *.JSON"
      : csv ? "--file-filter=CSV tables | *.csv"
      : survey ? "--file-filter=JSON observations | *.json"
      : ids ? "--file-filter=buildingSMART IDS | *.ids"
      : terrain ? "--file-filter=Elevation GeoTIFF | *.tif *.tiff *.TIF *.TIFF"
      : geology ? "--file-filter=Site geology evidence | *.vsrgeology *.VSRGEOLOGY"
      : neuralCapture ? "--file-filter=Neural capture manifests | *.json *.JSON"
      : siteMap ? "--file-filter=PNG or projected GeoJSON | *.png *.geojson *.PNG *.GEOJSON"
      : sitePhoto ? "--file-filter=PNG or JPEG photographs | *.png *.jpg *.jpeg *.PNG *.JPG *.JPEG"
      : photoRegistration ? "--file-filter=Photograph registrations | *.vsrphotoregistration *.VSRPHOTOREGISTRATION"
      : recipe ? "--file-filter=Dataset recipes | *.json *.JSON"
      : equipment ? "--file-filter=BIM equipment bindings | *.json *.JSON"
      : twinRecording ? "--file-filter=BIM twin recordings and SQLite histories | *.json *.sqlite *.sqlite3 *.db *.JSON *.SQLITE *.SQLITE3 *.DB"
      : surveyXyz ? "--file-filter=Survey XYZ points | *.xyz *.XYZ"
      : surveyRegistration ? "--file-filter=Survey registration sidecars | *.vsrsurvey *.VSRSURVEY"
      : surveyDeviation ? "--file-filter=JSON deviation reports | *.json *.JSON"
      : earthworksReport ? "--file-filter=JSON cut-and-fill reports | *.json *.JSON"
      : bcf ? "--file-filter=BCF archives | *.bcfzip *.bcf"
      : project ? std::string("--file-filter=Review projects | *") + kReviewProjectExtension
            : "--file-filter=Scene models | " + modelFilter(' ');
  char save[] = "--save";
  char overwrite[] = "--confirm-overwrite";
  char reportName[] = "--filename=renderer-diagnostics.txt";
  char csvName[] = "--filename=inspection-results.csv";
  char assemblyPartsName[] = "--filename=assembly-parts.csv";
  char surveyRegistrationName[] = "--filename=survey-registration.vsrsurvey";
  char photoRegistrationName[] = "--filename=photo-registration.vsrphotoregistration";
  char recipeName[] = "--filename=capture.json";
  char equipmentName[] = "--filename=equipment-bindings.json";
  char surveyDeviationName[] = "--filename=survey-deviations.json";
  char surveySectionName[] = "--filename=survey-section.csv";
  char earthworksReportName[] = "--filename=terrain-cut-fill.json";
  std::vector argv{name.data(), selector.data(), title.data(), option.data()};
  if (saving) {
    argv.push_back(save);
    argv.push_back(overwrite);
  }
  if (report) argv.push_back(reportName);
  if (saveCsv) argv.push_back(surveySection ? surveySectionName : assemblyParts ? assemblyPartsName : csvName);
  if (saveSurveyRegistration) argv.push_back(surveyRegistrationName);
  if (savePhotoRegistration) argv.push_back(photoRegistrationName);
  if (saveRecipe) argv.push_back(recipeName);
  if (saveEquipment) argv.push_back(equipmentName);
  if (surveyDeviation) argv.push_back(surveyDeviationName);
  if (earthworksReport) argv.push_back(earthworksReportName);
  argv.push_back(nullptr);

  posix_spawn_file_actions_t actions;
  int error = posix_spawn_file_actions_init(&actions);
  if (error != 0) return error;
  error = posix_spawn_file_actions_adddup2(&actions, pipe.writeEnd(), STDOUT_FILENO);
  if (error == 0) error = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  return error;
}

std::optional<fs::path> pickDialog(GLFWwindow*, PickerMode mode) {
  PickerPipe pipe;
  pid_t pid{};
  const int spawnError = startZenity(pid, pipe, mode);
  if (spawnError == ENOENT) {
    throw std::runtime_error(mode == PickerMode::SaveDiagnosticsReport
        ? "Saving a report requires Zenity. Use Report > Copy frame report to copy it."
        : "The native file picker requires Zenity. Enter a filesystem path instead.");
  }
  if (spawnError != 0)
    throw std::system_error(spawnError, std::generic_category(), "Start the Linux file picker");
  pipe.closeWriteEnd();

  constexpr std::size_t pathCapacity = 64 * 1024;
  std::array<char, pathCapacity> path{};
  std::array<char, 4096> chunk{};
  std::size_t length = 0;
  bool overflow = false;
  int readError = 0;
  for (;;) {
    const auto count = read(pipe.readEnd(), chunk.data(), chunk.size());
    if (count == 0) break;
    if (count < 0) {
      if (errno == EINTR) continue;
      readError = errno;
      break;
    }
    const auto size = static_cast<std::size_t>(count);
    if (size > path.size() - length) overflow = true;
    if (!overflow) {
      std::copy_n(chunk.data(), size, path.data() + length);
      length += size;
    }
  }
  int status{};
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR)
      throw std::system_error(errno, std::generic_category(), "Wait for the Linux file picker");
  }
  if (readError) throw std::system_error(readError, std::generic_category(), "Read file picker output");
  if (WIFEXITED(status) && WEXITSTATUS(status) == 1) return std::nullopt;
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    throw std::runtime_error("The Linux file picker did not return a selection.");
  if (overflow) throw std::length_error("The selected filesystem path is too long");
  if (length && path[length - 1] == '\n') --length;
  if (!length) return std::nullopt;
  return container::util::pathFromUtf8(std::string_view(path.data(), length));
}

#else

std::optional<fs::path> pickDialog(GLFWwindow*, PickerMode mode) {
  throw std::runtime_error(mode == PickerMode::SaveDiagnosticsReport
      ? "A native file picker is unavailable on this platform. Use Report > Copy frame report to copy it."
      : "A native file picker is unavailable on this platform. Enter a filesystem path instead.");
}

#endif

} // namespace

bool IsSupportedModelFile(const fs::path& path) {
  auto extension = container::util::pathToUtf8(path.extension());
  for (char& ch : extension) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return std::ranges::find(modelExtensions, extension) != modelExtensions.end() &&
      modelExtensionAvailable(extension);
}

std::optional<fs::path> PickNativeModelPath(GLFWwindow* owner, NativeModelPickerMode mode) {
  auto path = pickDialog(owner, mode == NativeModelPickerMode::SelectFolder
      ? PickerMode::SelectFolder : PickerMode::OpenModel);
  if (!path) return std::nullopt;
  if (mode == NativeModelPickerMode::SelectFolder) {
    if (!fs::is_directory(*path)) throw std::invalid_argument("Choose a model folder");
  } else if (!IsSupportedModelFile(*path) || !fs::is_regular_file(*path)) {
    throw std::invalid_argument("Choose an existing file in a supported model format");
  }
  return path;
}

std::optional<fs::path> PickNativeBcfArchivePath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::OpenBcfArchive);
  if (!path) return std::nullopt;
  if (!IsBcfArchivePath(*path) || !fs::is_regular_file(*path))
    throw std::invalid_argument("Choose an existing BCF review archive");
  return path;
}

std::optional<fs::path> PickNativeVideoPath(GLFWwindow* owner) {
  return pickDialog(owner, PickerMode::OpenVideo);
}

std::optional<fs::path> PickNativeVideoExportJobPath(GLFWwindow* owner) {
  return pickDialog(owner, PickerMode::OpenVideoExportJob);
}

bool IsBcfArchivePath(const fs::path& path) {
  auto extension = container::util::pathToUtf8(path.extension());
  for (char& ch : extension) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return extension == ".bcfzip" || extension == ".bcf";
}

bool IsReviewProjectPath(const fs::path& path) {
  auto extension = container::util::pathToUtf8(path.extension());
  for (char& ch : extension) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return extension == kReviewProjectExtension;
}

std::optional<fs::path> PickNativeReviewProjectPath(GLFWwindow* owner, NativeReviewProjectPickerMode mode) {
  const bool saving = mode == NativeReviewProjectPickerMode::Save;
  auto path = pickDialog(owner, saving ? PickerMode::SaveReviewProject : PickerMode::OpenReviewProject);
  if (!path) return std::nullopt;
  if (saving && path->extension().empty()) *path += kReviewProjectExtension;
  if (!IsReviewProjectPath(*path) || (!saving && !fs::is_regular_file(*path)))
    throw std::invalid_argument(saving ? "Choose a .vsrproject destination" : "Choose an existing .vsrproject file");
  return path;
}

std::optional<fs::path> PickNativeDiagnosticsReportPath(GLFWwindow* owner) {
  return pickDialog(owner, PickerMode::SaveDiagnosticsReport);
}

std::optional<fs::path> PickNativeInspectionSurveyPath(GLFWwindow* owner) {
  return pickDialog(owner, PickerMode::OpenInspectionSurvey);
}

std::optional<fs::path> PickNativeInspectionCsvPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::SaveInspectionCsv);
  if (path && path->extension().empty()) *path += ".csv";
  return path;
}

std::optional<fs::path> PickNativeAssemblyPartsCsvPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::SaveAssemblyPartsCsv);
  if (path && path->extension().empty()) *path += ".csv";
  return path;
}

std::optional<fs::path> PickNativeBimScheduleCsvPath(GLFWwindow* owner) {
  return pickDialog(owner, PickerMode::OpenBimScheduleCsv);
}

std::optional<fs::path> PickNativeBimIdsPath(GLFWwindow* owner) {
  return pickDialog(owner, PickerMode::OpenBimIds);
}

std::optional<fs::path> PickNativeTerrainPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::OpenTerrain);
  if (!path) return std::nullopt;
  auto extension = container::util::pathToUtf8(path->extension());
  for (char& ch : extension) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  if ((extension != ".tif" && extension != ".tiff") || !fs::is_regular_file(*path))
    throw std::invalid_argument("Choose an existing elevation GeoTIFF (.tif or .tiff)");
  return path;
}

std::optional<fs::path> PickNativeSiteMapPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::OpenSiteMap);
  if (!path) return std::nullopt;
  auto extension = container::util::pathToUtf8(path->extension());
  for (char& ch : extension) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - ('a' - 'A'));
  }
  if ((extension != ".png" && extension != ".geojson") || !fs::is_regular_file(*path))
    throw std::invalid_argument("Choose an existing PNG or projected GeoJSON file");
  return path;
}

std::optional<fs::path> PickNativeSiteGeologyPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::OpenSiteGeology);
  if (path && (!hasPickerExtension(*path, ".vsrgeology") || !fs::is_regular_file(*path)))
    throw std::invalid_argument("Choose an existing site geology file (.vsrgeology).");
  return path;
}

std::optional<fs::path> PickNativeNeuralCapturePath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::OpenNeuralCapture);
  if (path && (!hasPickerExtension(*path, ".json") || !fs::is_regular_file(*path)))
    throw std::invalid_argument("Choose an existing neural capture manifest (.json).");
  return path;
}

std::optional<fs::path> PickNativeSurveyXyzPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::OpenSurveyXyz);
  if (path && (!hasPickerExtension(*path, ".xyz") || !fs::is_regular_file(*path)))
    throw std::invalid_argument("Choose an existing survey XYZ file");
  return path;
}

std::optional<fs::path> PickNativeSurveyRegistrationPath(GLFWwindow* owner, NativeSurveyRegistrationPickerMode mode) {
  const bool saving = mode == NativeSurveyRegistrationPickerMode::Save;
  auto path = pickDialog(owner, saving ? PickerMode::SaveSurveyRegistration : PickerMode::OpenSurveyRegistration);
  if (!path) return std::nullopt;
  if (saving && path->extension().empty()) *path += kSurveyRegistrationExtension;
  if (!hasPickerExtension(*path, kSurveyRegistrationExtension) || (!saving && !fs::is_regular_file(*path)))
    throw std::invalid_argument(saving ? "Choose a .vsrsurvey destination" : "Choose an existing .vsrsurvey file");
  return path;
}

std::optional<fs::path> PickNativeSitePhotoPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::OpenSitePhoto);
  if (path && ((!hasPickerExtension(*path, ".png") && !hasPickerExtension(*path, ".jpg") &&
                !hasPickerExtension(*path, ".jpeg")) || !fs::is_regular_file(*path)))
    throw std::invalid_argument("Choose an existing PNG or JPEG photograph");
  return path;
}

std::optional<fs::path> PickNativePhotoRegistrationPath(GLFWwindow* owner, NativePhotoRegistrationPickerMode mode) {
  const bool saving = mode == NativePhotoRegistrationPickerMode::Save;
  auto path = pickDialog(owner, saving ? PickerMode::SavePhotoRegistration : PickerMode::OpenPhotoRegistration);
  if (!path) return std::nullopt;
  if (saving && path->extension().empty()) *path += kPhotoRegistrationExtension;
  if (!hasPickerExtension(*path, kPhotoRegistrationExtension) || (!saving && !fs::is_regular_file(*path)))
    throw std::invalid_argument(saving ? "Choose a .vsrphotoregistration destination" :
                                        "Choose an existing .vsrphotoregistration file");
  return path;
}

std::optional<fs::path> PickNativeDatasetRecipePath(GLFWwindow* owner, NativeDatasetRecipePickerMode mode) {
  const bool saving = mode == NativeDatasetRecipePickerMode::Save;
  auto path = pickDialog(owner, saving ? PickerMode::SaveDatasetRecipe : PickerMode::OpenDatasetRecipe);
  if (!path) return std::nullopt;
  if (saving && path->extension().empty()) *path += ".json";
  if (!hasPickerExtension(*path, ".json") || (!saving && !fs::is_regular_file(*path)))
    throw std::invalid_argument(saving ? "Choose a .json recipe destination" : "Choose an existing .json recipe");
  return path;
}

std::optional<fs::path> PickNativeBimEquipmentPath(GLFWwindow* owner, NativeBimEquipmentPickerMode mode) {
  const bool saving = mode == NativeBimEquipmentPickerMode::SaveBindings;
  const auto picker = saving ? PickerMode::SaveEquipmentBindings :
      mode == NativeBimEquipmentPickerMode::OpenRecording ? PickerMode::OpenTwinRecording : PickerMode::OpenEquipmentBindings;
  auto path = pickDialog(owner, picker);
  if (!path) return std::nullopt;
  if (saving && path->extension().empty()) *path += ".json";
  if (!hasPickerExtension(*path, ".json") || (!saving && !fs::is_regular_file(*path)))
    throw std::invalid_argument(saving ? "Choose a .json equipment binding destination" : "Choose an existing .json file");
  return path;
}

std::optional<fs::path> PickNativeSurveyDeviationReportPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::SaveSurveyDeviationReport);
  if (path && path->extension().empty()) *path += ".json";
  if (path && !hasPickerExtension(*path, ".json")) throw std::invalid_argument("Choose a .json report destination");
  return path;
}

std::optional<fs::path> PickNativeSurveySectionCsvPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::SaveSurveySectionCsv);
  if (path && path->extension().empty()) *path += ".csv";
  if (path && !hasPickerExtension(*path, ".csv")) throw std::invalid_argument("Choose a .csv report destination");
  return path;
}

std::optional<fs::path> PickNativeEarthworksReportPath(GLFWwindow* owner) {
  auto path = pickDialog(owner, PickerMode::SaveEarthworksReport);
  if (path && path->extension().empty()) *path += ".json";
  if (path && !hasPickerExtension(*path, ".json")) throw std::invalid_argument("Choose a .json report destination");
  return path;
}

ModelFolderIndex IndexModelFolder(const fs::path& folder, std::stop_token stop, std::size_t maxFiles) {
  if (folder.empty()) throw std::invalid_argument("Choose a model folder first");
  if (maxFiles == 0) throw std::invalid_argument("The folder index needs a positive file capacity");
  container::util::checkModelImportCancellation(stop);

  ModelFolderIndex result;
  const fs::directory_iterator end;
  std::vector<fs::directory_iterator> directories;
  directories.emplace_back(fs::absolute(folder));
  while (!directories.empty()) {
    container::util::checkModelImportCancellation(stop);
    if (directories.back() == end) {
      directories.pop_back();
      continue;
    }

    const fs::directory_entry entry = *directories.back();
    std::error_code nextError;
    directories.back().increment(nextError);
    if (nextError) ++result.skippedEntries;

    std::error_code error;
    const auto type = entry.symlink_status(error);
    if (error || fs::is_symlink(type)) {
      ++result.skippedEntries;
      continue;
    }
    if (fs::is_directory(type)) {
      if (isDirectoryAlias(entry.path())) {
        ++result.skippedEntries;
        continue;
      }
      fs::directory_iterator subtree(entry.path(), error);
      if (error) ++result.skippedEntries;
      else directories.push_back(std::move(subtree));
      continue;
    }
    if (!fs::is_regular_file(type) || !IsSupportedModelFile(entry.path())) continue;

    // Keep the first paths by sort order even if the platform enumerates the
    // same directory in a different order across runs.
    if (result.files.size() == maxFiles) {
      result.truncated = true;
      if (!(entry.path() < result.files.front())) continue;
      std::pop_heap(result.files.begin(), result.files.end());
      result.files.back() = entry.path();
    } else {
      result.files.push_back(entry.path());
    }
    std::push_heap(result.files.begin(), result.files.end());
  }
  std::sort_heap(result.files.begin(), result.files.end());
  return result;
}

} // namespace container::ui
