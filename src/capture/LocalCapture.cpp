#include "Container/capture/LocalCapture.h"

#include "CaptureBatchState.h"
#include "CaptureRecipe.h"
#include "CaptureWorker.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <random>
#include <sstream>
#include <system_error>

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

fs::path peerRenderer() {
#ifdef _WIN32
  std::wstring name(32768, L'\0');
  const auto length = GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size()));
  if (length == 0 || length >= name.size()) return {};
  name.resize(length);
  return fs::path(name).parent_path() / "VulkanSceneRenderer.exe";
#else
  std::error_code error;
  const auto executable = fs::canonical("/proc/self/exe", error);
  if (error) return {};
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
    batch.reconcile(recipe);
    if (batch.progress()["state"] == "complete") {
      notify(batch, total, progress);
      return 0;
    }
    std::string id;
    fs::path log;
    batch.start();
    try {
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
      batch.finish("complete");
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
    return 0;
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
