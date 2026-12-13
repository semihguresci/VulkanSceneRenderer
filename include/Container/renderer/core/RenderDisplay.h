#pragma once

#include <cstdint>

namespace container::renderer {

// Values are consumed by the raster, temporal and overlay shaders.
enum class GBufferViewMode : uint32_t {
  Lit = 0,
  Albedo = 1,
  Normals = 2,
  Material = 3,
  Depth = 4,
  Emissive = 5,
  Transparency = 6,
  Revealage = 7,
  Overview = 8,
  SurfaceNormals = 9,
  ObjectSpaceNormals = 10,
  ShadowCascades = 11,
  TileLightHeatMap = 12,
  ShadowTexelDensity = 13,
  CaptureCoverage = 15,
  CaptureOverlap = 16,
  CaptureOcclusion = 17,
  TemporalVelocity = 100,
  TemporalHistoryAge = 101,
  TemporalRejection = 102,
  TemporalBlend = 103,
  TemporalReactive = 104,
};

[[nodiscard]] constexpr bool isCaptureDiagnosticView(GBufferViewMode mode) noexcept {
  return mode == GBufferViewMode::CaptureCoverage || mode == GBufferViewMode::CaptureOverlap ||
         mode == GBufferViewMode::CaptureOcclusion;
}

[[nodiscard]] constexpr bool isOitDiagnosticView(GBufferViewMode mode) noexcept {
  return mode == GBufferViewMode::Transparency || mode == GBufferViewMode::Revealage ||
         isCaptureDiagnosticView(mode);
}

enum class ViewportTool : uint32_t {
  Select = 0,
  Translate = 1,
  Rotate = 2,
  Scale = 3,
  Measure = 4,
};

enum class TransformSpace : uint32_t {
  Local = 0,
  World = 1,
};

enum class TransformAxis : uint32_t {
  Free = 0,
  X = 1,
  Y = 2,
  Z = 3,
};

} // namespace container::renderer
