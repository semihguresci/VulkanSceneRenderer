#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace container::dataset {

struct RecipeDraft {
  std::filesystem::path path;
  nlohmann::json recipe, taxonomy;
  std::vector<nlohmann::json> labels; // One label document per recipe source.
  bool operator==(const RecipeDraft&) const = default;
};

struct RecipePreview {
  std::filesystem::path exr;
  std::string sampleId;
  // Keep the worker's temporary output alive through image decoding.
  std::shared_ptr<const void> lifetime;
};

[[nodiscard]] RecipeDraft createRecipeDraft(const std::filesystem::path& asset,
    const nlohmann::json& labelManifest, const nlohmann::json& camera);
[[nodiscard]] RecipeDraft loadRecipeDraft(const std::filesystem::path& path);
[[nodiscard]] RecipeDraft saveRecipeDraft(const RecipeDraft& draft, const std::filesystem::path& path);
[[nodiscard]] std::string validateRecipeDraft(const RecipeDraft& draft);
[[nodiscard]] RecipePreview previewRecipeDraft(const RecipeDraft& draft,
    const std::filesystem::path& renderer, uint32_t ordinal, bool validation = false);

} // namespace container::dataset
