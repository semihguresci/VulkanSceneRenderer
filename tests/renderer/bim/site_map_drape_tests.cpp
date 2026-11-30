#include "Container/geometry/DotBimLoader.h"
#include "Container/renderer/core/SiteMapDrape.h"
#include "Container/utility/SiteMapData.h"

#include <gtest/gtest.h>
#include <stb_image.h>

#include <cstddef>
#include <stdexcept>

namespace container::renderer {
namespace {

using Rgba = std::array<uint8_t, 4>;

util::SiteMapImage SolidImage(uint32_t width, uint32_t height, Rgba color) {
  util::SiteMapImage image{.width = width, .height = height,
      .pixelCenterTransform = {0.5, 1.0, 0.0, height - 0.5, 0.0, -1.0},
      .bounds = {0.0, 0.0, static_cast<double>(width), static_cast<double>(height)}};
  image.rgba.resize(size_t(width) * height * 4);
  for (size_t byte = 0; byte < image.rgba.size(); ++byte)
    image.rgba[byte] = std::byte(color[byte % 4]);
  return image;
}

Rgba PixelAt(const SiteMapAtlas& atlas, double east, double north) {
  const auto [west, south, right, top] = atlas.boundsMetres;
  const size_t column = static_cast<size_t>((east - west) * atlas.width / (right - west));
  const size_t row = static_cast<size_t>((top - north) * atlas.height / (top - south));
  const size_t offset = (row * atlas.width + column) * 4;
  return {atlas.rgba.at(offset), atlas.rgba.at(offset + 1), atlas.rgba.at(offset + 2), atlas.rgba.at(offset + 3)};
}

TEST(SiteMapDrape, PreservesNorthFirstPixelsAndCompositesTransparentNoData) {
  constexpr Rgba blue{0, 0, 255, 255};
  constexpr Rgba red{255, 0, 0, 255};
  constexpr Rgba green{0, 255, 0, 255};
  const auto base = SolidImage(2, 2, blue);
  auto top = SolidImage(2, 2, red);
  top.rgba[3] = std::byte{0};
  top.rgba[8] = std::byte{0};
  top.rgba[9] = std::byte{255};
  const util::SiteMapLayerSettings full, half{.opacity = 0.5};
  const std::array layers{SiteMapDrapeInput{full, &base}, SiteMapDrapeInput{half, &top}};
  const auto atlas = ComposeSiteMapAtlas(layers, std::array{-1.0, -1.0, 3.0, 3.0});
  EXPECT_EQ(atlas.width, 4u);
  EXPECT_EQ(atlas.height, 4u);
  EXPECT_EQ(PixelAt(atlas, 0.5, 1.5), blue);
  EXPECT_EQ(PixelAt(atlas, 1.5, 1.5), (Rgba{188, 0, 188, 255}));
  EXPECT_EQ(PixelAt(atlas, 0.5, 0.5), (Rgba{0, 188, 188, 255}));
  EXPECT_EQ(PixelAt(atlas, 2.5, 1.5), (Rgba{0, 0, 0, 0}));

  const std::array topOnly{SiteMapDrapeInput{full, &top}};
  const auto byItself = ComposeSiteMapAtlas(topOnly, std::nullopt);
  EXPECT_EQ(PixelAt(byItself, 0.5, 1.5), (Rgba{0, 0, 0, 0}));
  EXPECT_EQ(PixelAt(byItself, 0.5, 0.5), green);
}

TEST(SiteMapDrape, PaintsPolygonHolesAndEdgesInLayerOrder) {
  constexpr Rgba blue{0, 0, 255, 255};
  const auto image = SolidImage(16, 16, blue);
  util::SiteMapPart part{.kind = util::SiteMapGeometryKind::Polygon,
      .paths = {{{1, 1}, {15, 1}, {15, 15}, {1, 15}, {1, 1}},
                {{7, 7}, {13, 7}, {13, 13}, {7, 13}, {7, 7}}}};
  const util::SiteMapVector vector{.features = {{.parts = {part}}}, .bounds = util::SiteMapBounds{1, 1, 15, 15}};
  const util::SiteMapLayerSettings imagery, style{.color = {0, 255, 0}};
  const std::array layers{SiteMapDrapeInput{imagery, &image}, SiteMapDrapeInput{style, nullptr, &vector}};
  const auto atlas = ComposeSiteMapAtlas(layers, std::nullopt);
  EXPECT_GE(atlas.width, 512u);
  EXPECT_EQ(PixelAt(atlas, 1.005, 4.5), (Rgba{0, 255, 0, 255}));
  EXPECT_EQ(PixelAt(atlas, 0.5, 4.5), blue);
  EXPECT_EQ(PixelAt(atlas, 9.5, 9.5), blue);
  const auto fill = PixelAt(atlas, 4.5, 4.5);
  EXPECT_GT(fill[1], 0);
  EXPECT_GT(fill[2], 0);
  EXPECT_EQ(fill[3], 255);

  const std::array reordered{layers[1], layers[0]};
  EXPECT_EQ(PixelAt(ComposeSiteMapAtlas(reordered, std::nullopt), 4.5, 4.5), blue);
}

TEST(SiteMapDrape, SupportsFullWidthRasterWithoutReducingNativeResolution) {
  constexpr auto edge = util::kMaxSiteMapImageEdge;
  const auto image = SolidImage(edge, 1, Rgba{255, 255, 255, 255});
  const util::SiteMapLayerSettings settings;
  const std::array layers{SiteMapDrapeInput{settings, &image}};
  const auto atlas = ComposeSiteMapAtlas(layers, std::nullopt);
  EXPECT_EQ(atlas.width, edge);
  EXPECT_EQ(atlas.height, 1u);
  EXPECT_EQ(PixelAt(atlas, edge - 0.5, 0.5), (Rgba{255, 255, 255, 255}));
  EXPECT_THROW((void)ComposeSiteMapAtlas(layers,
      std::array{-1.0, 0.0, static_cast<double>(edge), 1.0}), std::runtime_error);
}

TEST(SiteMapDrape, WarpsRotatedImageToNorthUp) {
  auto image = SolidImage(2, 2, Rgba{255, 0, 0, 255});
  image.pixelCenterTransform = {0.5, 0.0, 1.0, 0.5, 1.0, 0.0};
  image.rgba[0] = std::byte{0};
  image.rgba[2] = std::byte{255};
  const util::SiteMapLayerSettings settings;
  const std::array layers{SiteMapDrapeInput{settings, &image}};
  const auto atlas = ComposeSiteMapAtlas(layers, std::nullopt);
  EXPECT_EQ(PixelAt(atlas, 0.5, 0.5), (Rgba{0, 0, 255, 255}));
  EXPECT_EQ(PixelAt(atlas, 0.5, 1.5), (Rgba{255, 0, 0, 255}));
}

TEST(SiteMapDrape, TerrainUsesProjectedCoordinatesAndOpaqueRoleColorForMissingImagery) {
  const SiteMapAtlas atlas{.boundsMetres = {100, 200, 120, 220}, .width = 2, .height = 2,
      .rgba = {255, 0, 0, 255, 0, 0, 255, 0, 255, 0, 0, 128, 0, 0, 0, 0}};
  const util::SiteFrame frame{.horizontalReference = "EPSG:25832", .originMetres = {100, 200, 30},
      .projectXAngleDegrees = 90.0};
  SiteMapTerrainDrape drape{frame, atlas};
  geometry::dotbim::Model model;
  std::array<geometry::Vertex, 2> vertices{};
  vertices[0].position = {15, 100, 5};
  vertices[1].position = {5, 75, 15};
  constexpr std::array ground{0.0f, 1.0f, 0.0f}, surface{0.0f, 0.0f, 1.0f};
  const auto groundIndex = ApplySiteMapTerrainDrape(model, vertices, drape, util::SiteTerrainRole::Ground, ground, {});
  EXPECT_EQ(vertices[0].texCoord, glm::vec2(0.25f, 0.25f));
  EXPECT_EQ(vertices[1].texCoord, glm::vec2(0.75f, 0.75f));
  EXPECT_TRUE(drape.pixels[1].empty());
  EXPECT_EQ(ApplySiteMapTerrainDrape(model, vertices, drape, util::SiteTerrainRole::Ground, ground, {}), groundIndex);
  const auto surfaceIndex = ApplySiteMapTerrainDrape(model, vertices, drape, util::SiteTerrainRole::Surface, surface, {});
  ASSERT_NE(groundIndex, surfaceIndex);
  ASSERT_EQ(model.materials.size(), 2u);

  for (size_t slot = 0; slot < drape.pixels.size(); ++slot) {
    const auto& pixels = drape.pixels[slot];
    ASSERT_EQ(pixels.size(), atlas.rgba.size());
    EXPECT_EQ(pixels[0], std::byte{255});
    EXPECT_EQ(pixels[1], std::byte{0});
    EXPECT_EQ(pixels[2], std::byte{0});
    EXPECT_EQ(pixels[3], std::byte{255});
    EXPECT_EQ(pixels[4], std::byte{0});
    EXPECT_EQ(pixels[5], slot == 0 ? std::byte{255} : std::byte{0});
    EXPECT_EQ(pixels[6], slot == 1 ? std::byte{255} : std::byte{0});
    EXPECT_EQ(pixels[7], std::byte{255});
    EXPECT_EQ(pixels[8], std::byte{188});
    EXPECT_EQ(pixels[9], slot == 0 ? std::byte{187} : std::byte{0});
    EXPECT_EQ(pixels[10], slot == 1 ? std::byte{187} : std::byte{0});
    EXPECT_EQ(pixels[11], std::byte{255});
  }
}

TEST(SiteMapDrape, ReusesDistinctTinyRoleAnchorsAcrossTerrainMaterials) {
  const SiteMapAtlas atlas{.boundsMetres = {0, 0, 2, 1}, .width = 2, .height = 1,
      .rgba = {250, 30, 70, 255, 0, 0, 0, 0}};
  const util::SiteFrame frame{.horizontalReference = "EPSG:25832"};
  SiteMapTerrainDrape drape{frame, atlas};
  geometry::dotbim::Model model;
  const auto& ground = SiteMapTerrainAnchorTexture(util::SiteTerrainRole::Ground);
  const auto& surface = SiteMapTerrainAnchorTexture(util::SiteTerrainRole::Surface);
  EXPECT_NE(ground.name, surface.name);
  for (const auto role : {util::SiteTerrainRole::Ground, util::SiteTerrainRole::Surface}) {
    const auto index = ApplySiteMapTerrainDrape(model, {}, drape, role, {0, 1, 0}, {});
    const auto& anchor = SiteMapTerrainAnchorTexture(role);
    const auto& bound = model.materials[index].texturePaths.baseColor;
    EXPECT_EQ(&anchor, role == util::SiteTerrainRole::Ground ? &ground : &surface);
    EXPECT_EQ(bound.name, anchor.name);
    EXPECT_EQ(bound.encodedBytes, anchor.encodedBytes);
    EXPECT_EQ(bound.samplerIndex, anchor.samplerIndex);
    int width{}, height{}, channels{};
    EXPECT_TRUE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(anchor.encodedBytes.data()),
        static_cast<int>(anchor.encodedBytes.size()), &width, &height, &channels));
    EXPECT_EQ(width, 1);
    EXPECT_EQ(height, 1);
  }
}

} // namespace
} // namespace container::renderer
