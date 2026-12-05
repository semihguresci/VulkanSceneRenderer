#pragma once

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

namespace container::capture::detail {

class Recipe;
class BatchLock;

[[nodiscard]] std::filesystem::path samplePath(const std::filesystem::path& root, std::string_view id);
[[nodiscard]] std::filesystem::path logPath(const std::filesystem::path& root, std::string_view id);
[[nodiscard]] std::pair<nlohmann::json, nlohmann::json> readBatch(const std::filesystem::path& output);
[[nodiscard]] bool requestCancel(const std::filesystem::path& output);
[[nodiscard]] bool cancellationPending(const std::filesystem::path& output, const nlohmann::json& progress);

// Owns the exclusive writer lease from initialization through the terminal checkpoint.
class BatchState {
 public:
  BatchState(const std::filesystem::path& output, nlohmann::json manifest, bool create);
  ~BatchState();
  BatchState(const BatchState&) = delete;
  BatchState& operator=(const BatchState&) = delete;

  [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
  [[nodiscard]] const nlohmann::json& progress() const noexcept { return progress_; }

  void reconcile(const Recipe& recipe);
  void start();
  void startSample(std::string_view id);
  [[nodiscard]] std::filesystem::path prepareLog(std::string_view id);
  void publishSample(const std::filesystem::path& staging, std::string_view id, const nlohmann::json& receipt);
  void commitSample(const nlohmann::json& receipt);
  void finish(std::string_view state, nlohmann::json diagnostic = nullptr, std::stop_token stop = {});
  [[nodiscard]] bool cancelRequested() const;

 private:
  void startWithControlLock();
  void advance(const nlohmann::json& changes);
  [[nodiscard]] std::size_t publishedCount() const;
  [[nodiscard]] const nlohmann::json& receiptBuild(const nlohmann::json& receipt) const;

  std::filesystem::path root_;
  nlohmann::json manifest_;
  std::map<std::string, std::pair<std::size_t, std::size_t>, std::less<>> ranges_;
  nlohmann::json progress_;
  std::unique_ptr<BatchLock> writer_;
};

} // namespace container::capture::detail
