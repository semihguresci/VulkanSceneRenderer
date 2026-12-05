#include "Container/capture/LocalCapture.h"

#include "CaptureBatchState.h"
#include "CaptureDiagnostics.h"
#include "CaptureRecipe.h"
#include "CaptureWorker.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iomanip>
#include <optional>
#include <random>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace container::capture {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using detail::BatchState;
using detail::Recipe;

std::string portablePath(const fs::path& path) {
  const auto utf8 = path.generic_u8string();
  return std::string(utf8.begin(), utf8.end());
}

void checkVersion(const Options& options) {
  if (options.version != protocolVersion)
    throw CaptureError(ErrorCode::IncompatibleVersion, "capture API version " + std::to_string(options.version) +
                       " is unsupported; this runtime implements version " + std::to_string(protocolVersion));
}

fs::path environmentPath(const char* name) {
#ifdef _WIN32
  auto wide = util::pathFromUtf8(name).native();
  if (const auto* value = _wgetenv(wide.c_str()); value && *value) return fs::path(value);
#else
  if (const auto* value = std::getenv(name); value && *value) return fs::path(value);
#endif
  return {};
}

fs::path runningExecutable() {
#ifdef _WIN32
  std::wstring name(32768, L'\0');
  const auto length = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
  if (length == 0 || length >= name.size()) return {};
  name.resize(length);
  return fs::path(name);
#else
  std::error_code error;
  const auto executable = fs::canonical("/proc/self/exe", error);
  if (error) return {};
  return executable;
#endif
}

fs::path peerRenderer() {
  const auto executable = runningExecutable();
  if (executable.empty()) return {};
#ifdef _WIN32
  return executable.parent_path() / "VulkanSceneRenderer.exe";
#else
  return executable.parent_path() / "VulkanSceneRenderer";
#endif
}

fs::path findRenderer(const Options& options) {
  const auto installed = peerRenderer();
  const auto environment = options.renderer.empty() ? environmentPath("CONTAINER_CAPTURE_RENDERER") : fs::path{};
  const auto path = !options.renderer.empty() ? options.renderer : !environment.empty() ? environment : installed;
  std::error_code error;
  const auto renderer = fs::canonical(path, error);
  bool executable = !error && fs::is_regular_file(renderer, error);
#ifndef _WIN32
  executable = executable && ::access(renderer.c_str(), X_OK) == 0;
#endif
  if (!executable)
    throw CaptureError(ErrorCode::UnavailableRuntime, "VulkanSceneRenderer executable not found at " +
        util::pathToUtf8(path) + "; provide --renderer or set CONTAINER_CAPTURE_RENDERER");
  return renderer;
}

Json manifestFor(const Recipe& recipe, const fs::path& renderer, bool headless) {
  auto manifest = recipe.batchInputs();
  manifest["schema"] = "container.sensor-capture-batch";
  manifest["version"] = 1;
  manifest["renderer"] = detail::rendererIdentity(renderer);
  if (headless) manifest["captureTarget"] = "offscreen";
  return manifest;
}

class StagingDirectory {
 public:
  explicit StagingDirectory(const fs::path& root) {
    std::random_device random;
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
      std::ostringstream name;
      name << ".capture-" << std::hex << std::setfill('0');
      for (unsigned i = 0; i < 4; ++i) name << std::setw(8) << static_cast<uint32_t>(random());
      path_ = root / name.str();
      if (fs::create_directory(path_)) return;
    }
    throw CaptureError(ErrorCode::Io, "could not reserve a private capture staging directory");
  }

  ~StagingDirectory() {
    std::error_code error;
    fs::remove_all(path_, error);
  }
  StagingDirectory(const StagingDirectory&) = delete;
  StagingDirectory& operator=(const StagingDirectory&) = delete;
  const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

void notify(const BatchState& batch, uint32_t total, const ProgressCallback& callback) {
  if (!callback) return;
  auto body = batch.progress();
  body.erase("runToken");
  body["sampleCount"] = total;
  const auto id = body["current"].is_string() ? body["current"].get<std::string>() : std::string{};
  if (!id.empty()) {
    body["path"] = portablePath(detail::samplePath(batch.root(), id).lexically_relative(batch.root()));
    body["log"] = portablePath(detail::logPath(batch.root(), id).lexically_relative(batch.root()));
  }
  callback(Progress{body["state"].get<std::string>(), body["completed"].get<uint32_t>(), total, id, body.dump()});
}

std::string safeDiagnostic(const char* message) {
  std::string text(message);
  if (text.size() > 1300) text.resize(1300);
  return Json::parse(Json(text).dump(-1, ' ', true, Json::error_handler_t::replace)).get<std::string>();
}

fs::path diagnosticTarget(const fs::path& input) {
  const auto absolute = fs::absolute(input);
  if (!absolute.has_filename()) throw CaptureError(ErrorCode::Io, "diagnostic target requires a file or directory name");
  const auto parent = fs::canonical(absolute.parent_path());
  if (!fs::is_directory(parent)) throw CaptureError(ErrorCode::Io, "diagnostic target parent is not a directory");
  return parent / absolute.filename();
}

bool sameDiagnosticPath(const fs::path& first, const fs::path& second) {
#ifdef _WIN32
  return CompareStringOrdinal(first.c_str(), -1, second.c_str(), -1, TRUE) == CSTR_EQUAL;
#else
  return first == second;
#endif
}

constexpr std::array packageMetadataFields{"version", "source_commit", "configuration", "platform", "vulkan_api"};

std::optional<Json> readPackageBuildDocument(const fs::path& executable, Json& component) {
  const auto invalid = [&](std::string_view reason, std::string message) -> std::optional<Json> {
    component["packageManifest"] = {{"status", "invalid"}, {"reason", reason}};
    component["error"] = {{"stage", "package-manifest"}, {"message", std::move(message)},
        {"action", "Reinstall or extract the complete matching dataset package into a fresh folder."}};
    return std::nullopt;
  };
  const auto path = executable.parent_path() / "build-info.json";
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  if (status.type() == fs::file_type::not_found && (!error || error == std::errc::no_such_file_or_directory)) {
    component["packageManifest"] = {{"status", "not-present"}};
    return Json(nullptr);
  }
  if (error) return invalid("unreadable", "Could not inspect build-info.json beside the executable.");
  if (!fs::is_regular_file(status)) return invalid("not-regular-file", "build-info.json is not a regular file.");
  const auto size = fs::file_size(path, error);
  if (error) return invalid("unreadable", "Could not determine the size of build-info.json.");
  if (size > (1u << 20)) return invalid("too-large", "build-info.json exceeds the 1 MiB package manifest limit.");

  std::ifstream input(path, std::ios::binary);
  if (!input) return invalid("unreadable", "Could not open build-info.json.");
  // Read at most the observed size and one extra byte to detect changes without unbounded parsing.
  std::string bytes(static_cast<std::size_t>(size) + 1, '\0');
  input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  if (input.bad() || input.gcount() != static_cast<std::streamsize>(size) || !input.eof())
    return invalid("unreadable", "Could not read build-info.json consistently.");
  bytes.resize(static_cast<std::size_t>(size));
  if (bytes.find('\0') != std::string::npos)
    return invalid("invalid-json", "build-info.json contains an unexpected NUL byte.");

  auto document = Json::parse(bytes, nullptr, false);
  if (document.is_discarded()) return invalid("invalid-json", "build-info.json contains invalid JSON.");
  if (!document.is_object()) return invalid("invalid-root", "build-info.json must contain a JSON object.");
  for (const auto* key : packageMetadataFields) {
    const auto value = document.find(key);
    if (value != document.end() && (!value->is_string() || value->get_ref<const std::string&>().size() > 256))
      return invalid("invalid-field", std::string("build-info.json has an invalid ") + key + " field.");
  }
  const auto inventory = document.find("runtime_sha256");
  if (inventory != document.end() && !inventory->is_object())
    return invalid("invalid-field", "build-info.json has an invalid runtime_sha256 field.");

  component["packageManifest"] = {{"status", "loaded"}};
  return document;
}

Json packageBuild(const Json& source) {
  if (!source.is_object()) return nullptr;
  Json metadata = Json::object();
  for (const auto* key : packageMetadataFields) {
    const auto value = source.find(key);
    if (value != source.end()) metadata[key] = *value;
  }
  return metadata.empty() ? Json(nullptr) : metadata;
}

Json packageBuildMismatches(const Json& package, const Json& build) {
  constexpr std::array fields{
      std::pair{"source_commit", "revision"}, std::pair{"configuration", "configuration"}};
  auto mismatches = Json::array();
  for (const auto& [packageKey, buildKey] : fields) {
    const auto expected = package.find(packageKey);
    if (expected == package.end()) continue;
    const auto actual = build.find(buildKey);
    if (actual == build.end() || *actual != *expected) mismatches.push_back(packageKey);
  }
  return mismatches;
}

std::string_view packageSha256(const Json& value) {
  const auto* hash = value.get_ptr<const std::string*>();
  if (!hash || hash->size() != 64 || !std::ranges::all_of(*hash, [](unsigned char digit) {
        return std::isxdigit(digit) != 0;
      })) return {};
  return *hash;
}

bool matchesPackageSha256(std::string_view expected, std::string_view actual) {
  return !expected.empty() && std::ranges::equal(expected, actual, [](unsigned char expectedDigit, char actualDigit) {
    return std::tolower(expectedDigit) == actualDigit;
  });
}

bool checkPackageExecutable(Json& component, const Json& package, const char* canonicalName,
                            const std::string& actualHash) {
  auto& evidence = component["executableInventory"];
  evidence = {{"status", "not-listed"}, {"expectedSha256", nullptr}, {"actualSha256", actualHash}};
  const auto hashes = package.find("runtime_sha256");
  if (hashes == package.end() || !hashes->is_object()) return true;
  const auto expected = hashes->find(canonicalName);
  if (expected == hashes->end()) return true;

  const auto hash = packageSha256(*expected);
  if (!hash.empty()) evidence["expectedSha256"] = *expected;
  if (matchesPackageSha256(hash, actualHash)) {
    evidence["status"] = "matched";
    return true;
  }

  evidence["status"] = "mismatched";
  component["error"] = {{"stage", "package-executable"},
      {"message", std::string(canonicalName) + (hash.empty() ? " has an invalid SHA-256 entry in build-info.json."
                                                            : " differs from the SHA-256 in build-info.json.")},
      {"action", "Reinstall or extract the complete matching dataset package into a fresh folder."}};
  return false;
}

std::string packagePathKey(std::string path) {
#ifdef _WIN32
  std::ranges::transform(path, path.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
#endif
  return path;
}

Json captureRuntimeDllInventory(const fs::path& directory, const Json& package) {
  std::vector<std::string> missing, changed;
  bool listed = false;
  const auto manifest = package.find("runtime_sha256");
  if (manifest != package.end() && manifest->is_object()) {
    std::unordered_map<std::string, fs::directory_entry> files;
    for (const auto& file : fs::directory_iterator(directory)) {
      auto key = packagePathKey(portablePath(file.path().filename()));
      if (key.ends_with(".dll")) files.emplace(std::move(key), file);
    }
    for (const auto& [name, digest] : manifest->items()) {
      const auto key = packagePathKey(name);
      if (!key.ends_with(".dll") || key.find_first_of("/\\:") != std::string::npos ||
          key.find('\0') != std::string::npos) continue;
      listed = true;
      const auto installed = files.find(key);
      if (installed == files.end()) {
        missing.push_back(name);
        continue;
      }

      // Hash only actual top-level entries, with no path traversal or symbolic-link resolution.
      const auto expected = packageSha256(digest);
      std::error_code error;
      if (!expected.empty() && fs::is_regular_file(installed->second.symlink_status(error)) && !error) {
        try {
          if (matchesPackageSha256(expected, util::FingerprintFileContent(installed->second.path()).digest)) continue;
        } catch (const std::exception&) {
          // An unreadable DLL cannot be verified against its packaged contents.
        }
      }
      changed.push_back(name);
    }
  }
  return {{"scope", listed ? "packaged-runtime-dll-inventory" : "not-listed"},
          {"missing", std::move(missing)}, {"changed", std::move(changed)}};
}

bool hasUnexpectedVulkanLoader(const fs::path& directory, const Json& package) {
  const auto portableLoader = package.find("portable_vulkan_loader");
  return portableLoader != package.end() && portableLoader->is_boolean() &&
         !portableLoader->get<bool>() &&
         fs::exists(fs::symlink_status(directory / "vulkan-1.dll"));
}

Json captureShaderInventory(const Json& shaders, const Json& package) {
  // The capture worker uses 1x Deferred raster and records its G-buffer through the scene data compute pass.
  constexpr std::array required{
      "spv_shaders/depth_prepass.vert.spv", "spv_shaders/depth_prepass.frag.spv",
      "spv_shaders/gbuffer.vert.spv", "spv_shaders/gbuffer.frag.spv",
      "spv_shaders/deferred_directional.vert.spv", "spv_shaders/scene_data_capture.comp.spv"};
  constexpr std::array directionalVariants{
      "spv_shaders/deferred_directional.frag.spv", "spv_shaders/deferred_directional_no_ddgi.frag.spv"};
  std::unordered_map<std::string, std::string_view> installed;
  for (const auto& shader : shaders) {
    installed.emplace(packagePathKey(shader.at("path").get<std::string>()),
                      shader.at("sha256").get_ref<const std::string&>());
  }

  std::vector<std::string> missing, changed;
  for (const auto* path : required) {
    if (!installed.contains(path)) missing.emplace_back(path);
  }
  // The renderer selects a lighting variant according to whether the DDGI descriptor layout is active.
  if (std::ranges::none_of(directionalVariants, [&](const char* path) { return installed.contains(path); }))
    missing.insert(missing.end(), directionalVariants.begin(), directionalVariants.end());

  std::size_t packagedShaders = 0;
  const auto manifest = package.find("runtime_sha256");
  if (manifest != package.end() && manifest->is_object()) {
    for (const auto& [path, digest] : manifest->items()) {
      const auto key = packagePathKey(path);
      if (!key.starts_with("spv_shaders/") || !key.ends_with(".spv")) continue;
      ++packagedShaders;
      const auto found = installed.find(key);
      if (found == installed.end()) {
        missing.push_back(key);
      } else if (!digest.is_string() || found->second != digest.get_ref<const std::string&>()) {
        changed.push_back(key);
      }
    }
  }
  std::ranges::sort(missing);
  missing.erase(std::ranges::unique(missing).begin(), missing.end());
  return {{"scope", packagedShaders ? "packaged-shader-inventory" : "core-sensor-shaders"},
          {"missing", std::move(missing)}, {"changed", std::move(changed)}};
}

template <typename Body>
auto checked(Body body) {
  try {
    return body();
  } catch (const CaptureError&) {
    throw;
  } catch (const Json::exception& error) {
    throw CaptureError(ErrorCode::InvalidResult, error.what());
  } catch (const std::system_error& error) {
    throw CaptureError(ErrorCode::Io, error.what());
  } catch (const std::runtime_error& error) {
    throw CaptureError(ErrorCode::Io, error.what());
  }
}

} // namespace

int detail::diagnoseCapture(const fs::path& reportPath, const fs::path& recipePath,
                            const fs::path& datasetOutput, const Options& options, CaptureBuildIdentity build) {
  fs::path destination;
  try {
    destination = diagnosticTarget(reportPath);
    if (fs::exists(fs::symlink_status(destination)))
      throw CaptureError(ErrorCode::Conflict, "diagnostic report already exists; choose a fresh --output file");
  } catch (const CaptureError&) {
    throw;
  } catch (const std::exception& error) {
    throw CaptureError(ErrorCode::Io, "Choose a report filename in an existing writable directory: " + safeDiagnostic(error.what()));
  }

  Json report{{"schema", "container.capture-diagnostics"}, {"version", 1}, {"ok", false},
      {"captureApp", {{"name", "ContainerCapture"}, {"apiVersion", protocolVersion}}},
      {"renderer", {{"status", "unavailable"}}}, {"device", nullptr},
      {"backends", {{"vulkanOffscreen", {{"enabled", false}, {"scope", "not-tested"}}},
                    {"deferredRaster", {{"supported", false}}}}},
      {"recipe", {{"supportedSchema", "container.sensor-capture-recipe"}, {"supportedVersion", 1},
                  {"status", "not-requested"}}}, {"output", {{"status", "not-requested"}}}};

  auto& captureApp = report["captureApp"];
  const auto& buildIdentity = captureApp["buildIdentity"] = {{"revision", build.revision},
                                                             {"configuration", build.configuration}};
  bool captureChecksPassed = false;
  try {
    const auto executable = runningExecutable();
    const auto hash = util::FingerprintFileContent(executable);
    captureApp["build"] = {{"sha256", hash.digest}, {"byteSize", hash.byteSize}};
    if (const auto packageDocument = readPackageBuildDocument(executable, captureApp)) {
      captureChecksPassed = checkPackageExecutable(captureApp, *packageDocument, "ContainerCapture.exe", hash.digest);
      if (const auto package = packageBuild(*packageDocument); !package.is_null()) {
        captureApp["package"] = package;
        if (auto fields = packageBuildMismatches(package, buildIdentity); captureChecksPassed && !fields.empty()) {
          captureApp["error"] = {{"stage", "package-build"}, {"mismatchedFields", std::move(fields)},
              {"message", "The embedded capture CLI build metadata differs from build-info.json."},
              {"action", "Reinstall or extract the complete matching dataset package into a fresh folder."}};
          captureChecksPassed = false;
        }
      }
    }
  } catch (const std::exception& error) {
    captureApp["buildError"] = safeDiagnostic(error.what());
  }

  if (!recipePath.empty()) {
    auto& receipt = report["recipe"];
    try {
      const Recipe recipe(recipePath);
      receipt.update({{"status", "valid"}, {"sampleCount", recipe.sampleCount()}});
    } catch (const std::exception& error) {
      receipt.update({{"status", "invalid"}, {"message", safeDiagnostic(error.what())},
                      {"action", "Check the v1 recipe, class sidecars, and source asset paths against the dataset example."}});
    }
  }

  if (!datasetOutput.empty()) {
    auto& output = report["output"];
    try {
      auto requested = fs::absolute(datasetOutput);
      if (!requested.has_filename() && requested.has_relative_path()) requested = requested.parent_path();
      const auto target = diagnosticTarget(requested);
      if (sameDiagnosticPath(target, destination) || fs::exists(fs::symlink_status(target)))
        throw CaptureError(ErrorCode::Conflict, "A new batch needs a fresh directory distinct from the report file");
      const StagingDirectory probe(target.parent_path());
      util::writeFileAtomically(probe.path() / "write-check.txt", "ContainerCapture dataset output diagnostic\n",
                                util::AtomicFilePublication::CreateNew);
      output.update({{"status", "writable"}, {"checked", "create-directory-and-publish-file-in-parent"}});
    } catch (const std::exception& error) {
      output.update({{"status", "unwritable"}, {"message", safeDiagnostic(error.what())},
                     {"action", "Choose a fresh dataset directory under an existing writable parent."}});
    }
  }

  auto& renderer = report["renderer"];
  const auto checkRenderer = [&] {
    const auto executable = findRenderer(options);
    renderer["status"] = "probe-failed";
    const auto packageDocument = readPackageBuildDocument(executable, renderer);
    if (!packageDocument) {
      const auto hash = util::FingerprintFileContent(executable);
      renderer["executable"] = {{"sha256", hash.digest}, {"byteSize", hash.byteSize}};
      renderer["status"] = "invalid-package-manifest";
      return;
    }
    const auto identity = rendererIdentity(executable);
    const auto& shaders = identity.at("shaderFiles");
    renderer["executable"] = identity.at("executable");
    renderer["compiledShaderCount"] = shaders.size();
    const auto package = packageBuild(*packageDocument);
    if (!package.is_null()) renderer["package"] = package;
    const auto inventory = captureShaderInventory(shaders, *packageDocument);
    const bool missingShaders = !inventory.at("missing").empty();
    const bool changedShaders = !inventory.at("changed").empty();
    renderer["shaderInventory"] = inventory;
    auto runtimeDlls = captureRuntimeDllInventory(executable.parent_path(), *packageDocument);
    const bool missingRuntimeDlls = !runtimeDlls.at("missing").empty();
    const bool changedRuntimeDlls = !runtimeDlls.at("changed").empty();
    renderer["runtimeDllInventory"] = std::move(runtimeDlls);
    const auto& rendererHash = identity.at("executable").at("sha256").get_ref<const std::string&>();
    if (!checkPackageExecutable(renderer, *packageDocument, "VulkanSceneRenderer.exe", rendererHash)) {
      renderer["status"] = "mismatched-executable";
    } else if (missingRuntimeDlls || changedRuntimeDlls) {
      renderer.update({{"status", missingRuntimeDlls ? "missing-runtime-dlls" : "invalid-runtime-dlls"},
          {"error", {{"stage", "package-runtime-dlls"},
                     {"message", "Packaged runtime DLLs are missing or could not be verified against build-info.json. See runtimeDllInventory."},
                     {"action", "Reinstall or extract the complete matching dataset package into a fresh folder."}}}});
    } else if (hasUnexpectedVulkanLoader(executable.parent_path(), *packageDocument)) {
      renderer["runtimeDllInventory"]["unexpected"] = {"vulkan-1.dll"};
      renderer.update({{"status", "unexpected-vulkan-loader"},
          {"error", {{"stage", "package-loader-layout"},
                     {"message", "This system-loader package contains an app-local vulkan-1.dll."},
                     {"action", "Reinstall or extract the complete system-loader package into a fresh folder."}}}});
    } else {
      const StagingDirectory staging(fs::canonical(fs::temp_directory_path()));
      const auto probe = probeDatasetRuntime(executable, staging.path());
      renderer["build"] = probe.at("build");
      report["device"] = probe.at("device");
      report["backends"] = probe.at("backends");
      if (!probe.at("ok").get<bool>()) {
        const auto& error = probe.at("error");
        const auto stage = error.value("stage", "");
        if (stage == "vulkan-loader") renderer["status"] = "unsupported-loader";
        else if (stage == "vulkan-device") renderer["status"] = "unsupported-device";
        renderer["error"] = error;
      } else if (missingShaders || changedShaders) {
        renderer.update({{"status", missingShaders ? "missing-shaders" : "invalid-shaders"},
            {"error", {{"stage", "compiled-shaders"},
                       {"message", "Compiled capture shaders are missing or differ from the package inventory. See shaderInventory."},
                       {"action", "Restore the spv_shaders directory from the matching dataset package."}}}});
      } else if (auto fields = packageBuildMismatches(package, probe.at("build")); !fields.empty()) {
        renderer.update({{"status", "mismatched-build"},
            {"error", {{"stage", "package-build"}, {"mismatchedFields", std::move(fields)},
                       {"message", "The embedded renderer build metadata differs from build-info.json."},
                       {"action", "Reinstall or extract the complete matching dataset package into a fresh folder."}}}});
      } else {
        renderer["status"] = "ready";
      }
    }
  };
  try {
    checkRenderer();
  } catch (const RendererStartupError& error) {
    renderer["status"] = "startup-failed";
    renderer["error"] = {{"stage", "renderer-startup"}, {"message", error.what()}, {"exitStatus", error.exitStatus},
        {"action", "Restore the complete matching Windows x64 package. Check the Microsoft Visual C++ x64 Redistributable and the Vulkan 1.4 loader prerequisites."}};
  } catch (const std::exception& error) {
    renderer["error"] = {{"message", safeDiagnostic(error.what())},
                         {"action", "Use the matching VulkanSceneRenderer from the complete dataset capture package."}};
  }

  const bool ok = captureChecksPassed && renderer["status"] == "ready" && report["recipe"]["status"] != "invalid" &&
                  report["output"]["status"] != "unwritable";
  report["ok"] = ok;
  try {
    util::writeFileAtomically(destination, report.dump(2, ' ', false, Json::error_handler_t::replace) + '\n',
                              util::AtomicFilePublication::CreateNew);
  } catch (const std::exception& error) {
    throw CaptureError(ErrorCode::Io, "Cannot write the diagnostic report. Choose a new filename in a writable directory: " +
                       safeDiagnostic(error.what()));
  }
  return ok ? 0 : 1;
}

std::string_view errorCodeName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::IncompatibleVersion: return "incompatible-version";
    case ErrorCode::InvalidRecipe: return "invalid-recipe";
    case ErrorCode::UnavailableRuntime: return "unavailable-runtime";
    case ErrorCode::Conflict: return "conflict";
    case ErrorCode::Io: return "io";
    case ErrorCode::RendererFailure: return "renderer-failure";
    case ErrorCode::InvalidResult: return "invalid-result";
  }
  return "unknown";
}

std::string validateRecipe(const fs::path& path, const Options& options) {
  return checked([&] {
    checkVersion(options);
    const Recipe recipe(path);
    return manifestFor(recipe, findRenderer(options), options.headless).dump();
  });
}

int runBatch(const fs::path& recipePath, const fs::path& output, const Options& options, RunMode mode,
             std::stop_token stop, const ProgressCallback& progress) {
  return checked([&] {
    checkVersion(options);
    const Recipe recipe(recipePath);
    const auto renderer = findRenderer(options);
    auto manifest = manifestFor(recipe, renderer, options.headless);
    const auto identity = manifest.at("renderer");
    const auto total = recipe.sampleCount();
    BatchState batch(output, std::move(manifest), mode == RunMode::New);
    std::string id;
    fs::path log;
    try {
      batch.reconcile(recipe);
      if (batch.progress()["state"] == "complete") {
        notify(batch, total, progress);
        return 0;
      }
      if (batch.progress()["state"] != "running") batch.start();
      notify(batch, total, progress);
      for (auto index = batch.progress()["completed"].get<uint32_t>(); index < total; ++index) {
        if (stop.stop_requested() || batch.cancelRequested()) {
          batch.finish("cancelled");
          notify(batch, total, progress);
          return 130;
        }
        id = recipe.sampleId(index);
        batch.startSample(id);
        notify(batch, total, progress);
        log = batch.prepareLog(id);
        if (detail::rendererIdentity(renderer) != identity)
          throw CaptureError(ErrorCode::UnavailableRuntime, "renderer executable or shaders changed during capture");
        const StagingDirectory stage(batch.root());
        const auto receipt = detail::stageSample(recipe.sample(id), renderer, stage.path(), identity["executable"],
                                                log, options.headless, options.validation);
        if (detail::rendererIdentity(renderer) != identity)
          throw CaptureError(ErrorCode::UnavailableRuntime, "renderer executable or shaders changed during capture");
        batch.publishSample(stage.path() / "dataset", id, receipt);
        batch.commitSample(receipt);
        id.clear();
        log.clear();
        notify(batch, total, progress);
      }
      batch.finish("complete", nullptr, stop);
    } catch (const std::exception& error) {
      const auto failure = std::current_exception();
      if (batch.progress()["state"] == "running") {
        try {
          batch.finish("failed", Json{{"sampleId", id.empty() ? Json() : Json(id)},
              {"message", safeDiagnostic(error.what())},
              {"log", log.empty() ? Json() : Json(portablePath(log.lexically_relative(batch.root())))}});
        } catch (const std::exception& checkpointError) {
          throw CaptureError(ErrorCode::Io, std::string(error.what()) +
                             "; could not write batch diagnostics: " + checkpointError.what());
        }
        try { notify(batch, total, progress); } catch (...) { /* Preserve the original failure. */ }
      }
      std::rethrow_exception(failure);
    }
    notify(batch, total, progress);
    return batch.progress()["state"] == "cancelled" ? 130 : 0;
  });
}

std::string inspectBatch(const fs::path& output, bool includeSamples) {
  return checked([&] {
    auto [manifest, progress] = detail::readBatch(output);
    const bool requested = detail::cancellationPending(output, progress);
    progress.erase("runToken");
    Json report = {{"batch", {{"sampleCount", manifest["sampleCount"]}, {"sourceCount", manifest["sources"].size()},
        {"recipe", manifest["recipe"]}, {"renderer", manifest["renderer"]["executable"]},
        {"captureTarget", manifest.value("captureTarget", "window")}}},
        {"progress", progress}, {"cancelRequested", requested}};
    if (includeSamples) {
      const auto completed = progress["completed"].get<uint32_t>();
      const auto state = progress["state"].get<std::string>();
      const auto failed = progress["diagnostic"].is_object() ? progress["diagnostic"]["sampleId"] : Json();
      auto rows = Json::array();
      uint32_t ordinal = 0;
      for (const auto& source : manifest["sources"]) {
        const auto prefix = source["id"].get<std::string>() + ':';
        const auto count = source["sampleCount"].get<uint32_t>();
        for (uint32_t index = 0; index < count; ++index, ++ordinal) {
          const auto id = prefix + std::to_string(index);
          const auto sampleState = ordinal < completed ? "complete" : progress["current"] == id ? state :
              state == "failed" && failed == id ? "failed" : "pending";
          rows.push_back({{"id", id}, {"state", sampleState}, {"split", source["split"]},
              {"path", portablePath(detail::samplePath(output, id).lexically_relative(output))},
              {"log", portablePath(detail::logPath(output, id).lexically_relative(output))}});
        }
      }
      report["samples"] = std::move(rows);
    }
    return report.dump();
  });
}

std::string readSample(const fs::path& output, std::string_view sampleId) {
  return checked([&] {
    const auto [manifest, progress] = detail::readBatch(output);
    const auto directory = detail::samplePath(output, sampleId);
    const auto separator = sampleId.find(':');
    const auto suffix = sampleId.substr(separator + 1);
    uint32_t index = 0;
    const auto result = std::from_chars(suffix.data(), suffix.data() + suffix.size(), index);
    if (separator == std::string_view::npos || result.ec != std::errc{} || result.ptr != suffix.data() + suffix.size())
      throw CaptureError(ErrorCode::InvalidResult, "invalid sample ID");
    const auto sourceId = sampleId.substr(0, separator);
    uint32_t ordinal = 0;
    for (const auto& source : manifest["sources"]) {
      const auto count = source["sampleCount"].get<uint32_t>();
      if (source["id"].get_ref<const std::string&>() == sourceId && index < count &&
          ordinal + index < progress["completed"].get<uint32_t>()) {
        if (fs::canonical(directory) != fs::canonical(output) / detail::samplePath({}, sampleId))
          throw CaptureError(ErrorCode::InvalidResult, "sample directory escapes the batch directory");
        const auto receipt = detail::readRecordedSample(directory);
        if (receipt.value("sampleId", "") != sampleId || receipt.value("recipe", Json()) != manifest["recipe"])
          throw CaptureError(ErrorCode::InvalidResult, "published sample receipt differs from the batch");
        return receipt.dump();
      }
      ordinal += count;
    }
    throw CaptureError(ErrorCode::InvalidResult, "sample is not committed in this batch: " + std::string(sampleId));
  });
}

bool cancelBatch(const fs::path& output) {
  return checked([&] { return detail::requestCancel(output); });
}

} // namespace container::capture
