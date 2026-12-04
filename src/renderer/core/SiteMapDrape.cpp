#include "Container/renderer/core/SiteMapDrape.h"

#include "Container/geometry/DotBimLoader.h"
#include "Container/utility/MaterialSamplerKey.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/SiteMapData.h"

#include <stb_image_write.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <numbers>
#include <ranges>
#include <stdexcept>
#include <utility>

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

namespace container::renderer {
namespace {

const std::array<float, 256>& LinearSrgb() {
  static const auto values = [] {
    std::array<float, 256> table{};
    for (size_t i = 0; i < table.size(); ++i) {
      const float encoded = static_cast<float>(i) / 255.0f;
      table[i] = encoded <= 0.04045f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
    }
    return table;
  }();
  return values;
}

uint8_t EncodeSrgb(float linear) {
  linear = std::clamp(linear, 0.0f, 1.0f);
  const float encoded = linear <= 0.0031308f ? linear * 12.92f : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
  return static_cast<uint8_t>(std::lround(encoded * 255.0f));
}

constexpr uint32_t MaxAtlasEdge = 4096;
constexpr size_t MaxRasterizationWork = 256u * 1024u * 1024u;
constexpr double VectorCanvasEdge = 512.0;
constexpr auto FullOpacity = std::numeric_limits<uint8_t>::max();
constexpr double PointRadius = 3.0;

void ChargeWork(size_t& remaining, size_t work) {
  if (work > remaining)
    throw SiteMapRasterBudgetExceeded("The visible site map exceeds the rasterization budget. Hide layers or crop their extent.");
  remaining -= work;
}

double ImageResolution(const util::SiteMapImage& image) {
  const auto& a = image.pixelCenterTransform;
  if (a[2] == 0.0 && a[4] == 0.0)
    return (std::min)(std::abs(a[1]), std::abs(a[5]));
  const double largestStretch = 0.5 * (std::hypot(a[1] + a[5], a[4] - a[2]) +
                                       std::hypot(a[1] - a[5], a[4] + a[2]));
  const double smallestStretch = std::abs(std::fma(a[1], a[5], -a[2] * a[4])) / largestStretch;
  // The north-up sampling lattice's covering radius must fit inside each
  // transformed source pixel for rotated or skewed imagery.
  return smallestStretch / std::numbers::sqrt2;
}

double GridCoordinate(double coordinate) {
  const double nearest = std::round(coordinate);
  return std::abs(nearest - coordinate) <= 1e-7 ? nearest : coordinate;
}

void BlendLinearMapPixel(uint8_t* destination, const std::array<float, 3>& source, float alpha) {
  if (alpha <= 0.0f) return;
  const float retained = (1.0f - alpha) * (static_cast<float>(destination[3]) / 255.0f);
  const float output = alpha + retained;
  const auto encodedAlpha = static_cast<uint8_t>(std::lround(output * 255.0f));
  if (encodedAlpha == 0) return;
  const auto& linear = LinearSrgb();
  for (size_t channel = 0; channel < 3; ++channel)
    destination[channel] = EncodeSrgb(
        (source[channel] * alpha + linear[destination[channel]] * retained) / output);
  destination[3] = encodedAlpha;
}

void BlendMapPixel(uint8_t* destination, const std::array<uint8_t, 3>& source, float alpha) {
  if (alpha <= 0.0f) return;
  if (destination[3] == 0 || alpha >= 1.0f) {
    std::ranges::copy(source, destination);
    destination[3] = static_cast<uint8_t>(std::lround(alpha * 255.0f));
    return;
  }
  const auto& linear = LinearSrgb();
  BlendLinearMapPixel(destination, {linear[source[0]], linear[source[1]], linear[source[2]]}, alpha);
}

struct PixelInterval {
  uint32_t first{}, end{};
  [[nodiscard]] uint32_t size() const noexcept { return end - first; }
};

PixelInterval PixelCentres(double left, double right, uint32_t limit) {
  const auto clamp = [limit](double value) {
    return static_cast<uint32_t>(std::clamp(std::ceil(value - 0.5), 0.0, static_cast<double>(limit)));
  };
  return {clamp(left), clamp(right)};
}

util::SiteMapPoint ToAtlasPixel(const SiteMapAtlas& atlas, double resolution,
                               const util::SiteMapPoint& point) {
  return {(point[0] - atlas.boundsMetres[0]) / resolution,
          (atlas.boundsMetres[3] - point[1]) / resolution};
}

struct PixelOverlap {
  PixelInterval pixels;
  double lower{}, upper{};

  [[nodiscard]] double weight(uint32_t pixel) const {
    return (std::min)(upper, double(pixel) + 1.0) - (std::max)(lower, double(pixel));
  }
};

PixelOverlap OverlapPixels(double a, double b, uint32_t limit) {
  const auto [low, high] = std::minmax(a, b);
  const double lower = std::clamp(low, 0.0, double(limit));
  const double upper = std::clamp(high, 0.0, double(limit));
  if (!(upper > lower)) return {};
  return {{static_cast<uint32_t>(std::floor(lower)), static_cast<uint32_t>(std::ceil(upper))}, lower, upper};
}

struct AreaSample {
  glm::dvec3 premultiplied{0.0};
  double coverage{};

  void add(const util::SiteMapImage& image, uint32_t column, uint32_t row, double weight) {
    const size_t offset = (size_t(row) * image.width + column) * 4;
    if (offset > image.rgba.size() || image.rgba.size() - offset < 4) return;
    const auto* pixel = image.rgba.data() + offset;
    const double alpha = weight * std::to_integer<uint8_t>(pixel[3]) / 255.0;
    if (alpha <= 0.0) return;
    coverage += alpha;
    const auto& linear = LinearSrgb();
    for (int channel = 0; channel < 3; ++channel)
      premultiplied[channel] += alpha * linear[std::to_integer<uint8_t>(pixel[channel])];
  }

  void paint(uint8_t* destination, double opacityPerSourcePixel) const {
    if (coverage <= 0.0) return;
    const auto color = glm::vec3(premultiplied / coverage);
    const float alpha = static_cast<float>(std::clamp(coverage * opacityPerSourcePixel, 0.0, 1.0));
    BlendLinearMapPixel(destination, {color.x, color.y, color.z}, alpha);
  }
};

std::vector<PixelOverlap> AxisOverlaps(uint32_t count, double origin, double step, uint32_t limit) {
  std::vector<PixelOverlap> result;
  result.reserve(count);
  for (uint32_t index = 0; index < count; ++index)
    result.push_back(OverlapPixels(std::fma(index, step, origin), std::fma(index + 1.0, step, origin), limit));
  return result;
}

void PaintAxisAlignedArea(SiteMapAtlas& atlas, const util::SiteMapImage& image,
    PixelInterval columns, PixelInterval rows, glm::dvec2 origin, glm::dvec2 step,
    double opacityPerSourcePixel, size_t& remaining, std::stop_token stop) {
  const auto sourceColumns = AxisOverlaps(columns.size(), origin.x, step.x, image.width);
  const auto sourceRows = AxisOverlaps(rows.size(), origin.y, step.y, image.height);
  const auto sourceVisits = [](const std::vector<PixelOverlap>& spans) {
    size_t count = 0;
    for (const auto& span : spans) count += span.pixels.size();
    return count;
  };
  ChargeWork(remaining, sourceVisits(sourceColumns) * sourceVisits(sourceRows));
  for (uint32_t row = rows.first; row < rows.end; ++row) {
    util::checkModelImportCancellation(stop);
    const auto& ys = sourceRows[row - rows.first];
    for (uint32_t column = columns.first; column < columns.end; ++column) {
      const auto& xs = sourceColumns[column - columns.first];
      AreaSample sample;
      for (uint32_t y = ys.pixels.first; y < ys.pixels.end; ++y) {
        if ((y & 63u) == 0) util::checkModelImportCancellation(stop);
        const double weightY = ys.weight(y);
        for (uint32_t x = xs.pixels.first; x < xs.pixels.end; ++x)
          sample.add(image, x, y, xs.weight(x) * weightY);
      }
      sample.paint(atlas.rgba.data() + (size_t(row) * atlas.width + column) * 4, opacityPerSourcePixel);
    }
  }
}

// A cell starts as a quadrilateral, with at most one extra vertex per clip plane.
struct Footprint {
  std::array<glm::dvec2, 12> points{};
  size_t size{};
};

Footprint ClipFootprint(const Footprint& input, int axis, double boundary, double inward) {
  Footprint clipped;
  if (input.size == 0) return clipped;
  auto previous = input.points[input.size - 1];
  double previousSide = inward * (previous[axis] - boundary);
  for (size_t index = 0; index < input.size; ++index) {
    const auto point = input.points[index];
    const double side = inward * (point[axis] - boundary);
    if ((side < 0.0 && previousSide > 0.0) || (side > 0.0 && previousSide < 0.0)) {
      auto crossing = previous + (point - previous) * (previousSide / (previousSide - side));
      crossing[axis] = boundary;
      clipped.points[clipped.size++] = crossing;
    }
    if (side >= 0.0) clipped.points[clipped.size++] = point;
    previous = point;
    previousSide = side;
  }
  return clipped;
}

Footprint ClipStrip(const Footprint& input, int axis, double minimum, double maximum) {
  return ClipFootprint(ClipFootprint(input, axis, minimum, 1.0), axis, maximum, -1.0);
}

PixelInterval FootprintPixels(const Footprint& footprint, int axis, uint32_t limit) {
  if (footprint.size < 3) return {};
  const auto vertices = std::span(footprint.points).first(footprint.size);
  const auto [low, high] = std::ranges::minmax(vertices, {}, [axis](const auto& point) { return point[axis]; });
  return OverlapPixels(low[axis], high[axis], limit).pixels;
}

double FootprintArea(const Footprint& footprint) {
  double twiceArea = 0.0;
  for (size_t index = 1; index + 1 < footprint.size; ++index) {
    const auto a = footprint.points[index] - footprint.points[0];
    const auto b = footprint.points[index + 1] - footprint.points[0];
    twiceArea += a.x * b.y - a.y * b.x;
  }
  return 0.5 * std::abs(twiceArea);
}

AreaSample SampleAffineArea(const util::SiteMapImage& image, glm::dvec2 corner, glm::dvec2 right, glm::dvec2 down,
    size_t& remaining, std::stop_token stop) {
  const Footprint cell{{corner, corner + right, corner + right + down, corner + down}, 4};
  const auto covered = ClipStrip(ClipStrip(cell, 0, 0.0, image.width), 1, 0.0, image.height);
  const auto rows = FootprintPixels(covered, 1, image.height);
  ChargeWork(remaining, rows.size());
  AreaSample sample;
  for (uint32_t row = rows.first; row < rows.end; ++row) {
    if ((row & 63u) == 0) util::checkModelImportCancellation(stop);
    const auto strip = ClipStrip(covered, 1, row, double(row) + 1.0);
    const auto columns = FootprintPixels(strip, 0, image.width);
    ChargeWork(remaining, columns.size());
    for (uint32_t column = columns.first; column < columns.end; ++column)
      sample.add(image, column, row, FootprintArea(ClipStrip(strip, 0, column, double(column) + 1.0)));
  }
  return sample;
}

void PaintImageryArea(SiteMapAtlas& atlas, const util::SiteMapImage& image, double resolution,
    float opacity, size_t& remaining, std::stop_token stop) {
  const auto start = ToAtlasPixel(atlas, resolution, {image.bounds.west, image.bounds.north});
  const auto end = ToAtlasPixel(atlas, resolution, {image.bounds.east, image.bounds.south});
  const auto columns = OverlapPixels(start[0], end[0], atlas.width).pixels;
  const auto rows = OverlapPixels(start[1], end[1], atlas.height).pixels;
  if (columns.size() == 0 || rows.size() == 0) return;
  ChargeWork(remaining, size_t(rows.size()) * columns.size());

  const auto& a = image.pixelCenterTransform;
  const double determinant = std::fma(a[1], a[5], -a[2] * a[4]);
  const double opacityPerSourcePixel = opacity * std::abs(determinant / resolution / resolution);
  if (!(opacityPerSourcePixel > 0.0)) return;
  const auto first = util::SiteMapImageCoordinates(image, {
      std::fma(columns.first, resolution, atlas.boundsMetres[0]),
      std::fma(-double(rows.first), resolution, atlas.boundsMetres[3])});
  if (!first) return;
  // The world file maps sample centres; move into source pixel-edge coordinates for area clipping.
  const glm::dvec2 origin((*first)[0] + 0.5, (*first)[1] + 0.5);
  const glm::dvec2 right(a[5] * resolution / determinant, -a[4] * resolution / determinant);
  const glm::dvec2 down(a[2] * resolution / determinant, -a[1] * resolution / determinant);
  if (!std::isfinite(right.x) || !std::isfinite(right.y) || !std::isfinite(down.x) || !std::isfinite(down.y)) return;
  if (a[2] == 0.0 && a[4] == 0.0) {
    PaintAxisAlignedArea(atlas, image, columns, rows, origin, {right.x, down.y},
                         opacityPerSourcePixel, remaining, stop);
    return;
  }
  for (uint32_t row = rows.first; row < rows.end; ++row) {
    util::checkModelImportCancellation(stop);
    const auto rowOrigin = origin + double(row - rows.first) * down;
    for (uint32_t column = columns.first; column < columns.end; ++column) {
      const auto corner = rowOrigin + double(column - columns.first) * right;
      const auto sample = SampleAffineArea(image, corner, right, down, remaining, stop);
      sample.paint(atlas.rgba.data() + (size_t(row) * atlas.width + column) * 4, opacityPerSourcePixel);
    }
  }
}

void PaintImagery(SiteMapAtlas& atlas, const util::SiteMapImage& image, double resolution,
                  float opacity, size_t& remaining, std::stop_token stop) {
  if (resolution > ImageResolution(image)) {
    PaintImageryArea(atlas, image, resolution, opacity, remaining, stop);
    return;
  }
  const auto start = ToAtlasPixel(atlas, resolution, {image.bounds.west, image.bounds.north});
  const auto end = ToAtlasPixel(atlas, resolution, {image.bounds.east, image.bounds.south});
  const auto columns = PixelCentres(start[0], end[0], atlas.width);
  const auto rows = PixelCentres(start[1], end[1], atlas.height);
  ChargeWork(remaining, size_t(columns.size()) * rows.size());
  for (uint32_t row = rows.first; row < rows.end; ++row) {
    util::checkModelImportCancellation(stop);
    const double north = std::fma(-(static_cast<double>(row) + 0.5), resolution, atlas.boundsMetres[3]);
    for (uint32_t column = columns.first; column < columns.end; ++column) {
      const double east = std::fma(static_cast<double>(column) + 0.5, resolution, atlas.boundsMetres[0]);
      const auto sample = util::SampleSiteMapImage(image, {east, north});
      if (sample.coverage != util::SiteMapImageCoverage::Covered) continue;
      const auto [r, g, b, a] = sample.rgba;
      BlendMapPixel(atlas.rgba.data() + (size_t(row) * atlas.width + column) * 4,
                    {r, g, b}, opacity * static_cast<float>(a) / 255.0f);
    }
  }
}

class VectorCoverage {
public:
  VectorCoverage(const SiteMapAtlas& atlas, double resolution, size_t& remaining, std::stop_token stop)
      : atlas_(atlas), resolution_(resolution), remaining_(remaining), stop_(stop), mask_(atlas.rgba.size() / 4) {}

  void paint(const util::SiteMapVector& vector) {
    for (const auto& feature : vector.features) {
      util::checkModelImportCancellation(stop_);
      for (const auto& part : feature.parts) {
        if (part.paths.empty()) continue;
        if (part.kind == util::SiteMapGeometryKind::Polygon) fill(part.paths);
        if (part.kind == util::SiteMapGeometryKind::Point) {
          const auto& path = part.paths.front();
          if (!path.empty()) stroke(path.front(), path.front(), PointRadius);
          continue;
        }
        for (const auto& path : part.paths) {
          for (size_t vertex = 1; vertex < path.size(); ++vertex) {
            if (vertex % 256 == 0) util::checkModelImportCancellation(stop_);
            stroke(path[vertex - 1], path[vertex], 1.25);
          }
        }
      }
    }
  }

  [[nodiscard]] std::span<const uint8_t> mask() const noexcept { return mask_; }

private:
  void stroke(const util::SiteMapPoint& from, const util::SiteMapPoint& to, double radius) {
    const auto [x0, y0] = ToAtlasPixel(atlas_, resolution_, from);
    const auto [x1, y1] = ToAtlasPixel(atlas_, resolution_, to);
    const auto rows = PixelCentres((std::min)(y0, y1) - radius, (std::max)(y0, y1) + radius, atlas_.height);
    ChargeWork(remaining_, rows.size());
    const double dx = x1 - x0, dy = y1 - y0;
    const double segmentSquared = dx * dx + dy * dy;
    for (uint32_t row = rows.first; row < rows.end; ++row) {
      const double y = static_cast<double>(row) + 0.5;
      double first = 0.0, last = 1.0;
      if (dy != 0.0) {
        const auto [near, far] = std::minmax({(y - radius - y0) / dy, (y + radius - y0) / dy});
        first = std::clamp(near, 0.0, 1.0);
        last = std::clamp(far, 0.0, 1.0);
      }
      const auto [left, right] = std::minmax({std::lerp(x0, x1, first), std::lerp(x0, x1, last)});
      const auto columns = PixelCentres(left - radius, right + radius, atlas_.width);
      ChargeWork(remaining_, columns.size());
      for (uint32_t column = columns.first; column < columns.end; ++column) {
        const double x = static_cast<double>(column) + 0.5;
        const double along = segmentSquared > 0.0
            ? std::clamp(((x - x0) * dx + (y - y0) * dy) / segmentSquared, 0.0, 1.0)
            : 0.0;
        const double ox = x - std::lerp(x0, x1, along), oy = y - std::lerp(y0, y1, along);
        if (ox * ox + oy * oy <= radius * radius)
          mask_[size_t(row) * atlas_.width + column] = FullOpacity;
      }
    }
  }

  void fill(const std::vector<std::vector<util::SiteMapPoint>>& rings) {
    std::vector<std::array<util::SiteMapPoint, 2>> edges;
    double top = std::numeric_limits<double>::infinity(), bottom = -top;
    for (const auto& ring : rings) {
      if (ring.empty()) continue;
      auto prior = ToAtlasPixel(atlas_, resolution_, ring.front());
      for (size_t vertex = 1; vertex < ring.size(); ++vertex) {
        const auto next = ToAtlasPixel(atlas_, resolution_, ring[vertex]);
        if (prior[1] != next[1]) {
          edges.push_back({prior, next});
          top = (std::min)({top, prior[1], next[1]});
          bottom = (std::max)({bottom, prior[1], next[1]});
        }
        prior = next;
      }
    }
    if (edges.empty()) return;
    const auto rows = PixelCentres(top, bottom, atlas_.height);
    ChargeWork(remaining_, size_t(rows.size()) * edges.size());
    std::vector<double> crossings;
    for (uint32_t row = rows.first; row < rows.end; ++row) {
      util::checkModelImportCancellation(stop_);
      crossings.clear();
      const double centre = static_cast<double>(row) + 0.5;
      for (const auto& [a, b] : edges) {
        if ((a[1] > centre) != (b[1] > centre))
          crossings.push_back(std::lerp(a[0], b[0], (centre - a[1]) / (b[1] - a[1])));
      }
      std::ranges::sort(crossings);
      for (size_t span = 1; span < crossings.size(); span += 2) {
        const auto columns = PixelCentres(crossings[span - 1], crossings[span], atlas_.width);
        ChargeWork(remaining_, columns.size());
        auto* out = mask_.data() + size_t(row) * atlas_.width;
        for (uint32_t column = columns.first; column < columns.end; ++column)
          out[column] = (std::max)(out[column], uint8_t{96});
      }
    }
  }

  const SiteMapAtlas& atlas_;
  double resolution_;
  size_t& remaining_;
  std::stop_token stop_;
  std::vector<uint8_t> mask_;
};

std::vector<std::byte> BuildTerrainMap(const SiteMapAtlas& atlas,
    const std::array<float, 3>& terrainColor, std::stop_token stop) {
  const auto& linear = LinearSrgb();
  const std::array encodedBase{EncodeSrgb(terrainColor[0]), EncodeSrgb(terrainColor[1]), EncodeSrgb(terrainColor[2])};
  std::vector<std::byte> pixels(atlas.rgba.size());
  auto* destination = reinterpret_cast<unsigned char*>(pixels.data());
  for (uint32_t row = 0; row < atlas.height; ++row) {
    util::checkModelImportCancellation(stop);
    for (uint32_t column = 0; column < atlas.width; ++column) {
      const size_t texel = size_t(row) * atlas.width + column;
      const auto* rgba = atlas.rgba.data() + texel * 4;
      auto* out = destination + texel * 4;
      const uint8_t alpha = rgba[3];
      if (alpha == 0) {
        std::ranges::copy(encodedBase, out);
      } else if (alpha == 255) {
        std::copy_n(rgba, 3, out);
      } else {
        const float weight = static_cast<float>(alpha) / 255.0f;
        for (size_t channel = 0; channel < 3; ++channel)
          out[channel] = EncodeSrgb(std::lerp(terrainColor[channel], linear[rgba[channel]], weight));
      }
      out[3] = FullOpacity;
    }
  }
  return pixels;
}

geometry::dotbim::MaterialTextureAsset MakeTerrainAnchor(const char* name, std::array<float, 3> color) {
  const std::array rgb{EncodeSrgb(color[0]), EncodeSrgb(color[1]), EncodeSrgb(color[2])};
  struct PngOutput {
    std::vector<std::byte> bytes;
    std::exception_ptr failure;
  } output;
  const auto append = [](void* context, void* data, int size) {
    auto& target = *static_cast<PngOutput*>(context);
    if (target.failure) return;
    const auto* first = static_cast<const std::byte*>(data);
    try {
      target.bytes.insert(target.bytes.end(), first, first + size);
    } catch (...) {
      target.failure = std::current_exception();
    }
  };
  if (!stbi_write_png_to_func(append, &output, 1, 1, 3, rgb.data(), 0))
    throw std::runtime_error("Could not encode the terrain map anchor.");
  if (output.failure) std::rethrow_exception(output.failure);
  // Linear clamped mip-zero sampling applies to both this fallback and the
  // full-resolution session image later bound to the same material slot.
  return {.name = name, .encodedBytes = std::move(output.bytes),
          .samplerIndex = container::material::NormalizeMaterialSamplerKey(9729, 9729, 33071, 33071).value};
}

} // namespace

const geometry::dotbim::MaterialTextureAsset& SiteMapTerrainAnchorTexture(util::SiteTerrainRole role) {
  static const auto anchors = std::array{
      MakeTerrainAnchor("Ground site map", {.34f, .42f, .28f}),
      MakeTerrainAnchor("Surface site map", {.48f, .38f, .27f})};
  return anchors[role == util::SiteTerrainRole::Ground ? 0 : 1];
}

SiteMapAtlas ComposeSiteMapAtlas(std::span<const SiteMapDrapeInput> layers,
    std::optional<std::array<double, 4>> terrainBoundsMetres, std::stop_token stop) {
  auto extent = terrainBoundsMetres;
  const auto extend = [&](const util::SiteMapBounds& box) {
    if (!extent) {
      extent = std::array{box.west, box.south, box.east, box.north};
    } else {
      auto& [west, south, east, north] = *extent;
      west = (std::min)(west, box.west);
      south = (std::min)(south, box.south);
      east = (std::max)(east, box.east);
      north = (std::max)(north, box.north);
    }
  };
  double resolution = std::numeric_limits<double>::infinity();
  std::optional<util::SiteMapPoint> anchor;
  bool hasVector = false;
  for (const auto& layer : layers) {
    if (!layer.settings.visible || layer.settings.opacity <= 0.0) continue;
    if (layer.image) {
      extend(layer.image->bounds);
      const double candidate = ImageResolution(*layer.image);
      if (!std::isfinite(candidate) || candidate <= 0.0)
        throw std::runtime_error("A visible site image has an unusable spatial resolution.");
      if (candidate < resolution) {
        resolution = candidate;
        anchor = util::SiteMapPoint{layer.image->bounds.west, layer.image->bounds.north};
      }
    } else if (layer.vector && layer.vector->bounds) {
      extend(*layer.vector->bounds);
      hasVector = true;
    }
  }
  if (!extent || (!anchor && !hasVector)) return {};

  auto [west, south, east, north] = *extent;
  const double widthMetres = east - west, heightMetres = north - south;
  if (!std::ranges::all_of(*extent, [](double coordinate) { return std::isfinite(coordinate); }) ||
      !std::isfinite(widthMetres) || !std::isfinite(heightMetres) || widthMetres < 0.0 || heightMetres < 0.0)
    throw std::runtime_error("The site map has invalid horizontal bounds.");
  const double vectorResolution = (std::max)({widthMetres, heightMetres, 1.0}) / VectorCanvasEdge;
  if (!anchor) {
    resolution = vectorResolution;
  } else if (hasVector && resolution > vectorResolution) {
    // Subdivide coarse raster cells so vector strokes remain legible at site scale.
    // An integer subdivision preserves the native grid for north-up imagery.
    resolution /= std::floor(resolution / vectorResolution);
  }
  if (anchor) {
    // Align to the finest image grid when it is already north-up.
    west = std::fma(std::floor(GridCoordinate((west - (*anchor)[0]) / resolution)), resolution, (*anchor)[0]);
    north = std::fma(std::ceil(GridCoordinate((north - (*anchor)[1]) / resolution)), resolution, (*anchor)[1]);
  }
  double width = (std::max)(1.0, std::ceil(GridCoordinate((east - west) / resolution)));
  double height = (std::max)(1.0, std::ceil(GridCoordinate((north - south) / resolution)));
  if (!(width <= MaxAtlasEdge && height <= MaxAtlasEdge)) {
    // Fit the complete union at the finest spacing that the square grid permits.
    // Start at the original bounds so alignment padding cannot consume an extra cell.
    west = (*extent)[0];
    north = (*extent)[3];
    const double fittingResolution = std::nextafter(
        (std::max)(widthMetres, heightMetres) / MaxAtlasEdge, std::numeric_limits<double>::infinity());
    resolution = (std::max)(resolution, fittingResolution);
    width = (std::max)(1.0, std::ceil(widthMetres / resolution));
    height = (std::max)(1.0, std::ceil(heightMetres / resolution));
    // A quotient rounded to an integer can leave a far edge just inside the source bounds.
    if (width < MaxAtlasEdge && west + width * resolution < east) ++width;
    if (height < MaxAtlasEdge && north - height * resolution > south) ++height;
  }
  if (hasVector) {
    // Leave room for strokes along the bounds where it fits at this resolution.
    const double horizontalPadding = (std::min)(PointRadius, std::floor((MaxAtlasEdge - width) / 2.0));
    const double verticalPadding = (std::min)(PointRadius, std::floor((MaxAtlasEdge - height) / 2.0));
    west -= horizontalPadding * resolution;
    north += verticalPadding * resolution;
    width += 2.0 * horizontalPadding;
    height += 2.0 * verticalPadding;
  }
  SiteMapAtlas atlas{.boundsMetres = {west, north - height * resolution, west + width * resolution, north},
      .width = static_cast<uint32_t>(width), .height = static_cast<uint32_t>(height)};
  atlas.rgba.resize(size_t(atlas.width) * atlas.height * 4);
  size_t remaining = MaxRasterizationWork;
  for (const auto& layer : layers) {
    util::checkModelImportCancellation(stop);
    if (!layer.settings.visible || layer.settings.opacity <= 0.0) continue;
    const float opacity = static_cast<float>(std::clamp(layer.settings.opacity, 0.0, 1.0));
    if (layer.image) {
      PaintImagery(atlas, *layer.image, resolution, opacity, remaining, stop);
    } else if (layer.vector && layer.vector->bounds) {
      VectorCoverage coverage(atlas, resolution, remaining, stop);
      coverage.paint(*layer.vector);
      const auto mask = coverage.mask();
      ChargeWork(remaining, mask.size());
      for (size_t index = 0; index < mask.size(); ++index) {
        if (index % 8192 == 0) util::checkModelImportCancellation(stop);
        if (mask[index]) BlendMapPixel(atlas.rgba.data() + index * 4, layer.settings.color,
                                      opacity * static_cast<float>(mask[index]) / 255.0f);
      }
    }
  }
  return atlas;
}

uint32_t ApplySiteMapTerrainDrape(geometry::dotbim::Model& model,
    std::span<geometry::Vertex> vertices, SiteMapTerrainDrape& drape,
    util::SiteTerrainRole role, std::array<float, 3> baseColor, std::stop_token stop) {
  const auto& atlas = drape.atlas;
  const auto [west, south, east, north] = atlas.boundsMetres;
  if (!atlas.width || !atlas.height || atlas.width > MaxAtlasEdge || atlas.height > MaxAtlasEdge ||
      atlas.rgba.size() != size_t(atlas.width) * atlas.height * 4 || !(east > west && north > south))
    throw std::invalid_argument("Invalid terrain map atlas.");

  // Evaluate the affine basis about zero, then apply the origin offset once.
  // This also avoids repeatedly validating the reference frame for each vertex.
  auto basisFrame = drape.frame;
  basisFrame.originMetres = {};
  const auto eastNorthFromX = util::SiteCoordinates(basisFrame, {1.0, 0.0, 0.0});
  const auto eastNorthFromZ = util::SiteCoordinates(basisFrame, {0.0, 0.0, 1.0});
  const double eastOffset = drape.frame.originMetres[0] - west;
  const double northOffset = north - drape.frame.originMetres[1];
  for (size_t index = 0; index < vertices.size(); ++index) {
    if (index % 4096 == 0) util::checkModelImportCancellation(stop);
    auto& vertex = vertices[index];
    const double x = vertex.position.x, z = vertex.position.z;
    vertex.texCoord = {
      static_cast<float>((eastOffset + eastNorthFromX[0] * x + eastNorthFromZ[0] * z) / (east - west)),
      static_cast<float>((northOffset - eastNorthFromX[1] * x - eastNorthFromZ[1] * z) / (north - south))};
  }

  const size_t slot = role == util::SiteTerrainRole::Ground ? 0 : 1;
  auto& index = drape.materials[slot];
  if (index) return *index;
  if (model.materials.size() >= std::numeric_limits<uint32_t>::max())
    throw std::runtime_error("No terrain material identifier remains.");
  geometry::dotbim::Material material;
  material.pbr.roughnessFactor = 0.82f;
  material.texturePaths.baseColor = SiteMapTerrainAnchorTexture(role);
  auto pixels = BuildTerrainMap(atlas, baseColor, stop);
  model.materials.push_back(std::move(material));
  drape.pixels[slot] = std::move(pixels);
  index = static_cast<uint32_t>(model.materials.size() - 1);
  return *index;
}

} // namespace container::renderer
