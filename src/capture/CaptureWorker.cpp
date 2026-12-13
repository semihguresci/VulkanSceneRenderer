#include "CaptureWorker.h"

#include "CaptureRecipe.h"
#include "Container/capture/LocalCapture.h"
#include "Container/launch/LaunchRequest.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/NativeFilePath.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <Windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace container::capture::detail {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

[[noreturn]] void invalid(const std::string& message) {
  throw CaptureError(ErrorCode::InvalidResult, message);
}

Json fingerprint(const fs::path& path) {
  const auto content = container::util::FingerprintFileContent(path);
  return {{"sha256", content.digest}, {"byteSize", content.byteSize}};
}

Json readObject(const fs::path& path) {
  const auto filePath = util::nativeFilePath(path);
  std::ifstream input(filePath, std::ios::binary);
  if (!input || fs::file_size(filePath) > (64u << 20))
    invalid("cannot read capture metadata " + util::pathToUtf8(path));
  try {
    auto result = Json::parse(input);
    if (result.is_object()) return result;
  } catch (const Json::exception& error) {
    invalid("invalid capture metadata " + util::pathToUtf8(path) + ": " + error.what());
  }
  invalid("capture metadata is not an object: " + util::pathToUtf8(path));
}

void writeObject(const fs::path& path, const Json& value,
                 util::AtomicFilePublication publication = util::AtomicFilePublication::CreateNew) {
  util::writeFileAtomically(path, value.dump(2) + '\n', publication);
}

void checkDatasetFiles(const fs::path& directory, bool published) {
  const auto expected = fs::canonical(directory.parent_path()) / directory.filename();
  if (fs::symlink_status(directory).type() != fs::file_type::directory || fs::canonical(directory) != expected)
    invalid("expected a real sample directory: " + util::pathToUtf8(directory));
  size_t count = 0;
  for (const auto& entry : fs::directory_iterator(directory)) {
    const auto name = util::pathToUtf8(entry.path().filename());
    if ((std::ranges::find(datasetFiles, name) == datasetFiles.end() && !(published && name == "sample.json")) ||
        entry.symlink_status().type() != fs::file_type::regular || fs::canonical(entry.path()) != expected / name)
      invalid("unexpected capture artifact: " + util::pathToUtf8(entry.path()));
    ++count;
  }
  if (count != datasetFiles.size() + size_t(published)) invalid("sample has missing capture artifacts");
}

Json normalizeSource(Json source) {
  if (!source.is_object() || !source.contains("dependencies") || !source["dependencies"].is_array())
    invalid("renderer dataset has an invalid source receipt");
  auto& dependencies = source["dependencies"].get_ref<Json::array_t&>();
  for (const auto& entry : dependencies)
    if (!entry.is_object() || !entry.contains("path") || !entry["path"].is_string())
      invalid("renderer dataset has an invalid dependency receipt");
  std::ranges::sort(dependencies, {}, [](const Json& item) { return item["path"].get<std::string>(); });
  return source;
}

bool needsNormals(const Json& receipt) {
  const auto& channels = receipt.at("channels");
  return std::ranges::find(channels, Json("N")) != channels.end();
}

Json verifyDataset(const Json& manifest, const SamplePlan& sample, bool headless) {
  if (manifest.value("schema", "") != "container.sensor-camera-dataset" || manifest.value("version", 0) != 2 ||
      manifest.value("sourceKind", "") != "gltf" || manifest.value("frameCount", 0) != 1 ||
      manifest.value("labels", "") != "labels.json")
    invalid("renderer did not produce a one-frame glTF dataset");
  if (manifest.value("captureTarget", "window") != (headless ? "offscreen" : "window"))
    invalid("rendered capture target differs from the requested target");
  const auto& plan = sample.receipt;
  if (normalizeSource(manifest.value("sceneSource", Json())) != normalizeSource(plan.at("sceneSource")))
    invalid("rendered source fingerprints, scene index or units differ from the recipe");
  const Json expectedVariant = plan.at("materialVariant") == -1 ? Json() : plan.at("materialVariant");
  if (!manifest.contains("materialVariantIndex") || manifest["materialVariantIndex"] != expectedVariant ||
      manifest.contains("normals") != needsNormals(plan))
    invalid("rendered material variant or normals differ from the recipe");
  auto build = manifest.value("build", Json());
  for (const auto key : {"revision", "configuration", "compiler"}) {
    if (!build.is_object() || !build.contains(key) || !build[key].is_string() ||
        build[key].get_ref<const std::string&>().empty())
      invalid("dataset has no renderer build metadata; use an installed VulkanSceneRenderer runtime");
  }
  return build;
}

Json inputReceipt(const SamplePlan& sample, bool headless) {
  Json receipt = sample.receipt;
  receipt["schema"] = "container.sensor-capture-sample";
  receipt["version"] = 1;
  if (headless) receipt["captureTarget"] = "offscreen";
  return receipt;
}

Json splitOf(const SamplePlan& sample) {
  return {{sample.receipt.at("split").get<std::string>(), Json::array({0})}};
}

#ifdef _WIN32
struct Handle {
  explicit Handle(HANDLE value) : value(value) {}
  ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
  Handle(const Handle&) = delete;
  HANDLE value;
};

std::wstring quoteArgument(const std::wstring& argument) {
  // CreateProcess consumes a string. Encode each argument for the Microsoft CRT parser.
  std::wstring quoted = L"\"";
  size_t backslashes = 0;
  for (const wchar_t character : argument) {
    if (character == L'\\') {
      ++backslashes;
      continue;
    }
    quoted.append(character == L'\"' ? 2 * backslashes + 1 : backslashes, L'\\');
    backslashes = 0;
    quoted.push_back(character);
  }
  quoted.append(2 * backslashes, L'\\');
  quoted.push_back(L'\"');
  return quoted;
}

[[noreturn]] void winProcessError(const char* operation) {
  throw CaptureError(ErrorCode::UnavailableRuntime, std::string(operation) + ": " +
      std::system_category().message(static_cast<int>(GetLastError())));
}

const char* rendererStartupMessage(uint32_t status) noexcept {
  // CreateProcess can succeed before Windows resolves the renderer's DLL imports.
  switch (status) {
    case windowsPathTooLongExitStatus:
      return "Windows could not start the renderer because a startup path was too long.";
    case 0xC0000135u: // STATUS_DLL_NOT_FOUND
      return "Windows could not start the renderer because a required DLL was missing.";
    case 0xC0000138u: // STATUS_ORDINAL_NOT_FOUND
    case 0xC0000139u: // STATUS_ENTRYPOINT_NOT_FOUND
      return "Windows could not start the renderer because a DLL lacked a required entry point.";
    case 0xC000007Bu: // STATUS_INVALID_IMAGE_FORMAT
    case 0xC000012Fu: // STATUS_INVALID_IMAGE_NOT_MZ
      return "Windows could not start the renderer because an executable or DLL was invalid or incompatible.";
    default:
      return nullptr;
  }
}

uint32_t runProcess(const std::vector<fs::path>& arguments, const fs::path& log,
                    std::optional<std::chrono::milliseconds> timeout = {}) {
  const auto& executable = arguments.front();
  std::wstring command;
  for (const auto& arg : arguments) {
    if (!command.empty()) command.push_back(L' ');
    command += quoteArgument(arg.native());
  }
  SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  const auto nativeLog = util::nativeFilePath(log);
  const Handle stream(CreateFileW(nativeLog.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr));
  if (stream.value == INVALID_HANDLE_VALUE) winProcessError("open renderer diagnostic log");
  const Handle nullInput(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (nullInput.value == INVALID_HANDLE_VALUE) winProcessError("open renderer input stream");
  SIZE_T storageSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &storageSize);
  std::vector<std::byte> storage(storageSize);
  auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  if (!InitializeProcThreadAttributeList(attributes, 1, 0, &storageSize)) winProcessError("initialize renderer launch");
  struct AttributesGuard {
    LPPROC_THREAD_ATTRIBUTE_LIST value;
    ~AttributesGuard() { DeleteProcThreadAttributeList(value); }
  } guard{attributes};
  HANDLE inherited[]{stream.value, nullInput.value};
  if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                 inherited, sizeof(inherited), nullptr, nullptr))
    winProcessError("configure renderer diagnostic streams");
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = stream.value;
  startup.StartupInfo.hStdInput = nullInput.value;
  startup.lpAttributeList = attributes;
  PROCESS_INFORMATION process{};
  auto workingDirectory = executable.parent_path();
  // CreateProcessW still limits the child working directory. Renderer assets
  // are discovered beside the executable and the capture arguments are absolute.
  while (workingDirectory.native().size() >= MAX_PATH - 1 && workingDirectory.has_relative_path())
    workingDirectory = workingDirectory.parent_path();
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                      CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                      workingDirectory.c_str(), &startup.StartupInfo, &process))
    winProcessError("start VulkanSceneRenderer");
  const Handle child(process.hProcess), thread(process.hThread);
  const DWORD wait = WaitForSingleObject(child.value, timeout ? static_cast<DWORD>(timeout->count()) : INFINITE);
  if (wait == WAIT_TIMEOUT) {
    if (!TerminateProcess(child.value, 124) && WaitForSingleObject(child.value, 0) != WAIT_OBJECT_0)
      winProcessError("stop timed-out VulkanSceneRenderer diagnostic");
    if (WaitForSingleObject(child.value, INFINITE) != WAIT_OBJECT_0) winProcessError("drain VulkanSceneRenderer diagnostic");
    return 124;
  }
  if (wait != WAIT_OBJECT_0) winProcessError("wait for VulkanSceneRenderer");
  DWORD status = 0;
  if (!GetExitCodeProcess(child.value, &status)) winProcessError("get VulkanSceneRenderer exit status");
  return status;
}
#else
void checkProcessError(int error, const char* operation) {
  if (error)
    throw CaptureError(ErrorCode::UnavailableRuntime, std::string(operation) + ": " +
        std::generic_category().message(error));
}

uint32_t runProcess(const std::vector<fs::path>& arguments, const fs::path& log,
                    std::optional<std::chrono::milliseconds> timeout = {}) {
  // The paths are absolute and the renderer discovers its assets beside its executable.
  std::vector<std::string> strings;
  strings.reserve(arguments.size());
  for (const auto& argument : arguments) strings.push_back(argument.native());
  std::vector<char*> argv;
  for (auto& argument : strings) argv.push_back(argument.data());
  argv.push_back(nullptr);
  posix_spawn_file_actions_t actions;
  checkProcessError(posix_spawn_file_actions_init(&actions), "initialize renderer diagnostic streams");
  struct ActionsGuard {
    posix_spawn_file_actions_t& value;
    ~ActionsGuard() { posix_spawn_file_actions_destroy(&value); }
  } actionsGuard{actions};
  checkProcessError(posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0), "isolate renderer input");
  checkProcessError(posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, log.c_str(),
      O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0600), "open renderer diagnostic log");
  checkProcessError(posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO), "redirect renderer diagnostics");
  posix_spawnattr_t attributes;
  checkProcessError(posix_spawnattr_init(&attributes), "initialize renderer launch");
  struct AttributesGuard {
    posix_spawnattr_t& value;
    ~AttributesGuard() { posix_spawnattr_destroy(&value); }
  } attributesGuard{attributes};
  checkProcessError(posix_spawnattr_setpgroup(&attributes, 0), "isolate renderer from terminal cancellation");
  checkProcessError(posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP), "configure renderer launch");
  pid_t child = 0;
  checkProcessError(posix_spawn(&child, arguments.front().c_str(), &actions, &attributes, argv.data(), environ),
                    "start VulkanSceneRenderer");
  int status = 0;
  if (timeout) {
    const auto deadline = std::chrono::steady_clock::now() + *timeout;
    for (;;) {
      const auto finished = waitpid(child, &status, WNOHANG);
      if (finished == child) return WIFEXITED(status) ? static_cast<uint32_t>(WEXITSTATUS(status)) :
          128u + static_cast<uint32_t>(WTERMSIG(status));
      if (finished < 0 && errno != EINTR) checkProcessError(errno, "wait for VulkanSceneRenderer diagnostic");
      if (std::chrono::steady_clock::now() >= deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (::kill(child, SIGKILL) != 0 && errno != ESRCH) checkProcessError(errno, "stop timed-out VulkanSceneRenderer diagnostic");
    while (waitpid(child, &status, 0) < 0)
      if (errno != EINTR) checkProcessError(errno, "drain VulkanSceneRenderer diagnostic");
    return 124;
  }
  while (waitpid(child, &status, 0) < 0) {
    if (errno != EINTR) checkProcessError(errno, "wait for VulkanSceneRenderer");
  }
  return WIFEXITED(status) ? static_cast<uint32_t>(WEXITSTATUS(status)) : 128u + static_cast<uint32_t>(WTERMSIG(status));
}
#endif

std::string lowercase(std::string value) {
  for (auto& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return value;
}

std::string validationFailure(const fs::path& log) {
  std::ifstream input(util::nativeFilePath(log), std::ios::binary);
  std::array<char, 8192> block{};
  std::string tail;
  while (input.read(block.data(), block.size()) || input.gcount()) {
    auto text = tail + std::string(block.data(), static_cast<size_t>(input.gcount()));
    auto lower = lowercase(text);
    for (const auto needle : {"vuid-", "sync-hazard", "validation error", "hazard detected"}) {
      if (const auto match = lower.find(needle); match != std::string::npos)
        return text.substr(match, 512);
    }
    tail = text.substr(text.size() > 64 ? text.size() - 64 : 0);
  }
  return {};
}

std::string logTail(const fs::path& log, std::streamoff limit) {
  std::ifstream input(util::nativeFilePath(log), std::ios::binary | std::ios::ate);
  std::string tail;
  if (input) {
    const auto end = static_cast<std::streamoff>(input.tellg());
    if (end > 0) {
      tail.resize(static_cast<size_t>(std::min(limit, end)));
      input.seekg(end - static_cast<std::streamoff>(tail.size()));
      input.read(tail.data(), static_cast<std::streamsize>(tail.size()));
      tail.resize(static_cast<size_t>(input.gcount()));
    }
  }
  return tail;
}

void capture(const std::vector<fs::path>& args, const fs::path& log, bool validation) {
  const auto exitStatus = runProcess(args, log);
  if (!exitStatus) {
    if (validation) {
      if (const auto error = validationFailure(log); !error.empty())
        throw CaptureError(ErrorCode::RendererFailure, "Vulkan validation failed: " + error);
    }
    return;
  }
#ifdef _WIN32
  if (exitStatus == windowsPathTooLongExitStatus)
    throw CaptureError(ErrorCode::UnavailableRuntime, std::string(rendererStartupMessage(exitStatus)) +
                       " Move the runtime to a shorter Windows path.");
#endif
  const auto tail = logTail(log, 4096);
  const auto lower = lowercase(tail);
  const auto code = lower.contains("no vulkan device") || lower.contains("no compatible vulkan device") ||
                    lower.contains("incompatible_driver") || lower.contains("incompatibledriver") ||
                    lower.contains("failed to create vulkan instance") || lower.contains("failed to load vulkan")
      ? ErrorCode::UnavailableRuntime : ErrorCode::RendererFailure;
  throw CaptureError(code, "renderer exited with status " + std::to_string(exitStatus) + "; log: " +
      util::pathToUtf8(log) + (tail.empty() ? "" : "\n" + tail));
}

} // namespace

Json probeDatasetRuntime(const fs::path& renderer, const fs::path& staging) {
  const auto report = staging / "renderer-diagnostics.json";
  const auto log = staging / "renderer-diagnostics.log";
  const auto status = runProcess({renderer, "--dataset-diagnostics", report}, log, std::chrono::seconds(30));
  if (status == 124)
    throw CaptureError(ErrorCode::UnavailableRuntime, "The headless Vulkan probe timed out after 30 seconds; check the current graphics driver");
  if (!fs::is_regular_file(fs::symlink_status(report))) {
#ifdef _WIN32
    if (const auto* message = rendererStartupMessage(status))
      throw RendererStartupError(status, message);
#endif
    const auto tail = logTail(log, 800);
    throw CaptureError(ErrorCode::UnavailableRuntime, "The renderer did not produce native dataset diagnostics (exit " +
        std::to_string(status) + "); run this command with the matching VulkanSceneRenderer executable" +
        (tail.empty() ? std::string{} : "\n" + tail));
  }
  if (fs::file_size(report) > 65536) invalid("renderer dataset diagnostics exceed the report size limit");
  auto probe = readObject(report);
  if (probe.value("schema", "") != "container.renderer-dataset-diagnostics" || probe.value("version", 0) != 1 ||
      !probe.contains("ok") || !probe["ok"].is_boolean() || probe["ok"].get<bool>() != (status == 0) ||
      !probe.contains("device") || !probe.contains("backends") || !probe["backends"].is_object() ||
      !probe.contains("build") || !probe["build"].is_object())
    invalid("renderer returned invalid or incompatible dataset diagnostics");
  return probe;
}

Json rendererIdentity(const fs::path& renderer) {
  Json shaders = Json::array();
  const auto directory = util::nativeFilePath(renderer.parent_path() / "spv_shaders");
  if (fs::exists(directory)) {
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(directory)) {
      auto extension = util::pathToUtf8(entry.path().extension());
#ifdef _WIN32
      extension = lowercase(std::move(extension));
#endif
      if (extension != ".spv") continue;
      if (!entry.is_regular_file()) throw CaptureError(ErrorCode::UnavailableRuntime, "invalid compiled shader path");
      paths.push_back(entry.path());
    }
    std::ranges::sort(paths, {}, [](const fs::path& path) { return util::pathToUtf8(path.filename()); });
    for (const auto& path : paths) {
      auto digest = fingerprint(path);
      digest["path"] = util::pathToUtf8(fs::path("spv_shaders") / path.filename());
#ifdef _WIN32
      auto portable = digest["path"].get<std::string>();
      std::ranges::replace(portable, '\\', '/');
      digest["path"] = std::move(portable);
#endif
      shaders.push_back(std::move(digest));
    }
  }
  return {{"executable", fingerprint(renderer)}, {"shaderFiles", std::move(shaders)}};
}

Json readRecordedSample(const fs::path& directory) {
  checkDatasetFiles(directory, true);
  auto receipt = readObject(directory / "sample.json");
  if (receipt.value("schema", "") != "container.sensor-capture-sample" || receipt.value("version", 0) != 1)
    invalid("expected a version-1 sample receipt");
  const auto outputs = receipt.value("outputs", Json());
  if (!outputs.is_object() || outputs.size() != datasetFiles.size()) invalid("invalid sample output fingerprints");
  for (const auto name : datasetFiles) {
    if (outputs.value(std::string(name), Json()) != fingerprint(directory / name))
      invalid("published output fingerprint mismatch: " + util::pathToUtf8(directory / name));
  }
  return receipt;
}

Json verifyPublishedSample(const fs::path& directory, const SamplePlan& sample,
                          const Json& executable, bool headless) {
  auto receipt = readRecordedSample(directory);
  auto inputs = receipt;
  inputs.erase("renderer");
  inputs.erase("outputs");
  if (inputs != inputReceipt(sample, headless)) invalid("published sample inputs differ from the recipe");
  const auto manifest = readObject(directory / "dataset.json");
  auto renderer = executable;
  renderer["build"] = verifyDataset(manifest, sample, headless);
  if (receipt.value("renderer", Json()) != renderer) invalid("published sample renderer differs from the current renderer");
  if (manifest.value("splits", Json()) != splitOf(sample)) invalid("published dataset split differs from the recipe");
  return receipt;
}

Json stageSample(const SamplePlan& sample, const fs::path& renderer, const fs::path& staging,
                 const Json& executable, const fs::path& log, bool headless, bool validation) {
  const auto& plan = sample.receipt;
  const auto camera = staging / "camera.json";
  const auto pose = staging / "object-pose.json";
  const auto labels = staging / "input-labels.json";
  const auto dataset = staging / "dataset";
  launch::Request request;
  request.model = util::pathToUtf8(sample.assetPath);
  request.scene = plan.at("source").at("sceneIndex").get<uint32_t>();
  request.importScale = plan.at("source").at("metersPerSourceUnit").get<float>();
  request.variant = plan.at("materialVariant").get<int32_t>();
  request.sensorCamera = util::pathToUtf8(camera);
  request.sensorLabels = util::pathToUtf8(labels);
  request.sensorOutput = util::pathToUtf8(dataset);
  request.technique = launch::Technique::DeferredRaster;
  request.msaa = 1;
  request.taa = false;
  request.validation = validation;
  request.sensorHeadless = headless;
  request.sensorNormals = needsNormals(plan);
  if (!plan.at("objectPose").is_null()) request.sensorPose = util::pathToUtf8(pose);
  std::vector<fs::path> args{renderer};
  for (const auto& word : launch::arguments(request)) args.emplace_back(util::pathFromUtf8(word));
  args.insert(args.end(), {"--sky", "gradient"});

  writeObject(camera, plan.at("camera"));
  fs::copy_file(sample.labelsPath, labels);
  auto expectedLabels = plan.at("source").at("labels");
  expectedLabels.erase("path");
  if (fingerprint(labels) != expectedLabels)
    throw CaptureError(ErrorCode::InvalidRecipe, "source label sidecar changed after recipe validation");

  if (request.sensorPose) writeObject(pose, plan.at("objectPose"));
  const auto appendVector = [&](const char* flag, const Json& values) {
    args.emplace_back(flag);
    for (const auto& component : values) args.emplace_back(component.dump());
  };
  if (!plan.at("background").is_null()) appendVector("--background-color", plan.at("background"));
  const auto& lighting = plan.at("lighting");
  if (const auto direction = lighting.find("direction"); direction != lighting.end()) {
    appendVector("--directional-direction", Json::array({-direction->at(1).get<double>(),
        direction->at(2).get<double>(), -direction->at(0).get<double>()}));
  }
  if (lighting.contains("color")) appendVector("--directional-color", lighting.at("color"));
  if (lighting.contains("intensity")) args.insert(args.end(), {"--directional-intensity", lighting.at("intensity").dump()});
  if (lighting.contains("environmentIntensity"))
    args.insert(args.end(), {"--environment-intensity", lighting.at("environmentIntensity").dump()});

  capture(args, log, validation);
  checkDatasetFiles(dataset, false);
  auto manifest = readObject(dataset / "dataset.json");
  auto identity = executable;
  identity["build"] = verifyDataset(manifest, sample, headless);
  manifest["splits"] = splitOf(sample);
  writeObject(dataset / "dataset.json", manifest, util::AtomicFilePublication::ReplaceExisting);
  auto receipt = inputReceipt(sample, headless);
  receipt["renderer"] = std::move(identity);
  receipt["outputs"] = Json::object();
  for (const auto name : datasetFiles)
    receipt["outputs"][std::string(name)] = fingerprint(dataset / name);
  writeObject(dataset / "sample.json", receipt);
  return receipt;
}

} // namespace container::capture::detail
