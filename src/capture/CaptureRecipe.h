#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace container::capture::detail {

struct SamplePlan {
  std::filesystem::path assetPath;
  std::filesystem::path labelsPath;
  nlohmann::json receipt;
};

// Preflights the recipe and its source package once. Sample planning thereafter
// uses the verified inputs and does not reopen any source files.
class Recipe {
public:
  explicit Recipe(const std::filesystem::path& path);
  ~Recipe();
  Recipe(Recipe&&) noexcept;
  Recipe& operator=(Recipe&&) noexcept;

  nlohmann::json batchInputs() const;
  uint32_t sampleCount() const;
  std::string sampleId(uint32_t ordinal) const;
  SamplePlan sample(std::string_view sampleId) const;

private:
  struct Impl;
  std::unique_ptr<const Impl> impl_;
};

} // namespace container::capture::detail
