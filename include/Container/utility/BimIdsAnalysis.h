#pragma once

#include "Container/utility/BimAnalysisJob.h"
#include "Container/utility/BimIdsReport.h"

#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace container::util::ids {

struct ModelRevision {
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  uint64_t assetId{};
  uint64_t geometryRevision{};
  uint64_t metadataRevision{};
  uint64_t transformRevision{};
  bool operator==(const ModelRevision&) const = default;
};

struct ValidationSource {
  ModelRevision model;
  std::filesystem::path idsPath;
  bool operator==(const ValidationSource&) const = default;
};

// Owner-thread review state. The file validator receives a separate immutable
// copy of both paths and the expected IFC fingerprint. An invalid or unsupported
// IDS document is still a successfully delivered report.
struct BimIdsAnalysis {
  using Job = BimAnalysisJob<ValidationSource, ValidationSource, ValidationRun>;

  [[nodiscard]] const auto& model() const { return model_; }
  [[nodiscard]] const auto& idsPath() const { return idsPath_; }
  [[nodiscard]] const auto& result() const { return result_; }
  [[nodiscard]] const auto& admitted() const { return admitted_; }
  [[nodiscard]] Job::RequestId lastRequestId() const { return job_.lastRequestId(); }
  [[nodiscard]] bool busy() const { return job_.busy(); }
  [[nodiscard]] bool stopping() const { return job_.stopping(); }
  [[nodiscard]] bool loadingModel() const { return loadingModel_; }
  [[nodiscard]] bool canRun() const { return model_ && !idsPath_.empty() && !loadingModel_ && !busy(); }

  std::optional<size_t> selected;
  std::string diagnostic;
  bool diagnosticIsError{};

  // Staging, including reselecting the same file, invalidates any old validation.
  void stage(std::filesystem::path path) {
    invalidate();
    idsPath_ = std::move(path);
  }

  // No replacement slot. Run stays disabled until the owner polls the old job.
  template <class Worker> void start(Worker worker) {
    if (!canRun())
      throw std::runtime_error("Load an IFC model and choose an IDS file to start validation.");
    const ValidationSource source{*model_, idsPath_};
    (void)job_.start(source, source, std::move(worker));
    clearReport();
    diagnostic = "Checking IFC information requirements…";
  }

  void cancel() {
    if (!busy() || stopping()) return;
    job_.cancel();
    cancelling_ = true;
    diagnostic = "Cancelling IDS validation…";
    diagnosticIsError = false;
  }

  // A project command can change the active model between frame polling and
  // the next review action. Recheck it without consuming a pending cancellation.
  bool refreshSource(const std::optional<ModelRevision>& model, bool loadingModel) {
    bool changed = loadingModel_ != loadingModel;
    loadingModel_ = loadingModel;
    if (model_ != model) {
      invalidate();
      model_ = model;
      changed = true;
    }
    return changed;
  }

  // Refresh the active model before consuming even an already-ready completion.
  // Return true when the editor needs to project a new state.
  bool poll(const std::optional<ModelRevision>& model, bool loadingModel, bool wait = false) {
    const bool changed = refreshSource(model, loadingModel);
    if (!busy()) return changed;
    std::optional<ValidationSource> current;
    if (model_ && !idsPath_.empty()) current.emplace(*model_, idsPath_);
    auto completion = job_.take(current, wait);
    if (!completion) return changed;
    if (auto* run = std::get_if<ValidationRun>(&completion->outcome)) {
      result_.emplace(std::move(*run));
      admitted_.emplace(std::move(completion->receipt));
      diagnostic.clear();
      diagnosticIsError = false;
    } else if (const auto* failure = std::get_if<std::exception_ptr>(&completion->outcome)) {
      try {
        std::rethrow_exception(*failure);
      } catch (const std::exception& error) {
        diagnostic = error.what();
      } catch (...) {
        diagnostic = "IDS validation failed.";
      }
      diagnosticIsError = true;
    } else if (cancelling_) {
      diagnostic = "IDS validation cancelled.";
      diagnosticIsError = false;
    }
    cancelling_ = false;
    return true;
  }

  void shutdown() {
    job_.shutdown();
    clearReport();
    model_.reset();
    idsPath_.clear();
  }

private:
  void clearReport() {
    result_.reset();
    admitted_.reset();
    selected.reset();
    diagnostic.clear();
    diagnosticIsError = false;
    cancelling_ = false;
  }

  void invalidate() {
    job_.cancel();
    clearReport();
  }

  Job job_;
  std::optional<ModelRevision> model_;
  std::filesystem::path idsPath_;
  bool loadingModel_{};
  bool cancelling_{};
  std::optional<ValidationRun> result_;
  std::optional<Job::Receipt> admitted_;
};

} // namespace container::util::ids
