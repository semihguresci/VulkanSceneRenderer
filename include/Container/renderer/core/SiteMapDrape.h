#pragma once

#include <Container/utility/SiteReferenceFrame.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <vector>

namespace container::geometry {
struct Vertex;
namespace dotbim {
struct MaterialTextureAsset;
struct Model;
}
}

namespace container::util {
struct SiteMapLayerSettings;
struct SiteMapImage;
struct SiteMapVector;
}

namespace container::renderer {

struct SiteMapAtlas {
  // West, south, east, north pixel edges in site metres.
  std::array<double, 4> boundsMetres{};
  uint32_t width{}, height{};
  // Straight-alpha sRGB pixels, north row first.
  std::vector<uint8_t> rgba;
};

struct SiteMapDrapeInput {
  const util::SiteMapLayerSettings& settings;
  const util::SiteMapImage* image{};
  const util::SiteMapVector* vector{};
};

class SiteMapRasterBudgetExceeded final : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

// Layers run back to front. Preserve the source-aligned grid when it fits,
// then increase display spacing as needed to cover the full extent.
[[nodiscard]] SiteMapAtlas ComposeSiteMapAtlas(std::span<const SiteMapDrapeInput> layers,
    std::optional<std::array<double, 4>> terrainBoundsMetres, std::stop_token stop = {});

struct SiteMapTerrainDrape {
  const util::SiteFrame& frame;
  const SiteMapAtlas& atlas;
  std::array<std::optional<uint32_t>, 2> materials{};
  // Opaque sRGB RGBA8, north row first. Ground is slot 0 and surface is slot 1.
  std::array<std::vector<std::byte>, 2> pixels{};
};

[[nodiscard]] const geometry::dotbim::MaterialTextureAsset& SiteMapTerrainAnchorTexture(util::SiteTerrainRole role);

// Program terrain UVs on the original surface vertices. Its authored LODs
// index the same vertices, keeping the orthophoto independent of terrain detail.
[[nodiscard]] uint32_t ApplySiteMapTerrainDrape(geometry::dotbim::Model& model,
    std::span<geometry::Vertex> vertices, SiteMapTerrainDrape& drape,
    util::SiteTerrainRole role, std::array<float, 3> baseColor, std::stop_token stop);

} // namespace container::renderer
