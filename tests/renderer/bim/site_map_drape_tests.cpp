#include "Container/geometry/DotBimLoader.h"
#include "Container/renderer/core/SiteMapDrape.h"
#include "Container/utility/SiteMapData.h"

#include <gtest/gtest.h>
#include <stb_image.h>

#include <cmath>
#include <cstddef>
#include <limits>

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
  EXPECT_EQ(atlas.boundsMetres, (std::array{0.0, 0.0, static_cast<double>(edge), 1.0}));
  EXPECT_EQ(PixelAt(atlas, edge - 0.5, 0.5), (Rgba{255, 255, 255, 255}));

  const auto expanded = ComposeSiteMapAtlas(layers,
      std::array{-1.0, 0.0, static_cast<double>(edge), 1.0});
  EXPECT_EQ(expanded.width, edge);
  EXPECT_EQ(expanded.height, 1u);
  EXPECT_LE(expanded.boundsMetres[0], -1.0);
  EXPECT_LE(expanded.boundsMetres[1], 0.0);
  EXPECT_GE(expanded.boundsMetres[2], static_cast<double>(edge));
  EXPECT_GE(expanded.boundsMetres[3], 1.0);
  EXPECT_EQ(PixelAt(expanded, -0.5, 0.5), (Rgba{0, 0, 0, 0}));
  EXPECT_EQ(PixelAt(expanded, edge - 0.5, 0.5), (Rgba{255, 255, 255, 255}));
}

TEST(SiteMapDrape, BoundsMixedResolutionPreviewAndPreservesProjectedImagery) {
  constexpr double west = 646000.0;
  constexpr double south = 5500000.0;
  constexpr Rgba blue{0, 0, 255, 255};
  constexpr Rgba red{255, 0, 0, 255};
  constexpr Rgba green{0, 255, 0, 255};
  auto district = SolidImage(64, 2, blue);
  district.bounds = {west, south, west + 4096.0, south + 128.0};
  district.pixelCenterTransform = {west + 32.0, 64.0, 0.0, south + 96.0, 0.0, -64.0};
  auto inset = SolidImage(64, 64, red);
  inset.bounds = {west + 100.0, south + 32.0, west + 116.0, south + 48.0};
  inset.pixelCenterTransform = {west + 100.125, 0.25, 0.0, south + 47.875, 0.0, -0.25};
  for (size_t row = 0; row < 32; ++row) {
    for (size_t column = 0; column < 32; ++column) {
      const size_t offset = (row * inset.width + column) * 4;
      if (row < 8 && column < 8) {
        inset.rgba[offset] = std::byte{0};
        inset.rgba[offset + 1] = std::byte{255};
      } else if (row >= 20 && column >= 20) {
        inset.rgba[offset + 3] = std::byte{0};
      }
    }
  }

  const util::SiteMapLayerSettings settings;
  const std::array layers{SiteMapDrapeInput{settings, &district}, SiteMapDrapeInput{settings, &inset}};
  const auto atlas = ComposeSiteMapAtlas(layers, std::nullopt);
  EXPECT_EQ(atlas.width, util::kMaxSiteMapImageEdge);
  EXPECT_EQ(atlas.height, 128u);
  EXPECT_EQ(atlas.boundsMetres, (std::array{west, south, west + 4096.0, south + 128.0}));
  EXPECT_EQ(PixelAt(atlas, west + 0.5, south + 127.5), blue);
  EXPECT_EQ(PixelAt(atlas, west + 4095.5, south + 0.5), blue);
  EXPECT_EQ(PixelAt(atlas, west + 99.5, south + 46.5), blue);
  EXPECT_EQ(PixelAt(atlas, west + 100.5, south + 46.5), green);
  EXPECT_EQ(PixelAt(atlas, west + 101.5, south + 33.5), red);
  EXPECT_EQ(PixelAt(atlas, west + 115.5, south + 46.5), red);
  EXPECT_EQ(PixelAt(atlas, west + 116.5, south + 46.5), blue);
  EXPECT_EQ(PixelAt(atlas, west + 106.5, south + 41.5), blue);
  const std::array reordered{layers[1], layers[0]};
  EXPECT_EQ(PixelAt(ComposeSiteMapAtlas(reordered, std::nullopt), west + 100.5, south + 46.5), blue);

  const auto sourceColor = util::SampleSiteMapImage(inset, {west + 101.625, south + 46.375});
  EXPECT_EQ(sourceColor.coverage, util::SiteMapImageCoverage::Covered);
  EXPECT_EQ(sourceColor.column, 6u);
  EXPECT_EQ(sourceColor.row, 6u);
  EXPECT_EQ(sourceColor.rgba, green);
  const auto sourceHole = util::SampleSiteMapImage(inset, {west + 106.625, south + 41.375});
  EXPECT_EQ(sourceHole.coverage, util::SiteMapImageCoverage::NoData);
  EXPECT_EQ(sourceHole.column, 26u);
  EXPECT_EQ(sourceHole.row, 26u);
}

TEST(SiteMapDrape, CoversTheFarEdgeAfterRoundingTheShorterAxis) {
  constexpr double east = 4112.0;
  const double infinity = std::numeric_limits<double>::infinity();
  const double cellSize = std::nextafter(east / util::kMaxSiteMapImageEdge, infinity);
  const double south = -std::nextafter(767.0 * cellSize, infinity);
  auto inset = SolidImage(1, 1, Rgba{255, 0, 0, 255});
  inset.pixelCenterTransform[3] = -0.5;
  inset.bounds = {0.0, -1.0, 1.0, 0.0};
  const util::SiteMapLayerSettings settings;
  const std::array layers{SiteMapDrapeInput{settings, &inset}};

  const auto atlas = ComposeSiteMapAtlas(layers, std::array{0.0, south, east, 0.0});
  EXPECT_EQ(atlas.width, util::kMaxSiteMapImageEdge);
  EXPECT_EQ(atlas.height, 768u);
  EXPECT_LE(atlas.boundsMetres[1], south);
  EXPECT_GE(atlas.boundsMetres[2], east);
}

TEST(SiteMapDrape, CoarsenedAtlasAveragesSourceCoverageAndColor) {
  constexpr Rgba red{255, 0, 0, 255};
  constexpr Rgba blue{0, 0, 255, 255};
  constexpr Rgba noData{0, 255, 0, 0};
  constexpr Rgba clear{0, 0, 0, 0};
  constexpr std::array stripes{red, noData, red, blue};
  auto image = SolidImage(4, 2, red);
  image.pixelCenterTransform = {0.25, 0.5, 0.0, 0.75, 0.0, -0.5};
  image.bounds = {0.0, 0.0, 2.0, 1.0};
  for (size_t pixel = 0; pixel < size_t(image.width) * image.height; ++pixel) {
    const auto& color = stripes[pixel % stripes.size()];
    for (size_t channel = 0; channel < color.size(); ++channel)
      image.rgba[pixel * color.size() + channel] = std::byte(color[channel]);
  }
  const util::SiteMapLayerSettings settings;
  const std::array layers{SiteMapDrapeInput{settings, &image}};

  const auto native = ComposeSiteMapAtlas(layers, std::nullopt);
  ASSERT_EQ(native.width, 4u);
  ASSERT_EQ(native.height, 2u);
  EXPECT_EQ(PixelAt(native, 0.25, 0.75), red);
  EXPECT_EQ(PixelAt(native, 0.75, 0.75), clear);
  EXPECT_EQ(PixelAt(native, 1.25, 0.75), red);
  EXPECT_EQ(PixelAt(native, 1.75, 0.75), blue);

  const auto atlas = ComposeSiteMapAtlas(layers, std::array{0.0, 0.0, 4096.0, 1.0});
  ASSERT_EQ(atlas.width, util::kMaxSiteMapImageEdge);
  ASSERT_EQ(atlas.height, 1u);
  const auto half = PixelAt(atlas, 0.5, 0.5);
  EXPECT_EQ((std::array{half[0], half[1], half[2]}), (std::array<uint8_t, 3>{255, 0, 0}));
  // The conservative fitting step can put mathematical half coverage either side of the byte rounding tie.
  EXPECT_GE(half[3], 127);
  EXPECT_LE(half[3], 128);
  EXPECT_EQ(PixelAt(atlas, 1.5, 0.5), (Rgba{188, 0, 188, 255}));
  EXPECT_EQ(PixelAt(atlas, 2.5, 0.5), clear);

  const auto sourceHole = util::SampleSiteMapImage(image, {0.75, 0.75});
  EXPECT_EQ(sourceHole.coverage, util::SiteMapImageCoverage::NoData);
  EXPECT_EQ(sourceHole.column, 1u);
  EXPECT_EQ(sourceHole.row, 0u);
  EXPECT_EQ(sourceHole.rgba, noData);
  const auto sourceBlue = util::SampleSiteMapImage(image, {1.75, 0.25});
  EXPECT_EQ(sourceBlue.coverage, util::SiteMapImageCoverage::Covered);
  EXPECT_EQ(sourceBlue.column, 3u);
  EXPECT_EQ(sourceBlue.row, 1u);
  EXPECT_EQ(sourceBlue.rgba, blue);
}

TEST(SiteMapDrape, CoarsenedAtlasRetainsSubpixelAndAffineSourceFootprints) {
  constexpr Rgba red{255, 0, 0, 255};
  constexpr Rgba green{0, 255, 0, 255};
  constexpr Rgba blue{0, 0, 255, 255};
  constexpr Rgba clear{0, 0, 0, 0};
  auto inset = SolidImage(1, 1, red);
  inset.pixelCenterTransform = {2.25, 0.25, 0.0, 0.25, 0.0, -0.25};
  inset.bounds = {2.125, 0.125, 2.375, 0.375};
  auto rotated = SolidImage(1, 1, green);
  rotated.pixelCenterTransform = {4.0, 0.25, 0.25, 0.25, 0.25, -0.25};
  rotated.bounds = {3.75, 0.0, 4.25, 0.5};
  auto skewed = SolidImage(1, 1, blue);
  skewed.pixelCenterTransform = {6.0, 0.5, 0.25, 0.5, 0.0, -0.5};
  skewed.bounds = {5.625, 0.25, 6.375, 0.75};
  const util::SiteMapLayerSettings settings;
  const std::array layers{SiteMapDrapeInput{settings, &inset}, SiteMapDrapeInput{settings, &rotated},
                          SiteMapDrapeInput{settings, &skewed}};

  const auto atlas = ComposeSiteMapAtlas(layers, std::array{0.0, 0.0, 4096.0, 1.0});
  ASSERT_EQ(atlas.width, util::kMaxSiteMapImageEdge);
  ASSERT_EQ(atlas.height, 1u);
  // The inset covers 1/16 of a preview texel, and the rotated footprint covers 1/16 on each side of easting 4.
  EXPECT_EQ(PixelAt(atlas, 2.5, 0.5), (Rgba{255, 0, 0, 16}));
  EXPECT_EQ(PixelAt(atlas, 3.5, 0.5), (Rgba{0, 255, 0, 16}));
  EXPECT_EQ(PixelAt(atlas, 4.5, 0.5), (Rgba{0, 255, 0, 16}));
  // The skewed pixel covers 1/8 of each texel, less than its axis-aligned bounding box.
  EXPECT_EQ(PixelAt(atlas, 5.5, 0.5), (Rgba{0, 0, 255, 32}));
  EXPECT_EQ(PixelAt(atlas, 6.5, 0.5), (Rgba{0, 0, 255, 32}));
  EXPECT_EQ(PixelAt(atlas, 7.5, 0.5), clear);

  const auto source = util::SampleSiteMapImage(rotated, {4.0, 0.25});
  EXPECT_EQ(source.coverage, util::SiteMapImageCoverage::Covered);
  EXPECT_EQ(source.column, 0u);
  EXPECT_EQ(source.row, 0u);
  EXPECT_EQ(source.rgba, green);
  EXPECT_EQ(util::SampleSiteMapImage(rotated, {3.79, 0.46}).coverage, util::SiteMapImageCoverage::Outside);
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
