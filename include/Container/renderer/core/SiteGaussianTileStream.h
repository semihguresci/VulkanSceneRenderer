#pragma once

#include "Container/renderer/effects/GaussianSplatPass.h"
#include "Container/scene/GaussianTileScheduler.h"
#include "Container/utility/GaussianTileManifest.h"

#include <glm/vec2.hpp>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>

namespace container::renderer {

struct SiteGaussianTileLayer {
  std::string key;
  std::shared_ptr<const util::GaussianTileManifest> manifest;
  glm::dmat4 projectFromRebasedSource{1.0};
  glm::dvec3 sourceOrigin{};
  bool visible{};
  std::shared_ptr<const NeuralCaptureGpuExclusionRegions> exclusions;
};

struct SiteGaussianTileView {
  glm::dmat4 viewFromWorld{1.0};
  glm::dmat4 projection{1.0};
  glm::uvec2 extent{};
  bool rasterAvailable{};
  scene::GaussianTileMemory memory{};
};

class SiteGaussianTileStream {
 public:
  SiteGaussianTileStream();
  ~SiteGaussianTileStream();
  SiteGaussianTileStream(const SiteGaussianTileStream&) = delete;
  SiteGaussianTileStream& operator=(const SiteGaussianTileStream&) = delete;

  void update(std::span<const SiteGaussianTileLayer>, const SiteGaussianTileView&, GaussianSplatPass*);
  void retryFailed(std::string_view key);
  [[nodiscard]] std::span<const GaussianSplatLayerDraw> draws() const noexcept;
  [[nodiscard]] bool hasCoverage(std::string_view key) const;
  [[nodiscard]] std::string status(std::string_view key) const;
  [[nodiscard]] nlohmann::json telemetry(std::string_view key) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::renderer
