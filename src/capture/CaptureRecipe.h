#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace container::capture::detail {

struct SamplePlan {
  std::filesystem::path assetPath;
  std::filesystem::path labelsPath;
  nlohmann::json receipt;
};

struct RecipeDocuments {
  nlohmann::json recipe, taxonomy;
  std::vector<nlohmann::json> labels; // Document order, before samples are sorted by ID.
};

[[nodiscard]] std::string serializeRecipeDocument(const nlohmann::json& document);

// Preflights the recipe and its source package once. Sample planning thereafter
// uses the verified inputs and does not reopen any source files.
class Recipe {
public:
  explicit Recipe(const std::filesystem::path& path, RecipeDocuments* documents = nullptr);
  // Authoring documents can be checked before publishing paths or overwriting a recipe.
  // Sample plans from this overload carry a planned sidecar path. Stage its bytes first.
  Recipe(const std::filesystem::path& packageRoot, const nlohmann::json& document,
         const nlohmann::json& taxonomy, std::span<const nlohmann::json> labels);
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
