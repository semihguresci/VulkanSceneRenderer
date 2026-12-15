#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimPointDisplay.h"
#include "BimDrawingGeometry.h"

#include "Container/common/VulkanObjects.h"
#include "Container/geometry/DotBimLoader.h"
#include "Container/geometry/GeometryLod.h"
#include "Container/geometry/GltfModelLoader.h"
#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/geometry/IfcxLoader.h"
#include "Container/geometry/OpenVdbLoader.h"
#include "Container/geometry/UsdLoader.h"
#include "Container/renderer/bim/BimDrawCompactionPlanner.h"
#include "Container/renderer/bim/BimDerivedCache.h"
#include "Container/renderer/bim/BimDrawFilterState.h"
#include "Container/renderer/bim/BimFrameDrawRoutingPlanner.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/bim/MeasurementRegionSelection.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "Container/renderer/bim/BimMetadataCatalog.h"
#include "Container/renderer/bim/BimMetadataIndex.h"
#include "Container/renderer/bim/BimStatisticsCache.h"
#include "Container/renderer/picking/PickClip.h"
#include "Container/renderer/resources/SceneBufferUpload.h"
#include "Container/robotics/BimSensorLabels.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/FileLoader.h"
#include "Container/utility/GltfMaterialConversion.h"
#include "Container/utility/Logger.h"
#include "Container/utility/Material.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/PipelineManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/ShaderModule.h"
#include "Container/utility/VulkanDevice.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>

namespace container::renderer {
namespace {

using Json = nlohmann::json;

constexpr uint32_t kBimVisibilityFilterType = 1u << 0u;
constexpr uint32_t kBimVisibilityFilterStorey = 1u << 1u;
constexpr uint32_t kBimVisibilityFilterMaterial = 1u << 2u;
constexpr uint32_t kBimVisibilityFilterDiscipline = 1u << 3u;
constexpr uint32_t kBimVisibilityFilterPhase = 1u << 4u;
constexpr uint32_t kBimVisibilityFilterFireRating = 1u << 5u;
constexpr uint32_t kBimVisibilityFilterLoadBearing = 1u << 6u;
constexpr uint32_t kBimVisibilityFilterStatus = 1u << 7u;
constexpr uint32_t kBimVisibilityFilterDrawBudget = 1u << 8u;
constexpr uint32_t kBimVisibilityFilterIsolateSelection = 1u << 9u;
constexpr uint32_t kBimVisibilityFilterHideSelection = 1u << 10u;
constexpr uint32_t kBimVisibilityFilterStoreyIdentity = 1u << 11u;
constexpr uint32_t kBimResidencyComputeViewportFrustum = 1u << 4u;
constexpr uint32_t kBimResidencyInViewportFrustum = 1u << 1u;
constexpr uint32_t kBimResidencyVisibleAfterHiZ = 1u << 2u;
constexpr std::array kViewportOpaqueSlots{
    BimDrawCompactionSlot::ViewportOpaqueSingleSided,
    BimDrawCompactionSlot::ViewportOpaqueWindingFlipped,
    BimDrawCompactionSlot::ViewportOpaqueDoubleSided};

size_t drawCompactionSlotIndex(BimDrawCompactionSlot slot) {
  return std::min(static_cast<size_t>(slot), kBimDrawCompactionSlotCount - 1u);
}

float sanitizeImportScale(float scale) {
  if (!std::isfinite(scale) || scale <= 0.0f) {
    return 1.0f;
  }
  return std::clamp(scale, 0.001f, 1000.0f);
}

std::string lowerAscii(std::string value) {
  std::ranges::transform(value, value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

std::filesystem::path sourceIdentityPath(const std::filesystem::path &path) {
  std::error_code error;
  auto absolute = std::filesystem::absolute(path, error);
  if (error) return path.lexically_normal();
  auto canonical = std::filesystem::weakly_canonical(absolute, error);
  return error ? absolute.lexically_normal() : canonical;
}

geometry::dotbim::Model loadIfcxWithSourceFingerprints(
    const std::filesystem::path &path, float importScale,
    std::vector<util::ContentFingerprint> &fingerprints, std::stop_token stop = {}) {
  auto snapshot = geometry::ifcx::PrepareSource(path, stop);
  auto model = geometry::ifcx::LoadFromSnapshot(snapshot, importScale, stop);
  fingerprints.reserve(snapshot.layers.size());
  for (auto &layer : snapshot.layers)
    fingerprints.push_back(std::move(layer.fingerprint));
  return model;
}

std::optional<double> metersPerImportedUnit(const geometry::dotbim::Model &model) {
  if (model.semanticUnitContext) {
    const auto value = model.semanticUnitContext->metersPerImportedUnit;
    return value && std::isfinite(*value) && *value > 0.0 ? value : std::nullopt;
  }
  const auto &units = model.unitMetadata;
  if (!units.hasMetersPerUnit || !units.hasEffectiveImportScale ||
      !std::isfinite(units.metersPerUnit) || units.metersPerUnit <= 0.0f ||
      !std::isfinite(units.effectiveImportScale) || units.effectiveImportScale <= 0.0f)
    return std::nullopt;
  return double(units.metersPerUnit) / units.effectiveImportScale;
}

std::string normalizedElementType(std::string_view value) {
  size_t begin = 0;
  while (begin < value.size() &&
         std::isspace(static_cast<unsigned char>(value[begin]))) {
    ++begin;
  }
  size_t end = value.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(value[end - 1u]))) {
    --end;
  }
  if (begin == end) {
    return "Unknown";
  }
  return std::string(value.substr(begin, end - begin));
}

glm::mat4 importScaleTransform(float scale) {
  return glm::scale(glm::mat4(1.0f), glm::vec3(sanitizeImportScale(scale)));
}

BimModelUnitMetadata bimModelUnitMetadata(
    const container::geometry::dotbim::ModelUnitMetadata &source) {
  BimModelUnitMetadata metadata{};
  metadata.hasSourceUnits = source.hasSourceUnits;
  metadata.sourceUnits = source.sourceUnits;
  metadata.hasMetersPerUnit = source.hasMetersPerUnit;
  metadata.metersPerUnit = source.metersPerUnit;
  metadata.hasImportScale = source.hasImportScale;
  metadata.importScale = source.importScale;
  metadata.hasEffectiveImportScale = source.hasEffectiveImportScale;
  metadata.effectiveImportScale = source.effectiveImportScale;
  return metadata;
}

BimModelGeoreferenceMetadata bimModelGeoreferenceMetadata(
    const container::geometry::dotbim::ModelGeoreferenceMetadata &source) {
  BimModelGeoreferenceMetadata metadata{};
  metadata.hasSourceUpAxis = source.hasSourceUpAxis;
  metadata.sourceUpAxis = source.sourceUpAxis;
  metadata.hasCoordinateOffset = source.hasCoordinateOffset;
  metadata.coordinateOffset = source.coordinateOffset;
  metadata.coordinateOffsetSource = source.coordinateOffsetSource;
  metadata.crsName = source.crsName;
  metadata.crsAuthority = source.crsAuthority;
  metadata.crsCode = source.crsCode;
  metadata.mapConversionName = source.mapConversionName;
  return metadata;
}

BimElementProperty
bimElementProperty(const container::geometry::dotbim::ElementProperty &source) {
  return BimElementProperty{
      .set = source.set,
      .name = source.name,
      .value = source.value,
      .category = source.category,
  };
}

std::vector<BimElementProperty> bimElementProperties(
    const std::vector<container::geometry::dotbim::ElementProperty> &source,
    std::stop_token stop) {
  std::vector<BimElementProperty> properties;
  properties.reserve(source.size());
  for (const auto &property : source) {
    container::util::checkModelImportCancellation(stop);
    if (!property.name.empty() && !property.value.empty()) {
      properties.push_back(bimElementProperty(property));
    }
  }
  return properties;
}

BimModelUnitMetadata fallbackUnitMetadata(float importScale) {
  const float sanitizedImportScale = sanitizeImportScale(importScale);
  BimModelUnitMetadata metadata{};
  metadata.hasImportScale = true;
  metadata.importScale = sanitizedImportScale;
  metadata.hasEffectiveImportScale = true;
  metadata.effectiveImportScale = sanitizedImportScale;
  return metadata;
}

bool transformFlipsWinding(const glm::mat4 &transform) {
  const glm::vec3 x(transform[0]);
  const glm::vec3 y(transform[1]);
  const glm::vec3 z(transform[2]);
  const float determinant = x.x * (y.y * z.z - y.z * z.y) -
                            y.x * (x.y * z.z - x.z * z.y) +
                            z.x * (x.y * y.z - x.z * y.y);
  return determinant < 0.0f;
}

bool intersectRaySphere(const glm::vec3 &origin, const glm::vec3 &direction,
                        const glm::vec3 &center, float radius,
                        float &outDistance) {
  if (radius <= 0.0f) {
    return false;
  }

  const glm::vec3 toCenter = center - origin;
  const float projected = glm::dot(toCenter, direction);
  const float centerDistance2 = glm::dot(toCenter, toCenter);
  const float radius2 = radius * radius;
  const float closestDistance2 = centerDistance2 - projected * projected;
  if (closestDistance2 > radius2) {
    return false;
  }

  const float halfChord = std::sqrt(std::max(0.0f, radius2 - closestDistance2));
  const float t0 = projected - halfChord;
  const float t1 = projected + halfChord;
  if (t1 < 0.0f) {
    return false;
  }

  outDistance = t0 >= 0.0f ? t0 : 0.0f;
  return true;
}

using TriangleCullMode = MeasurementTriangleCullMode;

struct PickRay {
  glm::vec3 origin{0.0f};
  glm::vec3 direction{0.0f, 0.0f, -1.0f};
  bool valid{false};
};

PickRay makePickRay(const container::gpu::CameraData &cameraData,
                    VkExtent2D viewportExtent, double cursorX, double cursorY) {
  if (viewportExtent.width == 0u || viewportExtent.height == 0u) {
    return {};
  }

  const float ndcX = static_cast<float>(
      (cursorX / static_cast<double>(viewportExtent.width)) * 2.0 - 1.0);
  const float ndcY = static_cast<float>(
      1.0 - (cursorY / static_cast<double>(viewportExtent.height)) * 2.0);

  const glm::vec4 nearClip{ndcX, ndcY, 1.0f, 1.0f};
  const glm::vec4 farClip{ndcX, ndcY, 0.0f, 1.0f};
  glm::vec4 nearWorld = cameraData.inverseViewProj * nearClip;
  glm::vec4 farWorld = cameraData.inverseViewProj * farClip;
  if (nearWorld.w == 0.0f || farWorld.w == 0.0f) {
    return {};
  }
  nearWorld /= nearWorld.w;
  farWorld /= farWorld.w;

  PickRay ray{};
  ray.origin = glm::vec3(nearWorld);
  const glm::vec3 farPoint = glm::vec3(farWorld);
  ray.direction = farPoint - ray.origin;
  const float rayLength = glm::length(ray.direction);
  if (rayLength <= 0.0001f) {
    return {};
  }
  ray.direction /= rayLength;
  ray.valid = true;
  return ray;
}

bool intersectRayTriangle(const glm::vec3 &origin, const glm::vec3 &direction,
                          const glm::vec3 &v0, const glm::vec3 &v1,
                          const glm::vec3 &v2, TriangleCullMode cullMode,
                          float &outDistance) {
  constexpr float kEpsilon = 0.0000001f;
  const glm::vec3 edge1 = v1 - v0;
  const glm::vec3 edge2 = v2 - v0;
  const glm::vec3 pvec = glm::cross(direction, edge2);
  const float determinant = glm::dot(edge1, pvec);
  if ((cullMode == TriangleCullMode::Back && determinant <= kEpsilon) ||
      (cullMode == TriangleCullMode::Front && determinant >= -kEpsilon) ||
      (cullMode == TriangleCullMode::None &&
       std::abs(determinant) <= kEpsilon)) {
    return false;
  }

  const float inverseDeterminant = 1.0f / determinant;
  const glm::vec3 tvec = origin - v0;
  const float u = glm::dot(tvec, pvec) * inverseDeterminant;
  if (u < 0.0f || u > 1.0f) {
    return false;
  }

  const glm::vec3 qvec = glm::cross(tvec, edge1);
  const float v = glm::dot(direction, qvec) * inverseDeterminant;
  if (v < 0.0f || u + v > 1.0f) {
    return false;
  }

  const float distance = glm::dot(edge2, qvec) * inverseDeterminant;
  if (distance < 0.0f) {
    return false;
  }

  outDistance = distance;
  return true;
}

float projectDepth(const container::gpu::CameraData &cameraData,
                   const glm::vec3 &worldPosition) {
  const glm::vec4 clip = cameraData.viewProj * glm::vec4(worldPosition, 1.0f);
  if (clip.w == 0.0f) {
    return 0.0f;
  }
  return std::clamp(clip.z / clip.w, 0.0f, 1.0f);
}

bool sectionPlaneClips(const glm::vec3 &worldPosition, bool enabled,
                       const glm::vec4 &plane) {
  return enabled && glm::dot(glm::vec3(plane), worldPosition) + plane.w < 0.0f;
}

using ServiceRouteDiscipline = geometry::dotbim::ServiceRouteDiscipline;

constexpr size_t serviceRouteDisciplineIndex(ServiceRouteDiscipline discipline) {
  return discipline == ServiceRouteDiscipline::Electrical ? 1u : 0u;
}

bool serviceRouteDisciplineVisible(ServiceRouteDiscipline discipline,
                                   const BimServiceRouteOverlaySettings &settings) {
  return discipline == ServiceRouteDiscipline::Plumbing ? settings.plumbing
       : discipline == ServiceRouteDiscipline::Electrical && settings.electrical;
}

template <typename Scalar> struct BasicSegmentInterval {
  Scalar begin{0};
  Scalar end{1};

  bool clip(Scalar a, Scalar b) {
    if (a < 0 && b < 0) {
      return false;
    }
    if (a < 0) {
      begin = std::max(begin, a / (a - b));
    } else if (b < 0) {
      end = std::min(end, a / (a - b));
    }
    return begin <= end;
  }
};

using SegmentInterval = BasicSegmentInterval<float>;

std::optional<glm::dvec4> normalizedDrawingPlane(glm::vec4 plane) {
  const double length = glm::length(glm::dvec3{plane});
  if (!std::isfinite(length) || length == 0.0 || !std::isfinite(plane.w)) {
    return std::nullopt;
  }
  return glm::dvec4{plane} / length;
}

bool finiteDrawingPoint(const glm::dvec3 &point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

glm::dvec3 drawingWorldPoint(std::span<const geometry::Vertex> vertices,
                            const glm::dmat4 &model, uint32_t vertex) {
  if (vertex >= vertices.size()) {
    return glm::dvec3{std::numeric_limits<double>::quiet_NaN()};
  }
  return glm::dvec3(model * glm::dvec4(glm::dvec3(vertices[vertex].position), 1.0));
}

template <typename Visit>
bool visitDrawingTriangles(std::span<const geometry::Vertex> vertices,
                           std::span<const uint32_t> indices,
                           std::span<const DrawCommand> commands,
                           const glm::dmat4 &model, const Visit &visit) {
  for (const auto &command : commands) {
    const std::size_t first = command.firstIndex;
    const std::size_t end = std::min(indices.size(), first + command.indexCount);
    for (std::size_t index = first; index + 2u < end; index += 3u) {
      const bim_drawing::Triangle triangle{drawingWorldPoint(vertices, model, indices[index]),
                                          drawingWorldPoint(vertices, model, indices[index + 1u]),
                                          drawingWorldPoint(vertices, model, indices[index + 2u])};
      if (!visit(triangle)) return false;
    }
  }
  return true;
}

void appendClippedDrawingLine(
    std::vector<BimDrawingExportLine> &lines, const glm::dvec3 &a,
    const glm::dvec3 &b, float width, const char *layer,
    std::optional<glm::dvec4> sectionPlane, const gpu::SceneClipState &boxClip,
    glm::vec3 color = glm::vec3{0.0f}, glm::dvec3 worldOffset = glm::dvec3{0.0}) {
  using Interval = BasicSegmentInterval<double>;
  const auto clipToPlane = [&](Interval &interval, const glm::dvec4 &plane) {
    const glm::dvec3 normal{plane};
    const double offset = glm::dot(normal, worldOffset) + plane.w;
    return interval.clip(glm::dot(normal, a) + offset,
                         glm::dot(normal, b) + offset);
  };
  Interval visible;
  if (a == b || (sectionPlane && !clipToPlane(visible, *sectionPlane))) {
    return;
  }
  const auto append = [&](Interval interval) {
    if (interval.begin < interval.end) {
      lines.push_back({.a = glm::mix(a, b, interval.begin),
                       .b = glm::mix(a, b, interval.end),
                       .color = color, .lineWidthMm = width, .layer = layer});
    }
  };
  if (!boxClip.boxClipEnabled) {
    append(visible);
    return;
  }
  Interval inside = visible;
  const std::size_t planeCount = std::min<std::size_t>(
      boxClip.boxClipPlaneCount, std::size(boxClip.boxClipPlanes));
  for (std::size_t index = 0; index < planeCount; ++index) {
    if (!clipToPlane(inside, glm::dvec4{boxClip.boxClipPlanes[index]})) {
      if (boxClip.boxClipInvert) {
        append(visible);
      }
      return;
    }
  }
  if (boxClip.boxClipInvert) {
    append({visible.begin, inside.begin});
    append({inside.end, visible.end});
  } else {
    append(inside);
  }
}

glm::vec3 projectServiceRoutePoint(glm::vec3 point) noexcept {
  point.y = 0.0f;
  return point;
}

bool clipServiceRouteToViewport(const glm::vec4 &a, const glm::vec4 &b,
                                SegmentInterval &interval) {
  // Keep the segment in Vulkan clip space before perspective division.
  return interval.clip(a.w + a.x, b.w + b.x) &&
         interval.clip(a.w - a.x, b.w - b.x) &&
         interval.clip(a.w + a.y, b.w + b.y) &&
         interval.clip(a.w - a.y, b.w - b.y) &&
         interval.clip(a.z, b.z) &&
         interval.clip(a.w - a.z, b.w - b.z);
}

glm::vec2 serviceRouteScreenPoint(const glm::vec4 &point, VkExtent2D extent) {
  const glm::vec2 ndc = glm::vec2(point) / point.w;
  // Presentation uses a negative-height viewport, so framebuffer Y runs down.
  return glm::vec2(ndc.x + 1.0f, 1.0f - ndc.y) *
         glm::vec2(extent.width, extent.height) * 0.5f;
}

uint32_t accumulateSectionCapCrossing(uint32_t sectionCapCrossings,
                                      const glm::vec3 &worldPosition,
                                      const glm::vec4 &plane) {
  const float signedDistance =
      glm::dot(glm::vec3(plane), worldPosition) + plane.w;
  return sectionCapCrossings | (signedDistance >= 0.0f ? 1u : 2u);
}

bool intersectRaySectionPlane(const PickRay &ray, const glm::vec4 &plane,
                              float &outDistance) {
  constexpr float kEpsilon = 1.0e-6f;
  const glm::vec3 normal{plane};
  const float denominator = glm::dot(normal, ray.direction);
  if (std::abs(denominator) <= kEpsilon) {
    return false;
  }
  const float distance =
      -(glm::dot(normal, ray.origin) + plane.w) / denominator;
  if (distance < 0.0f || !std::isfinite(distance)) {
    return false;
  }
  outDistance = distance;
  return true;
}

bool insideSectionCapBounds(const glm::vec3 &worldPosition,
                            const BimElementBounds &bounds) {
  if (!bounds.valid) {
    return false;
  }
  const float largestExtent =
      std::max({bounds.size.x, bounds.size.y, bounds.size.z, 1.0f});
  const float tolerance = std::max(0.01f, largestExtent * 0.002f);
  return worldPosition.x >= bounds.min.x - tolerance &&
         worldPosition.x <= bounds.max.x + tolerance &&
         worldPosition.y >= bounds.min.y - tolerance &&
         worldPosition.y <= bounds.max.y + tolerance &&
         worldPosition.z >= bounds.min.z - tolerance &&
         worldPosition.z <= bounds.max.z + tolerance;
}

bool sameSectionCapBuildOptions(const BimSectionCapBuildOptions &lhs,
                                const BimSectionCapBuildOptions &rhs) {
  constexpr float kEpsilon = 1.0e-5f;
  if (glm::length(lhs.sectionPlane - rhs.sectionPlane) > kEpsilon ||
      lhs.clipPlaneCount != rhs.clipPlaneCount ||
      glm::length(lhs.fillColor - rhs.fillColor) > kEpsilon ||
      std::abs(lhs.fillOpacity - rhs.fillOpacity) > kEpsilon ||
      glm::length(lhs.hatchColor - rhs.hatchColor) > kEpsilon ||
      std::abs(lhs.hatchSpacing - rhs.hatchSpacing) > kEpsilon ||
      std::abs(lhs.hatchAngleRadians - rhs.hatchAngleRadians) > kEpsilon ||
      std::abs(lhs.capOffset - rhs.capOffset) > kEpsilon ||
      lhs.crossHatch != rhs.crossHatch ||
      lhs.invertedBoxClip != rhs.invertedBoxClip ||
      lhs.sectionMarkersEnabled != rhs.sectionMarkersEnabled ||
      glm::length(lhs.sectionMarkerColor - rhs.sectionMarkerColor) >
          kEpsilon ||
      std::abs(lhs.sectionMarkerLineWidth - rhs.sectionMarkerLineWidth) >
          kEpsilon ||
      lhs.materialStyles.size() != rhs.materialStyles.size()) {
    return false;
  }

  const uint32_t clipPlaneCount = std::min<uint32_t>(
      lhs.clipPlaneCount, static_cast<uint32_t>(lhs.clipPlanes.size()));
  for (uint32_t planeIndex = 0; planeIndex < clipPlaneCount; ++planeIndex) {
    if (glm::length(lhs.clipPlanes[planeIndex] - rhs.clipPlanes[planeIndex]) >
        kEpsilon) {
      return false;
    }
  }
  for (size_t styleIndex = 0; styleIndex < lhs.materialStyles.size();
       ++styleIndex) {
    const BimSectionCapMaterialStyle &lhsStyle =
        lhs.materialStyles[styleIndex];
    const BimSectionCapMaterialStyle &rhsStyle =
        rhs.materialStyles[styleIndex];
    if (lhsStyle.materialIndex != rhsStyle.materialIndex ||
        glm::length(lhsStyle.fillColor - rhsStyle.fillColor) > kEpsilon ||
        std::abs(lhsStyle.fillOpacity - rhsStyle.fillOpacity) > kEpsilon ||
        std::abs(lhsStyle.hatchSpacing - rhsStyle.hatchSpacing) > kEpsilon ||
        std::abs(lhsStyle.hatchAngleRadians - rhsStyle.hatchAngleRadians) >
            kEpsilon ||
        glm::length(lhsStyle.hatchColor - rhsStyle.hatchColor) > kEpsilon) {
      return false;
    }
  }
  return true;
}

container::gpu::ObjectData
makeObjectData(const glm::mat4 &transform, uint32_t materialIndex,
               bool doubleSided, glm::vec3 boundsCenter, float boundsRadius) {
  container::gpu::ObjectData object{};
  object.model = transform;
  const glm::mat3 normalMatrix =
      glm::transpose(glm::inverse(glm::mat3(transform)));
  object.normalMatrix0 = glm::vec4(normalMatrix[0], 0.0f);
  object.normalMatrix1 = glm::vec4(normalMatrix[1], 0.0f);
  object.normalMatrix2 = glm::vec4(normalMatrix[2], 0.0f);
  object.objectInfo.x = materialIndex;
  object.objectInfo.y =
      doubleSided ? container::gpu::kObjectFlagDoubleSided : 0u;
  object.objectInfo.z = container::gpu::kPickIdBimMask;

  const glm::vec3 worldCenter =
      glm::vec3(transform * glm::vec4(boundsCenter, 1.0f));
  const float scaleMax = container::math::conservativeSphereScale(transform);
  object.boundingSphere = glm::vec4(worldCenter, boundsRadius * scaleMax);
  return object;
}

uint32_t packColor(glm::vec4 color) {
  auto pack = [](float component) {
    return static_cast<uint32_t>(
        std::clamp(std::lround(component * 255.0f), 0l, 255l));
  };
  return pack(color.r) | (pack(color.g) << 8u) | (pack(color.b) << 16u) |
         (pack(color.a) << 24u);
}

bool isTransparentColor(const glm::vec4 &color) {
  return std::isfinite(color.a) && color.a < 0.999f;
}

constexpr uint32_t kInvalidMaterialIndex = std::numeric_limits<uint32_t>::max();

bool isValidMaterialIndex(uint32_t index,
                          const container::geometry::dotbim::Model &model) {
  return index != kInvalidMaterialIndex && index < model.materials.size();
}

void appendGeometryLods(BimManager::PreparedScene &prepared,
                        std::stop_token stop,
                        const std::function<void(std::string_view)> &progress,
                        bool generateGeometryLods,
                        const std::unordered_map<uint32_t, std::vector<geometry::TriangleLod>> &authoredLods) {
  using geometry::TriangleLodWeldPolicy;
  const auto &model = prepared.model;
  std::unordered_map<uint32_t, TriangleLodWeldPolicy> meshPolicies;
  for (const auto &element : model.elements) {
    container::util::checkModelImportCancellation(stop);
    if (element.geometryKind != geometry::dotbim::GeometryKind::Mesh) {
      continue;
    }
    const auto policy = meshPolicies.try_emplace(
        element.meshId, TriangleLodWeldPolicy::IgnoreGeneratedTangents).first;
    if (!isValidMaterialIndex(element.materialIndex, model)) {
      continue;
    }
    const auto &material = model.materials[element.materialIndex];
    const auto &textures = material.texturePaths;
    if (!textures.normal.empty() || !textures.clearcoatNormal.empty() ||
        material.pbr.normalTextureIndex != kInvalidMaterialIndex ||
        material.pbr.clearcoatNormalTextureIndex != kInvalidMaterialIndex ||
        material.pbr.heightTextureIndex != kInvalidMaterialIndex ||
        material.pbr.anisotropyStrength != 0.0f) {
      policy->second = TriangleLodWeldPolicy::PreserveAttributes;
    }
  }

  if (progress && !meshPolicies.empty()) {
    progress("Generating BIM mesh levels of detail");
  }
  for (const auto &range : model.meshRanges) {
    container::util::checkModelImportCancellation(stop);
    const auto policy = meshPolicies.find(range.meshId);
    const auto authored = authoredLods.find(range.meshId);
    if ((!generateGeometryLods && authored == authoredLods.end()) || policy == meshPolicies.end() ||
        range.firstIndex > model.indices.size() ||
        range.indexCount > model.indices.size() - range.firstIndex) {
      continue;
    }
    const auto source = std::span(model.indices).subspan(range.firstIndex, range.indexCount);
    std::vector<geometry::TriangleLod> generated;
    if (authored == authoredLods.end())
      generated = geometry::buildTriangleLods(model.vertices, source, stop, policy->second);
    const auto &levels = authored == authoredLods.end() ? generated : authored->second;
    for (const auto &level : levels) {
      constexpr auto maxIndex = std::numeric_limits<uint32_t>::max();
      if (prepared.uploadIndices.size() > maxIndex ||
          level.indices.size() > maxIndex - prepared.uploadIndices.size()) {
        return;
      }
      prepared.geometryLodRanges[range.meshId].push_back({
          static_cast<uint32_t>(prepared.uploadIndices.size()),
          static_cast<uint32_t>(level.indices.size()),
          level.maxError});
      prepared.uploadIndices.insert(prepared.uploadIndices.end(),
                                    level.indices.begin(), level.indices.end());
    }
  }
}

bool sameVisibilityFilterSettings(const BimVisibilityFilterPushConstants &lhs,
                                  const BimVisibilityFilterPushConstants &rhs) {
  return lhs.objectCount == rhs.objectCount && lhs.flags == rhs.flags &&
         lhs.drawBudgetMaxObjects == rhs.drawBudgetMaxObjects &&
         lhs.selectedObjectIndex == rhs.selectedObjectIndex &&
         lhs.typeId == rhs.typeId && lhs.storeyId == rhs.storeyId &&
         lhs.materialId == rhs.materialId &&
         lhs.disciplineId == rhs.disciplineId && lhs.phaseId == rhs.phaseId &&
         lhs.fireRatingId == rhs.fireRatingId &&
         lhs.loadBearingId == rhs.loadBearingId &&
         lhs.statusId == rhs.statusId &&
         lhs.selectedProductId == rhs.selectedProductId;
}

bool visibilityFilterHasActiveMask(
    const BimVisibilityFilterPushConstants &settings) {
  return settings.flags != 0u;
}

BimGeometryKind
bimGeometryKind(container::geometry::dotbim::GeometryKind kind) {
  switch (kind) {
  case container::geometry::dotbim::GeometryKind::Points:
    return BimGeometryKind::Points;
  case container::geometry::dotbim::GeometryKind::Curves:
    return BimGeometryKind::Curves;
  case container::geometry::dotbim::GeometryKind::Mesh:
  default:
    return BimGeometryKind::Mesh;
  }
}

enum class DrawBucket : uint8_t {
  OpaqueSingleSided,
  OpaqueWindingFlipped,
  OpaqueDoubleSided,
  TransparentSingleSided,
  TransparentWindingFlipped,
  TransparentDoubleSided,
};

struct PendingDraw {
  container::gpu::ObjectData object{};
  BimElementMetadata metadata{};
  uint32_t objectIndex{0};
  uint32_t firstIndex{0};
  uint32_t indexCount{0};
  uint32_t nativeFirstIndex{0};
  uint32_t nativeIndexCount{0};
  bool authoredCurveStroke{false};
  DrawBucket bucket{DrawBucket::OpaqueSingleSided};
};

uint8_t bucketSortKey(DrawBucket bucket) {
  return static_cast<uint8_t>(bucket);
}

uint8_t geometryKindSortKey(BimGeometryKind kind) {
  return static_cast<uint8_t>(kind);
}

void appendDrawCommand(std::vector<DrawCommand> &commands, uint32_t objectIndex,
                       uint32_t firstIndex, uint32_t indexCount,
                       bool allowMerge) {
  if (indexCount == 0u) {
    return;
  }
  if (allowMerge && !commands.empty()) {
    DrawCommand &last = commands.back();
    const uint32_t lastInstanceCount = std::max(last.instanceCount, 1u);
    if (last.firstIndex == firstIndex && last.indexCount == indexCount &&
        last.objectIndex + lastInstanceCount == objectIndex &&
        lastInstanceCount < std::numeric_limits<uint32_t>::max()) {
      last.instanceCount = lastInstanceCount + 1u;
      return;
    }
  }

  DrawCommand command{};
  command.objectIndex = objectIndex;
  command.firstIndex = firstIndex;
  command.indexCount = indexCount;
  command.instanceCount = 1u;
  commands.push_back(command);
}

void appendDrawCommandToGeometryLists(BimGeometryDrawLists &lists,
                                      DrawBucket bucket, uint32_t objectIndex,
                                      uint32_t firstIndex, uint32_t indexCount,
                                      bool allowMerge) {
  auto appendBucketCommand = [&](std::vector<DrawCommand> &commands) {
    appendDrawCommand(commands, objectIndex, firstIndex, indexCount,
                      allowMerge);
  };
  auto appendAggregateCommand = [&](std::vector<DrawCommand> &commands) {
    appendDrawCommand(commands, objectIndex, firstIndex, indexCount, false);
  };

  switch (bucket) {
  case DrawBucket::OpaqueSingleSided:
    appendAggregateCommand(lists.opaqueDrawCommands);
    appendBucketCommand(lists.opaqueSingleSidedDrawCommands);
    break;
  case DrawBucket::OpaqueWindingFlipped:
    appendAggregateCommand(lists.opaqueDrawCommands);
    appendBucketCommand(lists.opaqueWindingFlippedDrawCommands);
    break;
  case DrawBucket::OpaqueDoubleSided:
    appendAggregateCommand(lists.opaqueDrawCommands);
    appendBucketCommand(lists.opaqueDoubleSidedDrawCommands);
    break;
  case DrawBucket::TransparentSingleSided:
    appendAggregateCommand(lists.transparentDrawCommands);
    appendBucketCommand(lists.transparentSingleSidedDrawCommands);
    break;
  case DrawBucket::TransparentWindingFlipped:
    appendAggregateCommand(lists.transparentDrawCommands);
    appendBucketCommand(lists.transparentWindingFlippedDrawCommands);
    break;
  case DrawBucket::TransparentDoubleSided:
    appendAggregateCommand(lists.transparentDrawCommands);
    appendBucketCommand(lists.transparentDoubleSidedDrawCommands);
    break;
  }
}

bool hasDrawCommands(const BimGeometryDrawLists &lists) {
  return !lists.opaqueDrawCommands.empty() ||
         !lists.opaqueSingleSidedDrawCommands.empty() ||
         !lists.opaqueWindingFlippedDrawCommands.empty() ||
         !lists.opaqueDoubleSidedDrawCommands.empty() ||
         !lists.transparentDrawCommands.empty() ||
         !lists.transparentSingleSidedDrawCommands.empty() ||
         !lists.transparentWindingFlippedDrawCommands.empty() ||
         !lists.transparentDoubleSidedDrawCommands.empty();
}

bool drawCommandCoversObject(const DrawCommand &command, uint32_t objectIndex) {
  const uint32_t instanceCount = std::max(command.instanceCount, 1u);
  return objectIndex >= command.objectIndex &&
         objectIndex - command.objectIndex < instanceCount;
}

bool drawCommandListCoversObject(const std::vector<DrawCommand> &commands,
                                 uint32_t objectIndex) {
  return std::any_of(commands.begin(), commands.end(),
                     [&](const DrawCommand &command) {
                       return drawCommandCoversObject(command, objectIndex);
                     });
}

bool geometryDrawListsCoverObject(const BimGeometryDrawLists &lists,
                                  uint32_t objectIndex) {
  return drawCommandListCoversObject(lists.opaqueDrawCommands, objectIndex) ||
         drawCommandListCoversObject(lists.transparentDrawCommands,
                                     objectIndex);
}

std::optional<container::scene::SceneManager::MaterialTextureReference> tryLoadSceneTexture(
    container::scene::SceneManager &sceneManager,
    const container::geometry::dotbim::MaterialTextureAsset &texture,
    bool isSrgb, bool allowMipStreaming) {
  if (texture.empty()) {
    return std::nullopt;
  }

  if (!texture.encodedBytes.empty()) {
    try {
      std::string textureName = texture.name;
      if (textureName.empty() && !texture.path.empty()) {
        textureName =
            container::util::pathToUtf8(texture.path.lexically_normal());
      }
      return sceneManager.loadMaterialTextureSourceFromBytes(
          textureName, texture.encodedBytes, isSrgb, texture.samplerIndex, allowMipStreaming);
    } catch (...) {
      if (texture.path.empty()) {
        return std::nullopt;
      }
    }
  }

  const std::filesystem::path normalized = texture.path.lexically_normal();
  std::error_code existsError;
  if (!std::filesystem::exists(normalized, existsError)) {
    return std::nullopt;
  }
  try {
    return sceneManager.loadMaterialTextureSource(normalized, isSrgb,
                                                  texture.samplerIndex, allowMipStreaming);
  } catch (...) {
    return std::nullopt;
  }
}

struct BimTextureMipPolicy {
  bool enabled{};
  std::unordered_set<std::filesystem::path> coveragePaths;
  std::unordered_set<std::string> coverageNames;

  void pin(const container::geometry::dotbim::MaterialTextureAsset &asset) {
    if (!asset.path.empty()) {
      coveragePaths.insert(asset.path.lexically_normal());
    }
    if (!asset.encodedBytes.empty()) {
      coverageNames.insert(asset.name);
    }
  }

  [[nodiscard]] bool allows(const container::geometry::dotbim::MaterialTextureAsset &asset) const {
    return enabled && !coveragePaths.contains(asset.path.lexically_normal()) &&
           (asset.encodedBytes.empty() || !coverageNames.contains(asset.name));
  }
};

struct PreparedBimSceneMaterial {
  container::material::Material value;
  container::scene::SceneManager::MaterialTextureProvenance textures;
};

glm::vec4 tintSensorMaterial(glm::vec4 color, const robotics::SensorAppearanceSettings& settings,
                             uint32_t sourceKey, bool authoredMaterial) {
  const auto tint = robotics::sampleSensorMaterialTint(settings, sourceKey, authoredMaterial);
  return {color.r * tint[0], color.g * tint[1], color.b * tint[2], color.a};
}

PreparedBimSceneMaterial
makeSceneMaterial(const container::geometry::dotbim::Material &source,
                  container::scene::SceneManager &sceneManager,
                  const BimTextureMipPolicy &mipPolicy) {
  using Slot = container::material::GltfMaterialTextureSlot;
  PreparedBimSceneMaterial result{source.pbr, {}};
  auto &material = result.value;
  material.baseColor =
      glm::clamp(material.baseColor, glm::vec4(0.0f), glm::vec4(1.0f));
  material.opacityFactor = std::clamp(material.opacityFactor, 0.0f, 1.0f);
  material.metallicFactor = std::clamp(material.metallicFactor, 0.0f, 1.0f);
  material.roughnessFactor = std::clamp(material.roughnessFactor, 0.0f, 1.0f);
  material.alphaCutoff = std::clamp(material.alphaCutoff, 0.0f, 1.0f);
  material.normalTextureScale = std::isfinite(material.normalTextureScale)
                                    ? material.normalTextureScale
                                    : 1.0f;
  material.occlusionStrength =
      std::clamp(material.occlusionStrength, 0.0f, 1.0f);

  const auto assign = [&](const container::geometry::dotbim::MaterialTextureAsset &texture,
                          bool isSrgb, uint32_t &textureIndex, Slot slot) {
    if (const auto loaded = tryLoadSceneTexture(sceneManager, texture, isSrgb, mipPolicy.allows(texture))) {
      result.textures[size_t(slot)] = *loaded;
      textureIndex = loaded->runtimeResource();
    }
  };
  assign(source.texturePaths.baseColor, true,
                     material.baseColorTextureIndex, Slot::BaseColor);
  assign(source.texturePaths.emissive, true,
                     material.emissiveTextureIndex, Slot::Emissive);
  assign(source.texturePaths.normal, false,
                     material.normalTextureIndex, Slot::Normal);
  assign(source.texturePaths.occlusion, false,
                     material.occlusionTextureIndex, Slot::Occlusion);
  assign(source.texturePaths.metallicRoughness, false,
                     material.metallicRoughnessTextureIndex, Slot::MetallicRoughness);
  assign(source.texturePaths.roughness, false,
                     material.roughnessTextureIndex, Slot::Roughness);
  assign(source.texturePaths.metalness, false,
                     material.metalnessTextureIndex, Slot::Metalness);
  assign(source.texturePaths.specular, false,
                     material.specularTextureIndex, Slot::Specular);
  assign(source.texturePaths.specularColor, true,
                     material.specularColorTextureIndex, Slot::SpecularColor);
  assign(source.texturePaths.opacity, false,
                     material.opacityTextureIndex, Slot::Opacity);
  assign(source.texturePaths.transmission, false,
                     material.transmissionTextureIndex, Slot::Transmission);
  assign(source.texturePaths.clearcoat, false,
                     material.clearcoatTextureIndex, Slot::Clearcoat);
  assign(source.texturePaths.clearcoatRoughness,
                     false, material.clearcoatRoughnessTextureIndex, Slot::ClearcoatRoughness);
  assign(source.texturePaths.clearcoatNormal, false,
                     material.clearcoatNormalTextureIndex, Slot::ClearcoatNormal);
  assign(source.texturePaths.sheenColor, true,
                     material.sheenColorTextureIndex, Slot::SheenColor);
  assign(source.texturePaths.sheenRoughness, false,
                     material.sheenRoughnessTextureIndex, Slot::SheenRoughness);
  assign(source.texturePaths.iridescence, false,
                     material.iridescenceTextureIndex, Slot::Iridescence);
  assign(source.texturePaths.iridescenceThickness,
                     false, material.iridescenceThicknessTextureIndex, Slot::IridescenceThickness);
  return result;
}

bool hasRenderableSourceGeometry(
    const container::geometry::dotbim::Model &model) {
  return !model.vertices.empty() && !model.indices.empty() &&
         !model.meshRanges.empty() && !model.elements.empty();
}

size_t meshletClusterCountForRange(uint32_t indexCount) {
  constexpr uint32_t kMeshletTriangleBudget = 64u;
  const uint32_t triangleCount = indexCount / 3u;
  return triangleCount == 0u
             ? 0u
             : static_cast<size_t>(
                   (triangleCount + kMeshletTriangleBudget - 1u) /
                   kMeshletTriangleBudget);
}

size_t
meshletClusterCountForModel(const container::geometry::dotbim::Model &model,
                            std::stop_token stop = {}) {
  if (!model.meshletClusters.empty()) {
    return model.meshletClusters.size();
  }
  std::unordered_set<uint32_t> meshGeometryIds;
  meshGeometryIds.reserve(model.elements.size());
  for (const auto &element : model.elements) {
    container::util::checkModelImportCancellation(stop);
    if (element.geometryKind ==
        container::geometry::dotbim::GeometryKind::Mesh) {
      meshGeometryIds.insert(element.meshId);
    }
  }
  size_t clusterCount = 0;
  for (const auto &range : model.meshRanges) {
    container::util::checkModelImportCancellation(stop);
    if (!meshGeometryIds.contains(range.meshId)) {
      continue;
    }
    clusterCount += meshletClusterCountForRange(range.indexCount);
  }
  return clusterCount;
}

uint32_t saturatingUint32(size_t value) {
  return value > std::numeric_limits<uint32_t>::max()
             ? std::numeric_limits<uint32_t>::max()
             : static_cast<uint32_t>(value);
}

std::unordered_set<uint32_t>
meshGeometryIdsForModel(const container::geometry::dotbim::Model &model,
                         std::stop_token stop) {
  std::unordered_set<uint32_t> meshGeometryIds;
  meshGeometryIds.reserve(model.elements.size());
  for (const auto &element : model.elements) {
    container::util::checkModelImportCancellation(stop);
    if (element.geometryKind ==
        container::geometry::dotbim::GeometryKind::Mesh) {
      meshGeometryIds.insert(element.meshId);
    }
  }
  return meshGeometryIds;
}

std::vector<BimMeshletClusterMetadata> buildMeshletClusterMetadataForModel(
    const container::geometry::dotbim::Model &model, std::stop_token stop = {}) {
  std::vector<BimMeshletClusterMetadata> clusters;
  if (!model.meshletClusters.empty()) {
    clusters.reserve(model.meshletClusters.size());
    for (const auto &source : model.meshletClusters) {
      container::util::checkModelImportCancellation(stop);
      clusters.push_back(BimMeshletClusterMetadata{
          .meshId = source.meshId,
          .firstIndex = source.firstIndex,
          .indexCount = source.indexCount,
          .triangleCount = source.triangleCount,
          .lodLevel = source.lodLevel,
          .boundsCenter = source.boundsCenter,
          .boundsRadius = source.boundsRadius,
          .estimated = false,
      });
    }
  } else {
    const std::unordered_set<uint32_t> meshGeometryIds =
        meshGeometryIdsForModel(model, stop);
    clusters.reserve(meshletClusterCountForModel(model, stop));
    constexpr uint32_t kMeshletTriangleBudget = 64u;
    constexpr uint32_t kMeshletIndexBudget = kMeshletTriangleBudget * 3u;
    for (const auto &range : model.meshRanges) {
      container::util::checkModelImportCancellation(stop);
      if (!meshGeometryIds.contains(range.meshId)) {
        continue;
      }
      const uint32_t endIndex = range.firstIndex + range.indexCount;
      for (uint32_t firstIndex = range.firstIndex; firstIndex < endIndex;
           firstIndex += kMeshletIndexBudget) {
        container::util::checkModelImportCancellation(stop);
        const uint32_t remaining = endIndex - firstIndex;
        const uint32_t indexCount =
            std::min(kMeshletIndexBudget, remaining) / 3u * 3u;
        if (indexCount == 0u) {
          continue;
        }
        clusters.push_back(BimMeshletClusterMetadata{
            .meshId = range.meshId,
            .firstIndex = firstIndex,
            .indexCount = indexCount,
            .triangleCount = indexCount / 3u,
            .lodLevel = 0u,
            .boundsCenter = range.boundsCenter,
            .boundsRadius = range.boundsRadius,
            .estimated = true,
        });
      }
    }
  }

  size_t comparisons = 0;
  std::ranges::stable_sort(clusters, [&](const BimMeshletClusterMetadata &lhs,
                                        const BimMeshletClusterMetadata &rhs) {
    if ((comparisons++ % 1024u) == 0u)
      container::util::checkModelImportCancellation(stop);
    if (lhs.meshId != rhs.meshId) {
      return lhs.meshId < rhs.meshId;
    }
    if (lhs.lodLevel != rhs.lodLevel) {
      return lhs.lodLevel < rhs.lodLevel;
    }
    return lhs.firstIndex < rhs.firstIndex;
  });
  return clusters;
}

struct MeshletClusterSpan {
  uint32_t firstCluster{0};
  uint32_t clusterCount{0};
  uint32_t maxLodLevel{0};
  uint32_t triangleCount{0};
  bool estimatedClusters{false};
};

std::unordered_map<uint32_t, MeshletClusterSpan> meshletClusterSpansByMeshId(
    std::span<const BimMeshletClusterMetadata> clusters) {
  std::unordered_map<uint32_t, MeshletClusterSpan> spans;
  spans.reserve(clusters.size());
  for (size_t i = 0; i < clusters.size(); ++i) {
    const BimMeshletClusterMetadata &cluster = clusters[i];
    MeshletClusterSpan &span = spans[cluster.meshId];
    if (span.clusterCount == 0u) {
      span.firstCluster = saturatingUint32(i);
    }
    span.clusterCount =
        saturatingUint32(static_cast<size_t>(span.clusterCount) + 1u);
    span.maxLodLevel = std::max(span.maxLodLevel, cluster.lodLevel);
    span.triangleCount = saturatingUint32(
        static_cast<size_t>(span.triangleCount) + cluster.triangleCount);
    span.estimatedClusters = span.estimatedClusters || cluster.estimated;
  }
  return spans;
}

std::string
optimizedModelCacheKey(const std::filesystem::path &path,
                       const container::geometry::dotbim::Model &model,
                       const BimOptimizedModelMetadata &metadata) {
  std::string key = container::util::pathToUtf8(path);
  key += "|v=" + std::to_string(model.vertices.size());
  key += "|i=" + std::to_string(model.indices.size());
  key += "|o=" + std::to_string(model.elements.size());
  key += "|c=" + std::to_string(metadata.meshletClusterCount);
  key += "|slod=" + std::to_string(metadata.maxLodLevel);
  key += metadata.hasSourceMeshletClusters ? "|src" : "|estimated";
  return key;
}

std::string cacheFileStemForKey(std::string_view key) {
  uint64_t hash = 14695981039346656037ull;
  for (const unsigned char c : key) {
    hash ^= static_cast<uint64_t>(c);
    hash *= 1099511628211ull;
  }

  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string stem(16u, '0');
  for (size_t i = 0; i < stem.size(); ++i) {
    stem[stem.size() - i - 1u] = kHexDigits[hash & 0xfu];
    hash >>= 4u;
  }
  return stem;
}

std::filesystem::path
optimizedModelMetadataCachePath(std::string_view cacheKey,
                                const std::filesystem::path &cacheDirectory) {
  const auto root = cacheDirectory.empty()
      ? container::util::executableDirectory() / "cache" : cacheDirectory;
  return root / "bim_optimized_metadata" / (cacheFileStemForKey(cacheKey) + ".json");
}

bool optimizedModelMetadataCacheMatches(
    const Json &document, const BimOptimizedModelMetadata &metadata) {
  return document.value("schemaVersion", 0) == 1 &&
         document.value("cacheKey", std::string{}) == metadata.cacheKey &&
         document.value("meshObjectCount", size_t{0}) ==
             metadata.meshObjectCount &&
         document.value("meshletClusterCount", size_t{0}) ==
             metadata.meshletClusterCount &&
         document.value("sourceMeshletClusterCount", size_t{0}) ==
             metadata.sourceMeshletClusterCount &&
         document.value("estimatedMeshletClusterCount", size_t{0}) ==
             metadata.estimatedMeshletClusterCount &&
         document.value("objectClusterReferenceCount", size_t{0}) ==
             metadata.objectClusterReferenceCount &&
         document.value("maxLodLevel", uint32_t{0}) == metadata.maxLodLevel;
}

enum class OptimizedModelMetadataCacheProbe {
  Missing,
  Hit,
  Stale,
};

OptimizedModelMetadataCacheProbe
probeOptimizedModelMetadataCache(const BimOptimizedModelMetadata &metadata) {
  if (!metadata.cacheable || metadata.cachePath.empty()) {
    return OptimizedModelMetadataCacheProbe::Missing;
  }
  std::ifstream input(container::util::pathFromUtf8(metadata.cachePath));
  if (!input) {
    return OptimizedModelMetadataCacheProbe::Missing;
  }
  try {
    const Json document = Json::parse(input, nullptr, true, true);
    return optimizedModelMetadataCacheMatches(document, metadata)
               ? OptimizedModelMetadataCacheProbe::Hit
               : OptimizedModelMetadataCacheProbe::Stale;
  } catch (...) {
    return OptimizedModelMetadataCacheProbe::Stale;
  }
}

bool writeOptimizedModelMetadataCache(
    const BimOptimizedModelMetadata &metadata,
    std::span<const BimObjectLodStreamingMetadata> objectLodMetadata) {
  if (!metadata.cacheable || metadata.cachePath.empty()) {
    return false;
  }
  const std::filesystem::path cachePath =
      container::util::pathFromUtf8(metadata.cachePath);
  std::error_code error;
  std::filesystem::create_directories(cachePath.parent_path(), error);
  if (error) {
    return false;
  }

  size_t residentCandidateObjects = 0;
  size_t residentCandidateClusters = 0;
  for (const BimObjectLodStreamingMetadata &lod : objectLodMetadata) {
    if (lod.geometryKind != BimGeometryKind::Mesh || lod.clusterCount == 0u) {
      continue;
    }
    ++residentCandidateObjects;
    residentCandidateClusters += lod.clusterCount;
  }

  Json document = {
      {"schemaVersion", 1},
      {"cacheKey", metadata.cacheKey},
      {"meshObjectCount", metadata.meshObjectCount},
      {"meshletClusterCount", metadata.meshletClusterCount},
      {"sourceMeshletClusterCount", metadata.sourceMeshletClusterCount},
      {"estimatedMeshletClusterCount", metadata.estimatedMeshletClusterCount},
      {"objectClusterReferenceCount", metadata.objectClusterReferenceCount},
      {"maxLodLevel", metadata.maxLodLevel},
      {"hasSourceMeshletClusters", metadata.hasSourceMeshletClusters},
      {"residentCandidateObjects", residentCandidateObjects},
      {"residentCandidateClusters", residentCandidateClusters},
  };

  std::ofstream output(cachePath, std::ios::binary | std::ios::trunc);
  if (!output) {
    return false;
  }
  output << document.dump(2);
  return static_cast<bool>(output);
}

void refreshOptimizedModelMetadataCache(
    BimOptimizedModelMetadata &metadata,
    std::span<const BimObjectLodStreamingMetadata> objectLodMetadata) {
  metadata.cacheHit = false;
  metadata.cacheStale = false;
  metadata.cacheWriteAttempted = false;
  metadata.cacheWriteSucceeded = false;
  metadata.cacheStatus = metadata.cacheable ? "miss" : "disabled";
  if (!metadata.cacheable || metadata.cachePath.empty()) {
    return;
  }

  const OptimizedModelMetadataCacheProbe probe =
      probeOptimizedModelMetadataCache(metadata);
  if (probe == OptimizedModelMetadataCacheProbe::Hit) {
    metadata.cacheHit = true;
    metadata.cacheStatus = "hit";
    return;
  }

  metadata.cacheStale = probe == OptimizedModelMetadataCacheProbe::Stale;
  metadata.cacheWriteAttempted = true;
  metadata.cacheWriteSucceeded =
      writeOptimizedModelMetadataCache(metadata, objectLodMetadata);
  if (metadata.cacheWriteSucceeded) {
    metadata.cacheStatus =
        metadata.cacheStale ? "stale refreshed" : "miss written";
  } else {
    metadata.cacheStatus =
        metadata.cacheStale ? "stale write failed" : "miss write failed";
  }
}

BimOptimizedModelMetadata buildOptimizedModelMetadata(
    const std::filesystem::path &path,
    const container::geometry::dotbim::Model &model,
    std::span<const BimMeshletClusterMetadata> clusters,
    std::stop_token stop = {}, const std::filesystem::path &cacheDirectory = {}) {
  BimOptimizedModelMetadata metadata{};
  metadata.cacheable = !path.empty() && !model.vertices.empty() &&
                       !model.indices.empty() && !clusters.empty();
  metadata.hasSourceMeshletClusters = !model.meshletClusters.empty();
  metadata.meshletClusterCount = clusters.size();
  for (const BimMeshletClusterMetadata &cluster : clusters) {
    container::util::checkModelImportCancellation(stop);
    if (cluster.estimated) {
      ++metadata.estimatedMeshletClusterCount;
    } else {
      ++metadata.sourceMeshletClusterCount;
    }
    metadata.maxLodLevel = std::max(metadata.maxLodLevel, cluster.lodLevel);
  }
  for (const auto &element : model.elements) {
    container::util::checkModelImportCancellation(stop);
    if (element.geometryKind ==
        container::geometry::dotbim::GeometryKind::Mesh) {
      ++metadata.meshObjectCount;
    }
  }
  metadata.cacheKey = optimizedModelCacheKey(path, model, metadata);
  if (metadata.cacheable) {
    metadata.cachePath = container::util::pathToUtf8(
        optimizedModelMetadataCachePath(metadata.cacheKey, cacheDirectory));
  }
  return metadata;
}

std::string modelLoadErrorPrefix(std::string_view format,
                                 const std::filesystem::path &path) {
  return std::string(format) + " file has no supported BIM geometry: " +
         container::util::pathToUtf8(path);
}

std::optional<std::filesystem::path>
preparedIfcSidecarPath(const std::filesystem::path &path) {
  if (lowerAscii(path.extension().string()) != ".ifc") {
    return std::nullopt;
  }

  std::filesystem::path sidecar = path;
  sidecar.replace_extension(".ifcx");
  std::error_code error;
  if (std::filesystem::is_regular_file(sidecar, error)) {
    return sidecar;
  }
  return std::nullopt;
}

struct FloorPlanPointKey {
  int64_t x{0};
  int64_t y{0};
  int64_t z{0};

  [[nodiscard]] bool operator==(const FloorPlanPointKey &other) const {
    return x == other.x && y == other.y && z == other.z;
  }
};

struct FloorPlanPointKeyHash {
  [[nodiscard]] size_t operator()(const FloorPlanPointKey &key) const {
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](uint64_t value) {
      hash ^= value;
      hash *= 1099511628211ull;
    };
    mix(static_cast<uint64_t>(key.x));
    mix(static_cast<uint64_t>(key.y));
    mix(static_cast<uint64_t>(key.z));
    return static_cast<size_t>(hash);
  }
};

struct FloorPlanEdgeKey {
  uint32_t a{0};
  uint32_t b{0};

  [[nodiscard]] bool operator==(const FloorPlanEdgeKey &other) const {
    return a == other.a && b == other.b;
  }
};

struct FloorPlanEdgeKeyHash {
  [[nodiscard]] size_t operator()(const FloorPlanEdgeKey &key) const {
    return (static_cast<size_t>(key.a) << 32u) ^ static_cast<size_t>(key.b);
  }
};

[[nodiscard]] bool isFiniteVec3(const glm::vec3 &value) {
  return std::isfinite(value.x) && std::isfinite(value.y) &&
         std::isfinite(value.z);
}

[[nodiscard]] bool isFiniteMat4(const glm::mat4 &value) {
  for (int column = 0; column < 4; ++column) {
    for (int row = 0; row < 4; ++row) {
      if (!std::isfinite(value[column][row])) {
        return false;
      }
    }
  }
  return true;
}

void hashCombine(size_t &seed, size_t value) {
  seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6u) + (seed >> 2u);
}

[[nodiscard]] size_t quantizedFloatHash(float value) {
  return std::hash<int>{}(static_cast<int>(std::round(value * 1000.0f)));
}

[[nodiscard]] size_t coordinationMarkerGeometrySignature(
    const BimCoordinationOverlayResult &overlay, float markerRadius,
    uint64_t objectDataRevision) {
  size_t signature = std::hash<size_t>{}(overlay.markers.size());
  hashCombine(signature, std::hash<uint64_t>{}(objectDataRevision));
  hashCombine(signature, quantizedFloatHash(markerRadius));
  for (const BimCoordinationOverlayMarker &marker : overlay.markers) {
    hashCombine(signature,
                std::hash<uint32_t>{}(static_cast<uint32_t>(marker.kind)));
    hashCombine(signature, quantizedFloatHash(marker.position.x));
    hashCombine(signature, quantizedFloatHash(marker.position.y));
    hashCombine(signature, quantizedFloatHash(marker.position.z));
    hashCombine(signature, quantizedFloatHash(marker.color.x));
    hashCombine(signature, quantizedFloatHash(marker.color.y));
    hashCombine(signature, quantizedFloatHash(marker.color.z));
    hashCombine(signature, std::hash<uint32_t>{}(marker.primaryObjectIndex));
    hashCombine(signature, std::hash<uint32_t>{}(marker.secondaryObjectIndex));
    hashCombine(signature, std::hash<std::string>{}(marker.label));
    hashCombine(signature, std::hash<std::string>{}(marker.ifcGuid));
    hashCombine(signature, std::hash<std::string>{}(marker.sourceId));
  }
  return signature;
}

[[nodiscard]] size_t sectionPlaneVisualGeometrySignature(
    const glm::vec4 &plane, float size, const glm::vec3 &color,
    uint64_t objectDataRevision) {
  size_t signature = 0u;
  hashCombine(signature, std::hash<uint64_t>{}(objectDataRevision));
  hashCombine(signature, quantizedFloatHash(plane.x));
  hashCombine(signature, quantizedFloatHash(plane.y));
  hashCombine(signature, quantizedFloatHash(plane.z));
  hashCombine(signature, quantizedFloatHash(plane.w));
  hashCombine(signature, quantizedFloatHash(size));
  hashCombine(signature, quantizedFloatHash(color.x));
  hashCombine(signature, quantizedFloatHash(color.y));
  hashCombine(signature, quantizedFloatHash(color.z));
  return signature;
}

void includeBoundsPoint(const glm::vec3 &point, glm::vec3 &boundsMin,
                        glm::vec3 &boundsMax, bool &hasBounds) {
  if (!isFiniteVec3(point)) {
    return;
  }
  if (!hasBounds) {
    boundsMin = point;
    boundsMax = point;
    hasBounds = true;
    return;
  }
  boundsMin = glm::min(boundsMin, point);
  boundsMax = glm::max(boundsMax, point);
}

void includeBoundsBox(const BimElementBounds &bounds, glm::vec3 &boundsMin,
                      glm::vec3 &boundsMax, bool &hasBounds) {
  if (!bounds.valid || !isFiniteVec3(bounds.min) || !isFiniteVec3(bounds.max)) {
    return;
  }
  includeBoundsPoint(bounds.min, boundsMin, boundsMax, hasBounds);
  includeBoundsPoint(bounds.max, boundsMin, boundsMax, hasBounds);
}

[[nodiscard]] std::string floorPlanClassification(const std::string &label) {
  constexpr std::string_view whitespace = " \t\r\n";
  const auto first = label.find_first_not_of(whitespace);
  if (first == std::string::npos) {
    return {};
  }
  auto classification = lowerAscii(label.substr(first, label.find_last_not_of(whitespace) - first + 1));
  if (classification.starts_with("ifc")) {
    classification.erase(0, 3);
  }
  return classification;
}

[[nodiscard]] bool excludesFloorPlan(std::string_view classification) {
  constexpr std::array<std::string_view, 10> excluded{
      "roof", "rooftype", "roof slab", "roof covering", "covering",
      "coveringtype", "terrain", "terrain dtm", "terrain dsm", "site"};
  return std::ranges::find(excluded, classification) != excluded.end();
}

[[nodiscard]] bool elementContributesToFloorPlan(
    const container::geometry::dotbim::Element &element) {
  if (element.geometryKind != container::geometry::dotbim::GeometryKind::Mesh) {
    return false;
  }
  const auto classification = floorPlanClassification(element.type);
  if (excludesFloorPlan(classification)) {
    return false;
  }

  // Concrete classes take precedence over names such as "Composite wall".
  // Generic meshes and classes with roof or terrain subtypes may need metadata.
  constexpr std::array<std::string_view, 13> requiresClassification{
      "", "mesh", "element", "buildingelementproxy", "proxy", "buildingelement",
      "builtelement", "usdgeommesh", "usdgeommeshinstance", "slab",
      "slabstandardcase", "slabelementedcase", "geographicelement"};
  if (std::ranges::find(requiresClassification, classification) == requiresClassification.end()) {
    return true;
  }
  const auto objectType = floorPlanClassification(element.objectType);
  return !excludesFloorPlan(objectType.empty() ? floorPlanClassification(element.displayName) : objectType);
}

constexpr double kFloorPlanQuantizationScale = 1000.0;

[[nodiscard]] int64_t quantizeFloorPlanCoordinate(float coordinate) {
  return static_cast<int64_t>(std::llround(static_cast<double>(coordinate) *
                                           kFloorPlanQuantizationScale));
}

struct FloorPlanGeometry {
  using LineMembership = std::unordered_set<size_t>;
  struct StoreyIdentity {
    std::string_view label;
    LineMembership lines;
  };

  std::vector<glm::vec3> positions;
  std::vector<FloorPlanEdgeKey> lines;
  std::vector<uint32_t> lineOwnerOffsets{0u};
  std::vector<uint32_t> lineOwnerIndices;
  std::map<std::string_view, LineMembership, std::less<>> storeyLines;
  std::map<std::string_view, StoreyIdentity, std::less<>> storeyIdLines;
};

class FloorPlanGeometryBuilder {
 public:
  void addSegment(const FloorPlanPointKey &a, const FloorPlanPointKey &b,
                  uint32_t sourceElement,
                  FloorPlanGeometry::LineMembership *storeyLines,
                  FloorPlanGeometry::LineMembership *storeyIdLines) {
    uint32_t ia = addPoint(a);
    uint32_t ib = addPoint(b);
    if (ia == ib) {
      return;
    }
    if (ia > ib) {
      std::swap(ia, ib);
    }
    const FloorPlanEdgeKey edge{ia, ib};
    const auto [line, inserted] = edges_.try_emplace(edge, geometry.lines.size());
    if (inserted) {
      if (geometry.lines.size() >= std::numeric_limits<uint32_t>::max() / 2u) {
        throw std::length_error("BIM floor-plan edges exceed 32-bit indexing");
      }
      geometry.lines.push_back(edge);
      geometry.lineOwnerOffsets.push_back(0u);
      lastOwner_.push_back(std::numeric_limits<uint32_t>::max());
    }
    // Edges from the same source element are processed consecutively.
    if (lastOwner_[line->second] != sourceElement) {
      if (owners_.size() >= std::numeric_limits<uint32_t>::max()) {
        throw std::length_error("BIM floor-plan edge owners exceed 32-bit indexing");
      }
      lastOwner_[line->second] = sourceElement;
      owners_.push_back({static_cast<uint32_t>(line->second), sourceElement});
      ++geometry.lineOwnerOffsets[line->second + 1u];
    }
    if (storeyLines) {
      storeyLines->insert(line->second);
    }
    if (storeyIdLines) {
      storeyIdLines->insert(line->second);
    }
  }

  FloorPlanGeometry finish(std::stop_token stop) {
    auto &offsets = geometry.lineOwnerOffsets;
    if (geometry.lines.empty()) {
      offsets.clear();
      return std::move(geometry);
    }
    for (size_t i = 1; i < offsets.size(); ++i) {
      if (i % 4096u == 0u) container::util::checkModelImportCancellation(stop);
      offsets[i] += offsets[i - 1];
    }
    auto &indices = geometry.lineOwnerIndices;
    indices.resize(owners_.size());
    std::copy_n(offsets.begin(), geometry.lines.size(), lastOwner_.begin());
    for (size_t i = 0; i < owners_.size(); ++i) {
      if (i % 4096u == 0u) container::util::checkModelImportCancellation(stop);
      const auto [line, owner] = owners_[i];
      indices[lastOwner_[line]++] = owner;
    }
    return std::move(geometry);
  }

  FloorPlanGeometry geometry;

 private:
  struct LineOwner {
    uint32_t line;
    uint32_t sourceElement;
  };
  uint32_t addPoint(const FloorPlanPointKey &key) {
    if (geometry.positions.size() >= std::numeric_limits<uint32_t>::max()) {
      throw std::length_error("BIM floor-plan vertices exceed 32-bit indexing");
    }
    const auto [point, inserted] = pointIndices_.try_emplace(
        key, static_cast<uint32_t>(geometry.positions.size()));
    if (inserted) {
      geometry.positions.emplace_back(
          static_cast<float>(static_cast<double>(key.x) / kFloorPlanQuantizationScale),
          static_cast<float>(static_cast<double>(key.y) / kFloorPlanQuantizationScale),
          static_cast<float>(static_cast<double>(key.z) / kFloorPlanQuantizationScale));
    }
    return point->second;
  }

  std::unordered_map<FloorPlanPointKey, uint32_t, FloorPlanPointKeyHash>
      pointIndices_;
  std::unordered_map<FloorPlanEdgeKey, size_t, FloorPlanEdgeKeyHash> edges_;
  std::vector<uint32_t> lastOwner_;
  std::vector<LineOwner> owners_;
};

[[nodiscard]] std::pair<FloorPlanGeometry, FloorPlanGeometry>
buildFloorPlanOverlays(const container::geometry::dotbim::Model &model,
                       std::stop_token stop,
                       const std::function<void(std::string_view)> &progress) {
  constexpr float kVerticalFaceMaxUp = 0.55f;
  constexpr float kMinSegmentLength2 = 0.000001f;
  constexpr float kMinTriangleArea2 = 0.00000001f;

  using container::geometry::dotbim::Element;
  using container::geometry::dotbim::MeshRange;
  if (model.elements.size() > std::numeric_limits<uint32_t>::max()) {
    throw std::length_error("BIM floor-plan source elements exceed 32-bit indexing");
  }
  std::unordered_map<uint32_t, const MeshRange *> rangesByMeshId;
  rangesByMeshId.reserve(model.meshRanges.size());
  for (const auto &range : model.meshRanges) {
    container::util::checkModelImportCancellation(stop);
    rangesByMeshId.emplace(range.meshId, &range);
  }

  const auto worldPosition = [&](const Element &element, uint32_t index) {
    return glm::vec3(element.transform *
                     glm::vec4(model.vertices[index].position, 1.0f));
  };
  const auto computeBaseElevation = [&](const Element &element, size_t begin,
                                        size_t end) -> std::optional<float> {
    float minY = std::numeric_limits<float>::max();
    bool found = false;
    for (size_t index = begin; index < end; ++index) {
      if ((index - begin) % 4096u == 0u) {
        container::util::checkModelImportCancellation(stop);
      }
      const uint32_t vertexIndex = model.indices[index];
      if (vertexIndex >= model.vertices.size()) {
        continue;
      }
      const glm::vec3 position = worldPosition(element, vertexIndex);
      if (isFiniteVec3(position)) {
        minY = std::min(minY, position.y);
        found = true;
      }
    }
    return found ? std::optional<float>{minY} : std::nullopt;
  };

  // A stair, vault or survey surface can extend several floors below its
  // owner. Use the storey's actual placement, already in renderer units,
  // for horizontal IFC plans. Federations qualify the STEP source ID.
  std::unordered_map<std::string_view, std::optional<float>> placedLevels;
  for (const auto &product : model.semanticProducts) {
    container::util::checkModelImportCancellation(stop);
    if (product.type != "IFCBUILDINGSTOREY")
      continue;
    const auto &id = product.isComposedOccurrence || product.guid.empty()
        ? product.sourceId : product.guid;
    if (id.empty())
      continue;
    auto [level, inserted] = placedLevels.try_emplace(id);
    if (!inserted) {
      level->second.reset(); // Duplicate identity. Keep the geometry fallback.
      continue;
    }
    if (!product.hasPlacement)
      continue;
    const auto vertical = glm::dvec3(product.transform[2]);
    const auto elevation = static_cast<float>(product.transform[3].y);
    if (std::abs(vertical.y) > 0.0 &&
        std::hypot(vertical.x, vertical.z) <= 1e-6 * std::abs(vertical.y) &&
        std::isfinite(elevation) &&
        std::abs(double(elevation)) * kFloorPlanQuantizationScale <
            double(std::numeric_limits<int64_t>::max()))
      level->second = elevation;
  }

  struct StoreyElevations {
    std::unordered_map<std::string_view, float> byId;
    float lowest = std::numeric_limits<float>::max();

    void include(std::string_view id, float elevation) {
      lowest = std::min(lowest, elevation);
      const auto [entry, inserted] = byId.try_emplace(id, elevation);
      if (!inserted) {
        entry->second = std::min(entry->second, elevation);
      }
    }

    [[nodiscard]] float elevationFor(std::string_view id) const {
      // Keep name-only elements with the identified storey when the label is
      // unambiguous. Repeated names have a separate group for each ID and for
      // any elements with no ID.
      const size_t identifiedStoreys = byId.size() - (byId.contains(std::string_view{}) ? 1u : 0u);
      return identifiedStoreys > 1u ? byId.at(id) : lowest;
    }
  };

  struct FloorPlanElement {
    const Element *element;
    const MeshRange *range;
    size_t endIndex;
    float baseElevation;
    std::string_view storeyLabel;
    const StoreyElevations *storeyElevations;
  };
  std::vector<FloorPlanElement> elements;
  std::unordered_map<std::string_view, StoreyElevations> storeyElevationsByLabel;
  for (const auto &element : model.elements) {
    container::util::checkModelImportCancellation(stop);
    if (!elementContributesToFloorPlan(element)) {
      continue;
    }
    const auto rangeIt = rangesByMeshId.find(element.meshId);
    if (rangeIt == rangesByMeshId.end()) {
      continue;
    }
    const auto &range = *rangeIt->second;
    const size_t begin = range.firstIndex;
    const size_t end = std::min(model.indices.size(),
                                begin + static_cast<size_t>(range.indexCount));
    const auto baseElevation = computeBaseElevation(element, begin, end);
    if (!baseElevation) {
      continue;
    }
    const std::string_view storeyLabel =
        element.storeyName.empty() ? element.storeyId : element.storeyName;
    StoreyElevations *storeyElevations = nullptr;
    if (!storeyLabel.empty()) {
      // References to map entries survive rehashing as more storeys are found.
      storeyElevations = &storeyElevationsByLabel[storeyLabel];
      storeyElevations->include(element.storeyId, *baseElevation);
    }
    if (begin + 2u < end) {
      elements.push_back({&element, &range, end, *baseElevation, storeyLabel,
                          storeyElevations});
    }
  }

  FloorPlanGeometryBuilder ground;
  FloorPlanGeometryBuilder elevated;
  for (const auto &projection : elements) {
    container::util::checkModelImportCancellation(stop);
    const auto &element = *projection.element;
    const auto sourceElement = static_cast<uint32_t>(projection.element - model.elements.data());
    const auto &range = *projection.range;
    const size_t begin = range.firstIndex;
    const auto placed = placedLevels.find(element.storeyId);
    const float baseElevation = placed != placedLevels.end() && placed->second
        ? *placed->second
        : projection.storeyElevations
              ? projection.storeyElevations->elevationFor(element.storeyId)
              : projection.baseElevation;
    const int64_t elevation = quantizeFloorPlanCoordinate(baseElevation);
    const float edgeVerticalTolerance =
        std::max(0.03f, range.boundsRadius * 0.0025f);
    auto *groundStorey = projection.storeyLabel.empty()
        ? nullptr : &ground.geometry.storeyLines[projection.storeyLabel];
    auto *elevatedStorey = projection.storeyLabel.empty()
        ? nullptr : &elevated.geometry.storeyLines[projection.storeyLabel];
    const auto exactStorey = [&](FloorPlanGeometry &geometry)
        -> FloorPlanGeometry::LineMembership * {
      if (element.storeyId.empty()) {
        return nullptr;
      }
      return &geometry.storeyIdLines
                  .try_emplace(element.storeyId,
                               FloorPlanGeometry::StoreyIdentity{.label = projection.storeyLabel})
                  .first->second.lines;
    };
    auto *groundStoreyId = exactStorey(ground.geometry);
    auto *elevatedStoreyId = exactStorey(elevated.geometry);
    const auto addHorizontalEdge = [&](const glm::vec3 &a, const glm::vec3 &b) {
      if (std::abs(a.y - b.y) > edgeVerticalTolerance) {
        return;
      }
      const glm::vec2 delta{a.x - b.x, a.z - b.z};
      if (glm::dot(delta, delta) <= kMinSegmentLength2) {
        return;
      }
      FloorPlanPointKey pointA{quantizeFloorPlanCoordinate(a.x), 0,
                               quantizeFloorPlanCoordinate(a.z)};
      FloorPlanPointKey pointB{quantizeFloorPlanCoordinate(b.x), 0,
                               quantizeFloorPlanCoordinate(b.z)};
      ground.addSegment(pointA, pointB, sourceElement, groundStorey, groundStoreyId);
      pointA.y = elevation;
      pointB.y = elevation;
      elevated.addSegment(pointA, pointB, sourceElement, elevatedStorey, elevatedStoreyId);
    };
    for (size_t index = begin; index + 2u < projection.endIndex; index += 3u) {
      const bool checkpoint = (index - begin) % 3072u == 0u;
      if (checkpoint) {
        container::util::checkModelImportCancellation(stop);
      }
      const uint32_t i0 = model.indices[index];
      const uint32_t i1 = model.indices[index + 1u];
      const uint32_t i2 = model.indices[index + 2u];
      if (i0 >= model.vertices.size() || i1 >= model.vertices.size() ||
          i2 >= model.vertices.size()) {
        continue;
      }

      const glm::vec3 v0 = worldPosition(element, i0);
      const glm::vec3 v1 = worldPosition(element, i1);
      const glm::vec3 v2 = worldPosition(element, i2);
      if (!isFiniteVec3(v0) || !isFiniteVec3(v1) || !isFiniteVec3(v2)) {
        continue;
      }

      const glm::vec3 normal = glm::cross(v1 - v0, v2 - v0);
      const float normalLength2 = glm::dot(normal, normal);
      if (normalLength2 <= kMinTriangleArea2) {
        continue;
      }
      const float up = normal.y * (1.0f / std::sqrt(normalLength2));
      if (std::abs(up) > kVerticalFaceMaxUp) {
        continue;
      }

      addHorizontalEdge(v0, v1);
      addHorizontalEdge(v1, v2);
      addHorizontalEdge(v2, v0);
      if (progress && checkpoint) {
        progress("Building BIM floor plans");
        container::util::checkModelImportCancellation(stop);
      }
    }
  }
  return {ground.finish(stop), elevated.finish(stop)};
}

void appendFloorPlanOverlays(
    const container::geometry::dotbim::Model &model,
    std::vector<container::geometry::Vertex> &vertices,
    std::vector<uint32_t> &indices, BimFloorPlanOverlayData &groundOverlay,
    BimFloorPlanOverlayData &elevatedOverlay, std::stop_token stop = {},
    const std::function<void(std::string_view)> &progress = {}) {
  auto [ground, elevated] = buildFloorPlanOverlays(model, stop, progress);
  container::util::checkModelImportCancellation(stop);

  // Keep ground and source-elevation geometry contiguous in the upload buffers.
  const auto checkedSize = [](size_t size, size_t count, size_t width) {
    constexpr size_t limit = std::numeric_limits<uint32_t>::max();
    if (size > limit || count > (limit - size) / width) {
      throw std::length_error("BIM floor-plan geometry exceeds 32-bit indexing");
    }
    return size + count * width;
  };
  const auto pointCount = [](const FloorPlanGeometry &geometry) {
    return geometry.lines.empty() ? size_t{0} : geometry.positions.size();
  };
  vertices.reserve(checkedSize(checkedSize(vertices.size(), pointCount(ground), 1u),
                               pointCount(elevated), 1u));
  indices.reserve(checkedSize(checkedSize(indices.size(), ground.lines.size(), 2u),
                              elevated.lines.size(), 2u));

  const auto append = [&](FloorPlanGeometry &geometry,
                          BimFloorPlanOverlayData &overlay) {
    const size_t firstVertex = vertices.size();
    const size_t firstIndex = indices.size();
    overlay.firstIndex = static_cast<uint32_t>(firstIndex);
    overlay.indexCount = 0u;
    overlay.boundsCenter = glm::vec3(0.0f);
    overlay.boundsRadius = 0.0f;
    overlay.lineOwnerOffsets = std::move(geometry.lineOwnerOffsets);
    overlay.lineOwnerIndices = std::move(geometry.lineOwnerIndices);
    if (geometry.lines.empty()) {
      return;
    }

    for (size_t i = 0; i < geometry.lines.size(); ++i) {
      if (i % 4096u == 0u) {
        container::util::checkModelImportCancellation(stop);
      }
      const auto &line = geometry.lines[i];
      indices.push_back(static_cast<uint32_t>(firstVertex + line.a));
      indices.push_back(static_cast<uint32_t>(firstVertex + line.b));
    }
    overlay.indexCount = static_cast<uint32_t>(indices.size() - firstIndex);

    glm::vec3 boundsMin(std::numeric_limits<float>::max());
    glm::vec3 boundsMax(std::numeric_limits<float>::lowest());
    for (size_t i = 0; i < geometry.positions.size(); ++i) {
      if (i % 4096u == 0u) {
        container::util::checkModelImportCancellation(stop);
      }
      container::geometry::Vertex vertex{};
      vertex.position = geometry.positions[i];
      vertex.normal = {0.0f, 1.0f, 0.0f};
      vertex.color = {1.0f, 1.0f, 1.0f};
      vertices.push_back(vertex);
      boundsMin = glm::min(boundsMin, vertex.position);
      boundsMax = glm::max(boundsMax, vertex.position);
    }
    overlay.boundsCenter = (boundsMin + boundsMax) * 0.5f;
    overlay.boundsRadius =
        std::max(glm::length(boundsMax - overlay.boundsCenter), 0.001f);
  };
  append(ground, groundOverlay);
  append(elevated, elevatedOverlay);

  const auto appendStoreys = [&](const FloorPlanGeometry &geometry,
                                BimFloorPlanOverlayData &overlay) {
    const auto appendMembership = [&](const FloorPlanGeometry::LineMembership &membership) {
      const auto [first, last] = std::minmax_element(membership.begin(), membership.end());
      size_t firstIndex = overlay.firstIndex + 2u * *first;
      // A contiguous selection can address the aggregate indices directly.
      // Disjoint selections only copy indices and preserve aggregate order.
      if (*last - *first + 1u != membership.size()) {
        firstIndex = indices.size();
        (void)checkedSize(firstIndex, membership.size(), 2u);
        std::vector<size_t> lines(membership.begin(), membership.end());
        std::ranges::sort(lines);
        for (size_t i = 0; i < lines.size(); ++i) {
          if (i % 4096u == 0u) {
            container::util::checkModelImportCancellation(stop);
          }
          const size_t source = overlay.firstIndex + 2u * lines[i];
          const uint32_t a = indices[source];
          const uint32_t b = indices[source + 1u];
          indices.push_back(a);
          indices.push_back(b);
        }
      }
      return DrawCommand{.firstIndex = static_cast<uint32_t>(firstIndex),
                         .indexCount = static_cast<uint32_t>(2u * membership.size())};
    };
    for (const auto &[storey, membership] : geometry.storeyLines) {
      container::util::checkModelImportCancellation(stop);
      if (!membership.empty()) {
        overlay.storeyDrawCommands[std::string(storey)].push_back(appendMembership(membership));
      }
    }
    for (const auto &[storeyId, group] : geometry.storeyIdLines) {
      container::util::checkModelImportCancellation(stop);
      if (group.lines.empty()) {
        continue;
      }
      const auto nameGroup = geometry.storeyLines.find(group.label);
      if (nameGroup != geometry.storeyLines.end() && nameGroup->second == group.lines) {
        // Share the selected index slice when the name and ID select the same edges.
        overlay.storeyIdDrawCommands.emplace(std::string(storeyId), overlay.commands(group.label));
      } else {
        overlay.storeyIdDrawCommands[std::string(storeyId)].push_back(
            appendMembership(group.lines));
      }
    }
  };
  appendStoreys(ground, groundOverlay);
  appendStoreys(elevated, elevatedOverlay);
}

} // namespace

namespace detail {

[[nodiscard]] size_t bimCoordinationMarkerGeometrySignatureForTesting(
    const BimCoordinationOverlayResult &overlay, float markerRadius,
    uint64_t objectDataRevision) {
  return coordinationMarkerGeometrySignature(overlay, markerRadius,
                                             objectDataRevision);
}

[[nodiscard]] size_t bimSectionPlaneVisualGeometrySignatureForTesting(
    const glm::vec4 &plane, float size, const glm::vec3 &color,
    uint64_t objectDataRevision) {
  return sectionPlaneVisualGeometrySignature(plane, size, color,
                                             objectDataRevision);
}

} // namespace detail

struct BimManager::PreparedDrawData {
  std::vector<PendingDraw> opaque;
  std::vector<PendingDraw> transparent;
  BimMetadataCatalog catalog;
  BimMetadataStorage metadata;
  BimMetadataIndex index;
  BimRelationshipGraph relationships;
  BimSpatialHierarchy spatialHierarchy;
};

BimManager::PreparedScene::PreparedScene() = default;
BimManager::PreparedScene::~PreparedScene() = default;
BimManager::PreparedScene::PreparedScene(PreparedScene &&) noexcept = default;
BimManager::PreparedScene &
BimManager::PreparedScene::operator=(PreparedScene &&) noexcept = default;

BimMetadataTableView BimManager::PreparedScene::metadata() const noexcept {
  return drawData ? BimMetadataTableView(drawData->metadata) : BimMetadataTableView{};
}

const BimRelationshipGraph &BimManager::PreparedScene::relationships() const {
  if (!drawData)
    throw std::logic_error("BIM relationship graph requires a prepared scene");
  return drawData->relationships;
}

std::array<gpu::GeometryUploadSource, 2>
BimManager::PreparedScene::geometryUploadSources() const {
  return {{{std::as_bytes(std::span(uploadVertices)), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT},
           {std::as_bytes(std::span(uploadIndices)), VK_BUFFER_USAGE_INDEX_BUFFER_BIT}}};
}

bool BimManager::PreparedScene::discardGeometryLods() {
  if (geometryLodRanges.empty()) {
    return false;
  }
  uploadIndices.resize(sourceIndexCount);
  geometryLodRanges.clear();
  return true;
}

BimManager::BimManager(std::shared_ptr<container::gpu::VulkanDevice> device,
                       container::gpu::AllocationManager &allocationManager,
                       container::gpu::PipelineManager &pipelineManager)
    : device_(std::move(device)), allocationManager_(allocationManager),
      pipelineManager_(pipelineManager),
      metadataCatalog_(std::make_unique<BimMetadataCatalog>()),
      metadataIndex_(std::make_unique<BimMetadataIndex>()),
      drawFilterState_(std::make_unique<BimDrawFilterState>()),
      statisticsCache_(std::make_unique<BimStatisticsCache>()) {}

BimManager::~BimManager() {
  // The frontend's progress renderer may already be gone during teardown.
  loadProgressCallback_ = {};
  clear();
  destroyVisibilityFrames();
  destroyViewportOcclusionResources();
  destroyDrawCompactionComputeResources();
  destroyVisibilityFilterComputeResources();
  destroyMeshletResidencyComputeResources();
}

void BimManager::enableSensorLabels(std::string sourceNamespace,
                                   std::optional<double> metersPerRendererUnit,
                                   std::optional<robotics::SensorAppearanceSettings> appearance) {
  if (sourceNamespace.empty()) {
    throw std::invalid_argument("BIM sensor labels require a source namespace");
  }
  if (metersPerRendererUnit &&
      (!std::isfinite(*metersPerRendererUnit) || *metersPerRendererUnit <= 0.0)) {
    throw std::invalid_argument("BIM sensor metres per renderer unit must be finite and positive");
  }
  if (hasScene()) {
    throw std::logic_error("Enable BIM sensor labels before loading the scene");
  }
  if (appearance)
    robotics::validateSensorAppearanceSettings(*appearance);
  sensorLabelNamespace_ = std::move(sourceNamespace);
  sensorLabelMetersPerRendererUnit_ = metersPerRendererUnit;
  sensorAppearance_ = appearance;
}

void BimManager::setLoadProgressCallback(
    std::function<void(std::string_view)> callback) {
  loadProgressCallback_ = std::move(callback);
}

void BimManager::notifyLoadProgress(std::string_view stage) const {
  if (loadProgressCallback_) {
    loadProgressCallback_(stage);
  }
}

void BimManager::clear() {
  // Clear before callbacks can render a progress frame. Geometry revisions are
  // advanced during upload, which is earlier than final draw metadata install.
  statisticsCache_->clear();
  sensorLabels_.reset();
  ++statisticsRevision_;
  ++visibilityFilterRevision_;
  notifyLoadProgress("Releasing BIM GPU resources");
  if (vertexBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(vertexBuffer_);
  }
  if (indexBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(indexBuffer_);
  }
  for (auto& buffer : objectBuffers_) allocationManager_.destroyBuffer(buffer);
  objectBuffers_.clear();
  objectSnapshots_.clear();
  objectRowRevisions_.clear();
  clearSectionClipCapGeometry({});
  clearCoordinationMarkerGeometry({});
  clearSectionPlaneVisualGeometry({});
  clearServiceRouteData();
  objectBufferCapacity_ = 0;
  vertexSlice_ = {};
  indexSlice_ = {};
  geometryAssetId_ = {};
  vertices_.clear();
  indices_.clear();
  geometryLodRanges_.clear();
  selectedGeometryLods_.clear();
  for (auto &frame : visibilityFrames_) {
    frame.geometryLodDraws.clear();
    frame.hasCoarseGeometryLods = false;
    frame.viewportCullingRequested = false;
    frame.viewportFrustumCurrent = false;
    frame.viewportOcclusionCurrent = false;
  }
  objectData_.clear();
  runtimeObjectTransforms_.clear();
  temporalRootTranslation_ = glm::vec3(0);
  if (loadProgressCallback_) {
    // Releasing thousands of property strings can itself be expensive.
    // Drain from the end so checkpoints do not add quadratic vector erases.
    while (!elementMetadata_.empty()) {
      for (size_t count = 0; count < 128 && !elementMetadata_.empty(); ++count) {
        elementMetadata_.pop_back();
      }
      notifyLoadProgress("Releasing BIM metadata");
    }
  }
  elementMetadata_.clear();
  spacesWithoutDrawableGeometry_.clear();
  spatialHierarchy_ = {};
  relationshipGraph_.clear(loadProgressCallback_
      ? std::function<void()>([this] { notifyLoadProgress("Releasing BIM relationships"); })
      : std::function<void()>{});
  objectDrawCommands_.clear();
  measurementSurfaceOccurrences_.clear();
  sourceTopologyVertexIds_.clear();
  objectDrawCommandOffsets_.clear();
  objectDrawCommandCounts_.clear();
  metadataIndex_->clear();
  metadataCatalog_->clear();
  drawFilterState_->clear();
  opaqueDrawCommands_.clear();
  opaqueSingleSidedDrawCommands_.clear();
  opaqueWindingFlippedDrawCommands_.clear();
  opaqueDoubleSidedDrawCommands_.clear();
  transparentDrawCommands_.clear();
  transparentSingleSidedDrawCommands_.clear();
  transparentWindingFlippedDrawCommands_.clear();
  transparentDoubleSidedDrawCommands_.clear();
  pointDrawLists_.clear();
  curveDrawLists_.clear();
  nativePointDrawLists_.clear();
  nativeCurveDrawLists_.clear();
  nativeCurveStrokeDrawLists_.clear();
  meshletClusterCount_ = 0;
  meshletClusters_.clear();
  objectLodMetadata_.clear();
  optimizedModelMetadata_ = {};
  derivedCacheReport_ = {};
  destroyMeshletResidencyBuffers();
  destroyVisibilityFilterBuffers();
  destroyDrawCompactionBuffers();
  floorPlanGround_ = {};
  floorPlanSourceElevation_ = {};
  floorPlanFilterCache_ = {};
  semanticColorMode_ = BimSemanticColorMode::Off;
  semanticColorIdsDirty_ = true;
  modelPath_.clear();
  loadedSourcePath_.clear();
  modelSourceFingerprints_.clear();
  modelMetersPerRendererUnit_.reset();
  openVdbOptions_.reset();
  importReport_ = {};
  ++objectDataRevision_;
  notifyLoadProgress("BIM resources released");
}

bool BimManager::hasScene() const {
  return vertexSlice_.buffer != VK_NULL_HANDLE &&
         indexSlice_.buffer != VK_NULL_HANDLE && !objectBuffers_.empty() &&
         !objectData_.empty() &&
         (!opaqueDrawCommands_.empty() ||
          !opaqueSingleSidedDrawCommands_.empty() ||
          !opaqueWindingFlippedDrawCommands_.empty() ||
          !opaqueDoubleSidedDrawCommands_.empty() ||
          !transparentDrawCommands_.empty() ||
          !transparentSingleSidedDrawCommands_.empty() ||
          !transparentWindingFlippedDrawCommands_.empty() ||
          !transparentDoubleSidedDrawCommands_.empty() ||
          hasDrawCommands(pointDrawLists_) ||
          hasDrawCommands(curveDrawLists_) ||
          hasDrawCommands(nativePointDrawLists_) ||
          hasDrawCommands(nativeCurveDrawLists_) ||
          hasDrawCommands(nativeCurveStrokeDrawLists_));
}

VkDeviceSize BimManager::objectBufferSize() const {
  return static_cast<VkDeviceSize>(sizeof(container::gpu::ObjectData) *
                                   objectBufferCapacity_);
}

void BimManager::clearSectionClipCapGeometry(const RetireOverlayReaders& retireReaders) {
  if (retireReaders && (sectionClipCapVertexBuffer_.buffer || sectionClipCapIndexBuffer_.buffer))
    retireReaders();
  if (sectionClipCapVertexBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(sectionClipCapVertexBuffer_);
  }
  if (sectionClipCapIndexBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(sectionClipCapIndexBuffer_);
  }
  sectionClipCapDrawData_ = {};
  sectionClipCapVertices_.clear();
  sectionClipCapIndices_.clear();
  sectionClipCapFilter_ = {};
  sectionClipCapCacheValid_ = false;
}

void BimManager::clearCoordinationMarkerGeometry(const RetireOverlayReaders& retireReaders) {
  if (retireReaders && (coordinationMarkerVertexBuffer_.buffer || coordinationMarkerIndexBuffer_.buffer))
    retireReaders();
  if (coordinationMarkerVertexBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(coordinationMarkerVertexBuffer_);
  }
  if (coordinationMarkerIndexBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(coordinationMarkerIndexBuffer_);
  }
  coordinationMarkerDrawData_ = {};
  coordinationMarkerVertices_.clear();
  coordinationMarkerIndices_.clear();
  coordinationMarkerGeometrySignature_ = 0u;
}

void BimManager::clearSectionPlaneVisualGeometry(const RetireOverlayReaders& retireReaders) {
  if (retireReaders && (sectionPlaneVisualVertexBuffer_.buffer || sectionPlaneVisualIndexBuffer_.buffer))
    retireReaders();
  if (sectionPlaneVisualVertexBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(sectionPlaneVisualVertexBuffer_);
  }
  if (sectionPlaneVisualIndexBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(sectionPlaneVisualIndexBuffer_);
  }
  sectionPlaneVisualDrawData_ = {};
  sectionPlaneVisualVertices_.clear();
  sectionPlaneVisualIndices_.clear();
  sectionPlaneVisualGeometrySignature_ = 0u;
}

namespace {
bool uploadBimOverlayGeometry(container::gpu::AllocationManager& allocations,
    std::span<const container::geometry::Vertex> vertices,
    std::span<const uint32_t> indices, container::gpu::AllocatedBuffer& vertexBuffer,
    container::gpu::AllocatedBuffer& indexBuffer) {
  try {
    allocations.checkSceneAssetAdmission(allocations.geometryAssetBytes(
        vertices.size_bytes(), indices.size_bytes(), false));
    vertexBuffer = allocations.uploadBuffer(std::as_bytes(vertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    indexBuffer = allocations.uploadBuffer(std::as_bytes(indices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    return true;
  } catch (const container::gpu::SceneAssetBudgetExceeded&) {
    allocations.destroyBuffer(vertexBuffer);
    allocations.destroyBuffer(indexBuffer);
    return false;
  }
}
} // namespace

void BimManager::clearServiceRouteData() {
  if (serviceRouteVertexBuffer_.buffer)
    allocationManager_.destroyBuffer(serviceRouteVertexBuffer_);
  if (serviceRouteIndexBuffer_.buffer)
    allocationManager_.destroyBuffer(serviceRouteIndexBuffer_);
  serviceRouteRanges_.clear();
  serviceRoutePoints_.clear();
  serviceRouteObjectInfos_.clear();
  serviceRouteStatistics_ = {};
}

void BimManager::installServiceRouteData(const geometry::dotbim::Model &model,
                                         std::span<const uint32_t> sourceObjects,
                                         uint32_t materialIndex) {
  if (std::ranges::none_of(model.elements, [](const auto &element) {
        return element.serviceRouteDiscipline != ServiceRouteDiscipline::None;
      })) {
    return;
  }
  struct RouteOccurrence {
    ServiceRouteDiscipline discipline{};
    bool authoredCenterline{false};
    std::vector<uint32_t> objects;
  };
  std::unordered_map<std::string, RouteOccurrence> occurrences;
  serviceRouteObjectInfos_.resize(elementMetadata_.size());
  const auto overlayObject = static_cast<uint32_t>(objectData_.size());
  std::vector<glm::vec3> points;
  for (size_t i = 0; i < model.elements.size(); ++i) {
    const auto &element = model.elements[i];
    const uint32_t sourceObject = sourceObjects[i];
    if (sourceObject >= elementMetadata_.size() ||
        element.serviceRouteDiscipline == ServiceRouteDiscipline::None) {
      continue;
    }
    // Semantic IDs identify composed occurrences even when IFC GUIDs repeat.
    auto &occurrence = occurrences[
        !element.semanticSourceId.empty() ? "s:" + element.semanticSourceId
        : !element.sourceId.empty() ? "s:" + element.sourceId
        : !element.guid.empty() ? "g:" + element.guid
        : "o:" + std::to_string(sourceObject)];
    occurrence.discipline = element.serviceRouteDiscipline;
    occurrence.objects.push_back(sourceObject);
    if (element.authoredServiceRouteSegmentPoints.empty()) {
      continue;
    }
    const auto append = [&](bool projected) {
      DrawCommand command{.objectIndex = overlayObject,
                          .firstIndex = static_cast<uint32_t>(points.size()),
                          .instanceCount = 1u};
      const auto &endpoints = element.authoredServiceRouteSegmentPoints;
      for (size_t j = 0; j + 1u < endpoints.size(); j += 2u) {
        glm::vec3 a = glm::vec3(element.transform * glm::vec4(endpoints[j], 1.0f));
        glm::vec3 b = glm::vec3(element.transform * glm::vec4(endpoints[j + 1u], 1.0f));
        if (!isFiniteVec3(a) || !isFiniteVec3(b)) {
          continue;
        }
        if (projected) {
          a = projectServiceRoutePoint(a);
          b = projectServiceRoutePoint(b);
        }
        if (a == b) {
          continue;
        }
        if (points.size() > std::numeric_limits<uint32_t>::max() - 2u) {
          throw std::length_error("BIM service route geometry exceeds 32-bit indexing");
        }
        points.push_back(a);
        points.push_back(b);
      }
      command.indexCount = static_cast<uint32_t>(points.size() - command.firstIndex);
      return command;
    };
    const auto source = append(false);
    if (source.indexCount != 0u) {
      occurrence.authoredCenterline = true;
      serviceRouteRanges_.push_back({sourceObject, element.serviceRouteDiscipline,
                                     source, append(true)});
    }
  }
  for (const auto &[key, occurrence] : occurrences) {
    auto &counts = occurrence.authoredCenterline
        ? serviceRouteStatistics_.authoredOccurrences
        : serviceRouteStatistics_.missingCenterlineOccurrences;
    ++counts[serviceRouteDisciplineIndex(occurrence.discipline)];
    for (const uint32_t objectIndex : occurrence.objects) {
      serviceRouteObjectInfos_[objectIndex] = {
          occurrence.discipline, occurrence.authoredCenterline};
    }
  }
  if (points.empty()) {
    return;
  }

  std::vector<geometry::Vertex> vertices;
  std::vector<uint32_t> indices;
  vertices.reserve(points.size());
  indices.reserve(points.size());
  for (const auto &point : points) {
    geometry::Vertex vertex{};
    vertex.position = point;
    vertex.normal = {0.0f, 1.0f, 0.0f};
    vertex.color = {1.0f, 1.0f, 1.0f};
    indices.push_back(static_cast<uint32_t>(vertices.size()));
    vertices.push_back(vertex);
  }
  if (!uploadBimOverlayGeometry(allocationManager_, vertices, indices,
                                serviceRouteVertexBuffer_, serviceRouteIndexBuffer_)) {
    serviceRouteRanges_.clear();
    container::log::ContainerLogger::instance().renderer()->warn(
        "BIM service routes could not fit the scene asset budget");
    return;
  }
  serviceRoutePoints_ = std::move(points);
  // The route vertices are imported-world positions. A plain overlay object
  // applies scene translation without inheriting a pipe's surface material.
  auto object = makeObjectData(glm::mat4(1.0f), materialIndex, true, glm::vec3(0.0f), 0.0f);
  const uint64_t temporalIdentity = nextTemporalObjectId_++;
  object.temporalInfo.z = static_cast<uint32_t>(temporalIdentity);
  object.temporalInfo.w = static_cast<uint32_t>(temporalIdentity >> 32u);
  objectData_.push_back(object);
  objectDrawCommandOffsets_.push_back(static_cast<uint32_t>(objectDrawCommands_.size()));
  objectDrawCommandCounts_.push_back(0u);
}

bool BimManager::rebuildCoordinationMarkerGeometry(
    const BimCoordinationOverlayResult &overlay,
    const RetireOverlayReaders& retireReaders, float markerRadius) {
  if (overlay.markers.empty() || objectData_.empty()) {
    clearCoordinationMarkerGeometry(retireReaders);
    return false;
  }

  const size_t signature =
      coordinationMarkerGeometrySignature(overlay, markerRadius,
                                          objectDataRevision_);
  if (coordinationMarkerGeometrySignature_ == signature &&
      coordinationMarkerDrawData_.valid()) {
    return true;
  }

  clearCoordinationMarkerGeometry(retireReaders);

  const auto primitives =
      buildBimCoordinationOverlayMarkerWirePrimitives(overlay.markers,
                                                      markerRadius);
  auto markerObjectIndex =
      [this](const BimCoordinationOverlayMarkerWirePrimitive &primitive) {
        if (primitive.primaryObjectIndex < objectData_.size()) {
          return primitive.primaryObjectIndex;
        }
        if (primitive.secondaryObjectIndex < objectData_.size()) {
          return primitive.secondaryObjectIndex;
        }
        return 0u;
      };
  auto transformToObjectLocal = [this](uint32_t objectIndex,
                                       const glm::vec3 &worldPosition) {
    if (objectIndex >= objectData_.size()) {
      return std::optional<glm::vec3>{};
    }
    const glm::mat4 inverseModel = glm::inverse(objectData_[objectIndex].model);
    if (!isFiniteMat4(inverseModel)) {
      return std::optional<glm::vec3>{};
    }
    const glm::vec3 localPosition =
        glm::vec3(inverseModel * glm::vec4(worldPosition, 1.0f));
    if (!isFiniteVec3(localPosition)) {
      return std::optional<glm::vec3>{};
    }
    return std::optional<glm::vec3>{localPosition};
  };

  for (const BimCoordinationOverlayMarkerWirePrimitive &primitive :
       primitives) {
    const uint32_t objectIndex = markerObjectIndex(primitive);
    const uint32_t baseVertex = static_cast<uint32_t>(std::min<size_t>(
        coordinationMarkerVertices_.size(),
        std::numeric_limits<uint32_t>::max()));
    const uint32_t baseIndex = static_cast<uint32_t>(std::min<size_t>(
        coordinationMarkerIndices_.size(),
        std::numeric_limits<uint32_t>::max()));

    bool primitiveValid = !primitive.positions.empty() &&
                          !primitive.indices.empty();
    for (const glm::vec3 &worldPosition : primitive.positions) {
      const std::optional<glm::vec3> localPosition =
          transformToObjectLocal(objectIndex, worldPosition);
      if (!localPosition) {
        primitiveValid = false;
        break;
      }
      container::geometry::Vertex vertex{};
      vertex.position = *localPosition;
      vertex.color = primitive.color;
      coordinationMarkerVertices_.push_back(vertex);
    }
    if (!primitiveValid) {
      coordinationMarkerVertices_.resize(baseVertex);
      continue;
    }

    for (uint32_t index : primitive.indices) {
      coordinationMarkerIndices_.push_back(baseVertex + index);
    }
    DrawCommand command{.objectIndex = objectIndex,
                        .firstIndex = baseIndex,
                        .indexCount = static_cast<uint32_t>(
                            coordinationMarkerIndices_.size() - baseIndex),
                        .instanceCount = 1u};
    if (primitive.kind == BimCoordinationOverlayKind::Clash) {
      coordinationMarkerDrawData_.clashDrawCommands.push_back(command);
    } else if (primitive.kind == BimCoordinationOverlayKind::IssuePin) {
      coordinationMarkerDrawData_.issuePinDrawCommands.push_back(command);
    }
  }

  if (coordinationMarkerVertices_.empty() ||
      coordinationMarkerIndices_.empty()) {
    clearCoordinationMarkerGeometry(retireReaders);
    return false;
  }

  const VkDeviceSize vertexBufferSize = static_cast<VkDeviceSize>(
      sizeof(container::geometry::Vertex) * coordinationMarkerVertices_.size());
  const VkDeviceSize indexBufferSize = static_cast<VkDeviceSize>(
      sizeof(uint32_t) * coordinationMarkerIndices_.size());
  if (!uploadBimOverlayGeometry(allocationManager_, coordinationMarkerVertices_,
      coordinationMarkerIndices_, coordinationMarkerVertexBuffer_, coordinationMarkerIndexBuffer_)) {
    clearCoordinationMarkerGeometry(retireReaders);
    return false;
  }
  coordinationMarkerDrawData_.vertexSlice = container::gpu::BufferSlice{
      coordinationMarkerVertexBuffer_.buffer, 0, vertexBufferSize};
  coordinationMarkerDrawData_.indexSlice = container::gpu::BufferSlice{
      coordinationMarkerIndexBuffer_.buffer, 0, indexBufferSize};
  coordinationMarkerDrawData_.indexType = VK_INDEX_TYPE_UINT32;
  coordinationMarkerGeometrySignature_ = signature;
  return coordinationMarkerDrawData_.valid();
}

bool BimManager::rebuildSectionPlaneVisualGeometry(glm::vec4 plane, float size,
                                                   glm::vec3 color,
                                                   const RetireOverlayReaders& retireReaders) {
  if (objectData_.empty()) {
    clearSectionPlaneVisualGeometry(retireReaders);
    return false;
  }

  glm::vec3 normal{plane.x, plane.y, plane.z};
  const float normalLength = glm::length(normal);
  if (!std::isfinite(normalLength) || normalLength <= 0.0001f ||
      !std::isfinite(plane.w)) {
    clearSectionPlaneVisualGeometry(retireReaders);
    return false;
  }
  normal /= normalLength;
  plane = glm::vec4(normal, plane.w / normalLength);
  size = std::clamp(size, 0.1f, 100000.0f);
  if (!isFiniteVec3(color)) {
    color = {0.12f, 0.62f, 1.0f};
  }

  const size_t signature =
      sectionPlaneVisualGeometrySignature(plane, size, color,
                                          objectDataRevision_);
  if (sectionPlaneVisualGeometrySignature_ == signature &&
      sectionPlaneVisualDrawData_.valid()) {
    return true;
  }

  clearSectionPlaneVisualGeometry(retireReaders);

  const glm::vec3 center = -normal * plane.w;
  const glm::vec3 helper =
      std::abs(normal.y) < 0.9f ? glm::vec3{0.0f, 1.0f, 0.0f}
                                : glm::vec3{1.0f, 0.0f, 0.0f};
  const glm::vec3 tangent = glm::normalize(glm::cross(helper, normal));
  const glm::vec3 bitangent = glm::normalize(glm::cross(normal, tangent));
  if (!isFiniteVec3(center) || !isFiniteVec3(tangent) ||
      !isFiniteVec3(bitangent)) {
    clearSectionPlaneVisualGeometry(retireReaders);
    return false;
  }

  const uint32_t objectIndex = 0u;
  const glm::mat4 inverseModel = glm::inverse(objectData_[objectIndex].model);
  if (!isFiniteMat4(inverseModel)) {
    clearSectionPlaneVisualGeometry(retireReaders);
    return false;
  }

  constexpr uint32_t kGridSegments = 12u;
  sectionPlaneVisualVertices_.reserve(
      static_cast<size_t>(kGridSegments + 1u) *
      static_cast<size_t>(kGridSegments + 1u));
  sectionPlaneVisualIndices_.reserve(static_cast<size_t>(kGridSegments) *
                                     static_cast<size_t>(kGridSegments) * 12u);
  const float halfSize = size * 0.5f;
  for (uint32_t y = 0u; y <= kGridSegments; ++y) {
    const float v = static_cast<float>(y) / static_cast<float>(kGridSegments);
    for (uint32_t x = 0u; x <= kGridSegments; ++x) {
      const float u = static_cast<float>(x) / static_cast<float>(kGridSegments);
      const glm::vec3 worldPosition =
          center + tangent * ((u * 2.0f - 1.0f) * halfSize) +
          bitangent * ((v * 2.0f - 1.0f) * halfSize);
      const glm::vec3 localPosition =
          glm::vec3(inverseModel * glm::vec4(worldPosition, 1.0f));
      if (!isFiniteVec3(localPosition)) {
        clearSectionPlaneVisualGeometry(retireReaders);
        return false;
      }
      container::geometry::Vertex vertex{};
      vertex.position = localPosition;
      vertex.normal = normal;
      vertex.color = color;
      sectionPlaneVisualVertices_.push_back(vertex);
    }
  }

  const uint32_t rowStride = kGridSegments + 1u;
  for (uint32_t y = 0u; y < kGridSegments; ++y) {
    for (uint32_t x = 0u; x < kGridSegments; ++x) {
      const uint32_t i0 = y * rowStride + x;
      const uint32_t i1 = i0 + 1u;
      const uint32_t i2 = i0 + rowStride;
      const uint32_t i3 = i2 + 1u;
      // Show the grid from either side of the cut. The wireframe pipelines
      // cull the opposite winding, so each triangle blends only once.
      sectionPlaneVisualIndices_.insert(sectionPlaneVisualIndices_.end(),
                                        {i0, i2, i1, i1, i2, i3,
                                         i0, i1, i2, i1, i3, i2});
    }
  }

  const VkDeviceSize vertexBufferSize = static_cast<VkDeviceSize>(
      sizeof(container::geometry::Vertex) * sectionPlaneVisualVertices_.size());
  const VkDeviceSize indexBufferSize = static_cast<VkDeviceSize>(
      sizeof(uint32_t) * sectionPlaneVisualIndices_.size());
  if (!uploadBimOverlayGeometry(allocationManager_, sectionPlaneVisualVertices_,
      sectionPlaneVisualIndices_, sectionPlaneVisualVertexBuffer_, sectionPlaneVisualIndexBuffer_)) {
    clearSectionPlaneVisualGeometry(retireReaders);
    return false;
  }
  sectionPlaneVisualDrawData_.vertexSlice = container::gpu::BufferSlice{
      sectionPlaneVisualVertexBuffer_.buffer, 0, vertexBufferSize};
  sectionPlaneVisualDrawData_.indexSlice = container::gpu::BufferSlice{
      sectionPlaneVisualIndexBuffer_.buffer, 0, indexBufferSize};
  sectionPlaneVisualDrawData_.indexType = VK_INDEX_TYPE_UINT32;
  sectionPlaneVisualDrawData_.drawCommands.push_back(
      DrawCommand{.objectIndex = objectIndex,
                  .firstIndex = 0u,
                  .indexCount = static_cast<uint32_t>(
                      std::min<size_t>(sectionPlaneVisualIndices_.size(),
                                       std::numeric_limits<uint32_t>::max())),
                  .instanceCount = 1u});
  sectionPlaneVisualGeometrySignature_ = signature;
  return sectionPlaneVisualDrawData_.valid();
}

bool BimManager::rebuildSectionClipCapGeometry(
    const BimSectionCapBuildOptions &options, const RetireOverlayReaders &retireReaders,
    const BimDrawFilter &filter) {
  auto visibility = filter;
  const bool budgetUsesSelection = filter.drawBudgetEnabled && filter.drawBudgetMaxObjects > 0u;
  if (!filter.hideSelection && !filter.isolateSelection && !budgetUsesSelection)
    visibility.selectedObjectIndex = std::numeric_limits<uint32_t>::max();
  if (sectionClipCapCacheValid_ && sectionClipCapMetadataRevision_ == metadataRevision() &&
      sameSectionCapBuildOptions(sectionClipCapBuildOptions_, options) &&
      bimDrawFiltersEqual(sectionClipCapFilter_, visibility)) {
    return sectionClipCapDrawData_.valid();
  }
  clearSectionClipCapGeometry(retireReaders);
  if (vertices_.empty() || indices_.empty() || objectData_.empty() ||
      objectDrawCommands_.empty()) {
    return false;
  }

  auto appendGeneratedMesh = [this](const BimSectionCapGeneratedMesh &mesh,
                                    uint32_t objectIndex) {
    const uint32_t baseVertex = static_cast<uint32_t>(std::min<size_t>(
        sectionClipCapVertices_.size(), std::numeric_limits<uint32_t>::max()));
    const uint32_t baseIndex = static_cast<uint32_t>(std::min<size_t>(
        sectionClipCapIndices_.size(), std::numeric_limits<uint32_t>::max()));
    sectionClipCapVertices_.insert(sectionClipCapVertices_.end(),
                                   mesh.vertices.begin(), mesh.vertices.end());
    sectionClipCapIndices_.reserve(sectionClipCapIndices_.size() +
                                   mesh.indices.size());
    for (uint32_t index : mesh.indices) {
      sectionClipCapIndices_.push_back(baseVertex + index);
    }
    auto appendCommands = [baseIndex](const std::vector<DrawCommand> &source,
                                      std::vector<DrawCommand> &target) {
      target.reserve(target.size() + source.size());
      for (DrawCommand command : source) {
        command.firstIndex += baseIndex;
        target.push_back(command);
      }
    };
    appendCommands(mesh.fillDrawCommands,
                   sectionClipCapDrawData_.fillDrawCommands);
    appendCommands(mesh.hatchDrawCommands,
                   sectionClipCapDrawData_.hatchDrawCommands);
    sectionClipCapDrawData_.fillDrawStyles.insert(
        sectionClipCapDrawData_.fillDrawStyles.end(),
        mesh.fillDrawStyles.begin(), mesh.fillDrawStyles.end());
    sectionClipCapDrawData_.hatchDrawStyles.insert(
        sectionClipCapDrawData_.hatchDrawStyles.end(),
        mesh.hatchDrawStyles.begin(), mesh.hatchDrawStyles.end());
    sectionClipCapDrawData_.sectionMarkerLines.insert(
        sectionClipCapDrawData_.sectionMarkerLines.end(),
        mesh.sectionMarkerLines.begin(), mesh.sectionMarkerLines.end());
    auto appendSectionMarkerGeometry =
        [this, objectIndex](const BimSectionMarkerLine &marker) {
          if (objectIndex >= objectData_.size() || !isFiniteVec3(marker.a) ||
              !isFiniteVec3(marker.b) || !isFiniteVec3(marker.color)) {
            return;
          }

          const glm::vec3 line = marker.b - marker.a;
          const float lineLength = glm::length(line);
          if (!std::isfinite(lineLength) || lineLength <= 0.0001f) {
            return;
          }

          const uint32_t baseVertex = static_cast<uint32_t>(std::min<size_t>(
              sectionClipCapVertices_.size(),
              std::numeric_limits<uint32_t>::max()));
          const uint32_t firstIndex = static_cast<uint32_t>(std::min<size_t>(
              sectionClipCapIndices_.size(),
              std::numeric_limits<uint32_t>::max()));

          auto pushVertex = [&](const glm::vec3 &position) {
            container::geometry::Vertex vertex{};
            vertex.position = position;
            vertex.color = marker.color;
            sectionClipCapVertices_.push_back(vertex);
            return static_cast<uint32_t>(
                sectionClipCapVertices_.size() - 1u);
          };
          auto pushSegment = [&](const glm::vec3 &a, const glm::vec3 &b) {
            const uint32_t ia = pushVertex(a);
            const uint32_t ib = pushVertex(b);
            sectionClipCapIndices_.push_back(ia);
            sectionClipCapIndices_.push_back(ib);
          };

          pushSegment(marker.a, marker.b);

          const glm::vec3 direction = line / lineLength;
          const glm::vec3 reference =
              std::abs(direction.y) < 0.9f ? glm::vec3{0.0f, 1.0f, 0.0f}
                                           : glm::vec3{1.0f, 0.0f, 0.0f};
          glm::vec3 side = glm::cross(direction, reference);
          const float sideLength = glm::length(side);
          if (std::isfinite(sideLength) && sideLength > 0.0001f) {
            side /= sideLength;
          } else {
            side = {0.0f, 0.0f, 1.0f};
          }
          const float arrowLength =
              std::clamp(lineLength * 0.08f, 0.05f, 1.0f);
          const float arrowWidth = arrowLength * 0.45f;
          auto pushArrow = [&](const glm::vec3 &tip,
                               const glm::vec3 &inwardDirection) {
            const glm::vec3 wingCenter = tip + inwardDirection * arrowLength;
            pushSegment(tip, wingCenter + side * arrowWidth);
            pushSegment(tip, wingCenter - side * arrowWidth);
          };
          if (marker.startArrow) {
            pushArrow(marker.a, direction);
          }
          if (marker.endArrow) {
            pushArrow(marker.b, -direction);
          }

          const uint32_t indexCount = static_cast<uint32_t>(
              sectionClipCapIndices_.size() - firstIndex);
          if (indexCount == 0u) {
            sectionClipCapVertices_.resize(baseVertex);
            return;
          }

          sectionClipCapDrawData_.hatchDrawCommands.push_back(DrawCommand{
              .objectIndex = objectIndex,
              .firstIndex = firstIndex,
              .indexCount = indexCount,
              .instanceCount = 1u,
          });
          sectionClipCapDrawData_.hatchDrawStyles.push_back(
              BimSectionCapDrawStyle{
                  .objectIndex = objectIndex,
                  .materialIndex = kInvalidBimSectionCapMaterialIndex,
                  .fillColor = marker.color,
                  .fillOpacity = 1.0f,
                  .hatchSpacing = 0.0f,
                  .hatchAngleRadians = 0.0f,
                  .hatchColor = marker.color,
                  .lineWidth = marker.lineWidth,
              });
        };
    for (const BimSectionMarkerLine &marker : mesh.sectionMarkerLines) {
      appendSectionMarkerGeometry(marker);
    }
  };

  BimSectionCapBuilder sectionCapBuilder;
  std::vector<BimSectionCapTriangle> triangles;
  const auto filterInputs = drawFilterStateInputs();
  for (uint32_t objectIndex = 0u; objectIndex < elementMetadata_.size();
       ++objectIndex) {
    const BimElementMetadataView &metadata = elementMetadata_[objectIndex];
    if (metadata.geometryKind != BimGeometryKind::Mesh ||
        objectIndex >= objectData_.size() ||
        objectIndex >= objectDrawCommandOffsets_.size() ||
        objectIndex >= objectDrawCommandCounts_.size() ||
        !drawFilterState_->objectMatchesFilter(objectIndex, visibility, filterInputs)) {
      continue;
    }

    const glm::mat4 localPlaneTransform =
        glm::transpose(objectData_[objectIndex].model);
    const glm::vec4 localPlane = localPlaneTransform * options.sectionPlane;
    BimSectionCapBuildOptions localOptions = options;
    localOptions.sectionPlane = normalizedSectionCapPlane(localPlane);
    localOptions.clipPlaneCount = std::min<uint32_t>(
        options.clipPlaneCount,
        static_cast<uint32_t>(localOptions.clipPlanes.size()));
    for (uint32_t planeIndex = 0; planeIndex < localOptions.clipPlaneCount;
         ++planeIndex) {
      localOptions.clipPlanes[planeIndex] = normalizedSectionCapPlane(
          localPlaneTransform * options.clipPlanes[planeIndex]);
    }

    triangles.clear();
    const uint32_t commandOffset = objectDrawCommandOffsets_[objectIndex];
    const uint32_t commandCount = objectDrawCommandCounts_[objectIndex];
    const uint32_t commandEnd =
        std::min<uint32_t>(static_cast<uint32_t>(objectDrawCommands_.size()),
                           commandOffset + commandCount);
    for (uint32_t commandIndex = commandOffset; commandIndex < commandEnd;
         ++commandIndex) {
      const DrawCommand &command = objectDrawCommands_[commandIndex];
      const uint32_t indexEnd =
          std::min<uint32_t>(static_cast<uint32_t>(indices_.size()),
                             command.firstIndex + command.indexCount);
      for (uint32_t index = command.firstIndex; index + 2u < indexEnd;
           index += 3u) {
        const uint32_t i0 = indices_[index];
        const uint32_t i1 = indices_[index + 1u];
        const uint32_t i2 = indices_[index + 2u];
        if (i0 >= vertices_.size() || i1 >= vertices_.size() ||
            i2 >= vertices_.size()) {
          continue;
        }
        triangles.push_back(BimSectionCapTriangle{
            .objectIndex = objectIndex,
            .materialIndex = metadata.materialIndex,
            .p0 = vertices_[i0].position,
            .p1 = vertices_[i1].position,
            .p2 = vertices_[i2].position,
        });
      }
    }

    const BimSectionCapGeneratedMesh generated =
        sectionCapBuilder.build(triangles, localOptions);
    if (generated.valid()) {
      appendGeneratedMesh(generated, objectIndex);
    }
  }

  // An unchanged plane and filter can legitimately have no visible caps.
  sectionClipCapBuildOptions_ = options;
  sectionClipCapFilter_ = std::move(visibility);
  sectionClipCapMetadataRevision_ = metadataRevision();
  sectionClipCapCacheValid_ = true;
  if (sectionClipCapVertices_.empty() || sectionClipCapIndices_.empty()) {
    return false;
  }

  const VkDeviceSize vertexBufferSize = static_cast<VkDeviceSize>(
      sizeof(container::geometry::Vertex) * sectionClipCapVertices_.size());
  const VkDeviceSize indexBufferSize = static_cast<VkDeviceSize>(
      sizeof(uint32_t) * sectionClipCapIndices_.size());
  if (!uploadBimOverlayGeometry(allocationManager_, sectionClipCapVertices_,
      sectionClipCapIndices_, sectionClipCapVertexBuffer_, sectionClipCapIndexBuffer_)) {
    clearSectionClipCapGeometry(retireReaders);
    return false;
  }
  sectionClipCapDrawData_.vertexSlice = container::gpu::BufferSlice{
      sectionClipCapVertexBuffer_.buffer, 0, vertexBufferSize};
  sectionClipCapDrawData_.indexSlice = container::gpu::BufferSlice{
      sectionClipCapIndexBuffer_.buffer, 0, indexBufferSize};
  return sectionClipCapDrawData_.valid();
}

std::optional<BimElementMetadataView>
BimManager::metadataForObject(uint32_t objectIndex) const {
  if (objectIndex >= elementMetadata_.size()) {
    return std::nullopt;
  }
  auto metadata = elementMetadata_[objectIndex];
  metadata.bounds = runtimeObjectTransforms_.boundsForObject(
      objectIndex, metadata.bounds, temporalRootTranslation_);
  return metadata;
}

BimCoordinationOverlayResult BimManager::buildCoordinationOverlay(
    const BimCoordinationOverlayBuildOptions &options,
    std::span<const BimCoordinationOverlayClashPair> clashPairs,
    std::span<const BimCoordinationOverlayIssuePin> issuePins) const {
  std::vector<BimCoordinationOverlayElement> elements;
  elements.reserve(elementMetadata_.size());
  for (uint32_t index = 0; index < elementMetadata_.size(); ++index) {
    const auto metadata = *metadataForObject(index);
    BimCoordinationOverlayBounds bounds{};
    if (metadata.bounds.valid) {
      bounds = {.min = metadata.bounds.min,
                .max = metadata.bounds.max,
                .valid = true};
    }
    elements.push_back({.objectIndex = metadata.objectIndex,
                        .ifcClass = std::string(metadata.type),
                        .type = std::string(metadata.objectType),
                        .name = std::string(metadata.displayName),
                        .guid = std::string(metadata.guid),
                        .bounds = bounds});
  }

  auto firstValidObjectIndex = [this](std::span<const uint32_t> objectIndices) {
    for (uint32_t objectIndex : objectIndices) {
      if (objectIndex < objectData_.size()) {
        return objectIndex;
      }
    }
    return kInvalidBimCoordinationOverlayObjectIndex;
  };
  auto resolveIssuePinObjectIndex =
      [&](const BimCoordinationOverlayIssuePin &pin) {
        if (isFederatedBimSourceId(pin.sourceId)) {
          for (const uint32_t objectIndex : objectIndicesForSourceId(pin.sourceId)) {
            const auto metadata = metadataForObject(objectIndex);
            if (metadata && (pin.ifcGuid.empty() || metadata->guid == pin.ifcGuid))
              return objectIndex;
          }
          return kInvalidBimCoordinationOverlayObjectIndex;
        }
        if (!elementMetadata_.empty() && isFederatedBimSourceId(elementMetadata_[0].sourceId))
          return kInvalidBimCoordinationOverlayObjectIndex;
        if (pin.primaryObjectIndex < objectData_.size()) {
          return pin.primaryObjectIndex;
        }
        if (!pin.ifcGuid.empty()) {
          const uint32_t objectIndex =
              firstValidObjectIndex(objectIndicesForGuid(pin.ifcGuid));
          if (objectIndex != kInvalidBimCoordinationOverlayObjectIndex) {
            return objectIndex;
          }
        }
        if (!pin.sourceId.empty()) {
          const uint32_t objectIndex =
              firstValidObjectIndex(objectIndicesForSourceId(pin.sourceId));
          if (objectIndex != kInvalidBimCoordinationOverlayObjectIndex) {
            return objectIndex;
          }
        }
        return pin.primaryObjectIndex;
      };
  std::vector<BimCoordinationOverlayIssuePin> resolvedIssuePins;
  resolvedIssuePins.reserve(issuePins.size());
  for (const BimCoordinationOverlayIssuePin &pin : issuePins) {
    BimCoordinationOverlayIssuePin resolved = pin;
    resolved.primaryObjectIndex = resolveIssuePinObjectIndex(pin);
    resolvedIssuePins.push_back(std::move(resolved));
  }

  return buildBimCoordinationOverlay({.elements = elements,
                                      .clashPairs = clashPairs,
                                      .issuePins = resolvedIssuePins,
                                      .options = options});
}

std::span<const uint32_t>
BimManager::objectIndicesForGuid(std::string_view guid) const {
  return metadataIndex_->objectIndicesForGuid(guid);
}

std::span<const uint32_t>
BimManager::objectIndicesForSourceId(std::string_view sourceId) const {
  return metadataIndex_->objectIndicesForSourceId(sourceId);
}

BimElementBounds
BimManager::elementBoundsForObject(uint32_t objectIndex) const {
  const auto metadata = metadataForObject(objectIndex);
  const auto guidObjects = metadata && !metadata->guid.empty()
      ? objectIndicesForGuid(metadata->guid) : std::span<const uint32_t>{};
  const bool qualifySource = metadata && !metadata->sourceId.empty() &&
      std::ranges::any_of(guidObjects, [&](uint32_t index) {
        const auto candidate = metadataForObject(index);
        return candidate && !candidate->sourceId.empty() && candidate->sourceId != metadata->sourceId;
      });
  const auto occurrence = qualifySource ? measurementSurfaceOccurrenceForObject(objectIndex) : UINT32_MAX;
  const auto matchesSource = [&](const BimElementMetadataView &candidate) {
    return !qualifySource || candidate.sourceId == metadata->sourceId ||
        (candidate.sourceId.empty() && occurrence != UINT32_MAX &&
         measurementSurfaceOccurrenceForObject(candidate.objectIndex) == occurrence);
  };
  if (metadata) {
    glm::vec3 boundsMin{0.0f};
    glm::vec3 boundsMax{0.0f};
    bool hasBounds = false;

    auto includeIndexedBounds = [&](std::span<const uint32_t> objectIndices) {
      for (uint32_t candidateObjectIndex : objectIndices) {
        if (const auto candidate = metadataForObject(candidateObjectIndex);
            candidate && matchesSource(*candidate)) {
          includeBoundsBox(candidate->bounds, boundsMin, boundsMax, hasBounds);
        }
      }
    };

    if (isFederatedBimSourceId(metadata->sourceId)) {
      includeIndexedBounds(objectIndicesForSourceId(metadata->sourceId));
    } else if (!metadata->guid.empty()) {
      includeIndexedBounds(guidObjects);
    } else if (!metadata->sourceId.empty()) {
      includeIndexedBounds(objectIndicesForSourceId(metadata->sourceId));
    } else {
      includeBoundsBox(metadata->bounds, boundsMin, boundsMax, hasBounds);
    }
    if (hasBounds) {
      BimElementBounds bounds{};
      bounds.valid = true;
      bounds.min = boundsMin;
      bounds.max = boundsMax;
      bounds.center = (boundsMin + boundsMax) * 0.5f;
      bounds.size = boundsMax - boundsMin;
      bounds.radius = glm::length(bounds.size) * 0.5f;
      bounds.floorElevation = boundsMin.y;
      return bounds;
    }
  }

  BimElementBounds bounds{};
  std::vector<DrawCommand> commands;
  collectDrawCommandsForObject(objectIndex, commands);

  glm::vec3 boundsMin{0.0f};
  glm::vec3 boundsMax{0.0f};
  bool hasBounds = false;
  for (const DrawCommand &command : commands) {
    if (command.firstIndex >= indices_.size()) {
      continue;
    }
    const size_t firstIndex = command.firstIndex;
    const size_t indexCount = std::min(static_cast<size_t>(command.indexCount),
                                       indices_.size() - firstIndex);
    const size_t endIndex = firstIndex + indexCount;
    const uint32_t instanceCount = std::max(command.instanceCount, 1u);
    for (uint32_t instanceOffset = 0u; instanceOffset < instanceCount;
         ++instanceOffset) {
      if (command.objectIndex >
          std::numeric_limits<uint32_t>::max() - instanceOffset) {
        break;
      }
      const uint32_t commandObjectIndex = command.objectIndex + instanceOffset;
      if (commandObjectIndex >= objectData_.size()) {
        continue;
      }
      if (qualifySource) {
        const auto candidate = metadataForObject(commandObjectIndex);
        if (!candidate || !matchesSource(*candidate)) continue;
      }
      const glm::mat4 &model = objectData_[commandObjectIndex].model;
      for (size_t index = firstIndex; index < endIndex; ++index) {
        const uint32_t vertexIndex = indices_[index];
        if (vertexIndex >= vertices_.size()) {
          continue;
        }
        const glm::vec3 worldPosition =
            glm::vec3(model * glm::vec4(vertices_[vertexIndex].position, 1.0f));
        includeBoundsPoint(worldPosition, boundsMin, boundsMax, hasBounds);
      }
    }
  }

  if (!hasBounds && objectIndex < objectData_.size()) {
    const glm::vec4 sphere = objectData_[objectIndex].boundingSphere;
    const glm::vec3 center{sphere.x, sphere.y, sphere.z};
    const float radius = std::max(sphere.w, 0.0f);
    if (isFiniteVec3(center) && std::isfinite(radius)) {
      includeBoundsPoint(center - glm::vec3(radius), boundsMin, boundsMax,
                         hasBounds);
      includeBoundsPoint(center + glm::vec3(radius), boundsMin, boundsMax,
                         hasBounds);
    }
  }

  if (!hasBounds) {
    return bounds;
  }
  bounds.valid = true;
  bounds.min = boundsMin;
  bounds.max = boundsMax;
  bounds.center = (boundsMin + boundsMax) * 0.5f;
  bounds.size = boundsMax - boundsMin;
  bounds.radius = glm::length(bounds.size) * 0.5f;
  bounds.floorElevation = boundsMin.y;
  return bounds;
}

const std::vector<std::string> &BimManager::elementTypes() const {
  return metadataCatalog_->types();
}

const std::vector<std::string> &BimManager::elementStoreys() const {
  return metadataCatalog_->storeys();
}

const std::vector<std::string> &BimManager::elementMaterials() const {
  return metadataCatalog_->materials();
}

const std::vector<std::string> &BimManager::elementDisciplines() const {
  return metadataCatalog_->disciplines();
}

const std::vector<std::string> &BimManager::elementPhases() const {
  return metadataCatalog_->phases();
}

const std::vector<std::string> &BimManager::elementFireRatings() const {
  return metadataCatalog_->fireRatings();
}

const std::vector<std::string> &BimManager::elementLoadBearingValues() const {
  return metadataCatalog_->loadBearingValues();
}

const std::vector<std::string> &BimManager::elementStatuses() const {
  return metadataCatalog_->statuses();
}

const std::vector<BimStoreyRange> &BimManager::elementStoreyRanges() const {
  return metadataCatalog_->storeyRanges();
}

const BimModelUnitMetadata &BimManager::modelUnitMetadata() const {
  return metadataCatalog_->modelUnitMetadata();
}

const BimModelGeoreferenceMetadata &
BimManager::modelGeoreferenceMetadata() const {
  return metadataCatalog_->modelGeoreferenceMetadata();
}

BimFloorPlanDrawView BimManager::floorPlanDraws(bool sourceElevation,
                                              const BimDrawFilter &filter) const {
  const auto &overlay = sourceElevation ? floorPlanSourceElevation_ : floorPlanGround_;
  auto visibility = filter;
  visibility.drawBudgetEnabled = false;
  visibility.drawBudgetMaxObjects = 0u;
  if (!visibility.hideSelection && !visibility.isolateSelection)
    visibility.selectedObjectIndex = std::numeric_limits<uint32_t>::max();
  const bool filterStorey = visibility.storeyFilterEnabled;
  visibility.storeyFilterEnabled = false;
  if (!visibility.active() || overlay.drawCommands.empty()) {
    return {overlay.commands(filterStorey ? filter.storey : std::string_view{},
                             filterStorey ? filter.storeyId : std::string_view{}), {}};
  }
  visibility.storeyFilterEnabled = filterStorey;

  auto &cache = floorPlanFilterCache_[sourceElevation ? 1u : 0u];
  if (cache.draws && cache.metadataRevision == metadataRevision() && cache.filter == visibility) {
    return {*cache.draws, cache.draws};
  }

  auto draws = std::make_shared<std::vector<DrawCommand>>();
  constexpr uint8_t unchecked = 2u;
  std::vector<uint8_t> ownerVisibility(elementMetadata_.size(), unchecked);
  const auto inputs = drawFilterStateInputs();
  const auto visible = [&](uint32_t object) {
    if (object >= ownerVisibility.size()) return false;
    auto &state = ownerVisibility[object];
    if (state == unchecked) state = drawFilterState_->objectMatchesFilter(object, visibility, inputs) ? 1u : 0u;
    return state != 0u;
  };
  const std::span owners{overlay.lineOwnerIndices};
  for (size_t line = 0; line + 1u < overlay.lineOwnerOffsets.size(); ++line) {
    const auto start = overlay.lineOwnerOffsets[line];
    const auto count = overlay.lineOwnerOffsets[line + 1u] - start;
    if (!std::ranges::any_of(owners.subspan(start, count), visible)) continue;
    const auto firstIndex = overlay.firstIndex + 2u * static_cast<uint32_t>(line);
    if (!draws->empty() && draws->back().firstIndex + draws->back().indexCount == firstIndex) {
      draws->back().indexCount += 2u;
    } else {
      draws->push_back({.objectIndex = overlay.objectIndex, .firstIndex = firstIndex,
                        .indexCount = 2u, .instanceCount = 1u});
    }
  }
  cache = {.metadataRevision = metadataRevision(), .filter = std::move(visibility), .draws = std::move(draws)};
  return {*cache.draws, cache.draws};
}

std::vector<BimDrawingExportLine> BimManager::floorPlanDrawingExportLines(
    bool sourceElevation, glm::vec3 color, float lineWidthMm,
    std::string_view storey, std::string_view storeyId) const {
  return floorPlanDrawingExportLines(sourceElevation, color, lineWidthMm,
      BimDrawFilter{.storeyFilterEnabled = !storey.empty() || !storeyId.empty(),
                    .storey = std::string(storey), .storeyId = std::string(storeyId)});
}

std::vector<BimDrawingExportLine> BimManager::floorPlanDrawingExportLines(
    bool sourceElevation, glm::vec3 color, float lineWidthMm,
    const BimDrawFilter &filter, std::optional<glm::vec4> sectionPlane,
    const gpu::SceneClipState &boxClip) const {
  const auto plan = floorPlanDraws(sourceElevation, filter);
  const auto plane = sectionPlane ? normalizedDrawingPlane(*sectionPlane) : std::nullopt;
  // Evaluate the planes in the translated scene and retain the plan's authored sheet coordinates.
  const glm::dvec3 worldOffset{temporalRootTranslation_};
  std::vector<BimDrawingExportLine> lines;
  size_t lineCount = 0u;
  for (const auto &draw : plan.commands) lineCount += draw.indexCount / 2u;
  lines.reserve(lineCount);

  const char *layer = sourceElevation ? "floor-plan-source-elevation"
                                      : "floor-plan-ground";
  for (const auto &draw : plan.commands) {
    const size_t firstIndex = draw.firstIndex;
    const size_t endIndex = std::min(indices_.size(), firstIndex + draw.indexCount);
    for (size_t index = firstIndex; index + 1u < endIndex; index += 2u) {
      const uint32_t ia = indices_[index];
      const uint32_t ib = indices_[index + 1u];
      if (ia >= vertices_.size() || ib >= vertices_.size()) continue;
      const glm::vec3 a = vertices_[ia].position;
      const glm::vec3 b = vertices_[ib].position;
      if (!isFiniteVec3(a) || !isFiniteVec3(b)) continue;
      appendClippedDrawingLine(lines, glm::dvec3{a}, glm::dvec3{b},
                               lineWidthMm, layer, plane, boxClip, color, worldOffset);
    }
  }
  return lines;
}

std::vector<BimDrawingExportLine> BimManager::elevationDrawingExportLines(
    glm::vec3 towardViewer, const BimDrawFilter &filter, bool curvesVisible,
    std::optional<glm::vec4> sectionPlane,
    const gpu::SceneClipState &boxClip) const {
  const glm::dvec3 direction{towardViewer};
  const double length = glm::length(direction);
  if (!std::isfinite(length) || length == 0.0) {
    return {};
  }
  return physicalDrawingExportLines(
      BimDrawingExportMode::Elevation, direction / length, filter, curvesVisible,
      sectionPlane ? normalizedDrawingPlane(*sectionPlane) : std::nullopt, boxClip);
}

std::vector<BimDrawingExportLine> BimManager::sectionDrawingExportLines(
    glm::vec4 sectionPlane, const BimDrawFilter &filter,
    const gpu::SceneClipState &boxClip) const {
  const auto plane = normalizedDrawingPlane(sectionPlane);
  if (!plane) {
    return {};
  }
  return physicalDrawingExportLines(BimDrawingExportMode::Section, {}, filter,
                                    false, plane, boxClip);
}

BimSiteSectionDrawing BimManager::siteSectionDrawingLines(
    glm::dvec2 startXZ, glm::dvec2 endXZ, const BimDrawFilter &filter) const {
  const auto projection = bim_drawing::SiteSectionProjection::make(startXZ, endXZ);
  if (!projection) return {.diagnostic = "A site section needs distinct, finite endpoints."};

  // Set limits on both scanned source geometry and retained contours. A partial
  // diagram could hide an intersecting occurrence, so return a status instead.
  constexpr std::size_t maxTriangles = 1'000'000;
  constexpr std::size_t maxObjectEdges = 32'768;
  constexpr std::size_t maxOutputLines = 16'384;
  std::size_t trianglesVisited = 0;
  BimSiteSectionDrawing drawing;
  for (const auto metadata : elementMetadata_) {
    const auto index = metadata.objectIndex;
    if (metadata.geometryKind != BimGeometryKind::Mesh ||
        !isFederatedBimSourceId(metadata.sourceId) || index >= objectData_.size() ||
        index >= objectDrawCommandOffsets_.size() || index >= objectDrawCommandCounts_.size() ||
        !projection->mayIntersectSphere(objectData_[index].boundingSphere) ||
        !objectMatchesFilter(index, filter)) {
      continue;
    }
    const auto first = std::min<std::size_t>(objectDrawCommandOffsets_[index], objectDrawCommands_.size());
    const auto count = std::min<std::size_t>(objectDrawCommandCounts_[index], objectDrawCommands_.size() - first);
    const auto commands = std::span{objectDrawCommands_}.subspan(first, count);
    bim_drawing::SectionContours contours{{0.0, 0.0, 1.0, 0.0}, 1.0e-9};
    const auto add = [&](const bim_drawing::Triangle &triangle) {
      if (++trianglesVisited > maxTriangles) return false;
      if (!std::ranges::all_of(triangle, finiteDrawingPoint)) return true;
      const bim_drawing::Triangle projected{projection->project(triangle[0]),
                                             projection->project(triangle[1]),
                                             projection->project(triangle[2])};
      if (std::ranges::all_of(projected, finiteDrawingPoint) && projection->overlapsStationRange(projected))
        contours.addTriangle(projected);
      return contours.edgeCount() <= maxObjectEdges;
    };
    if (!visitDrawingTriangles(vertices_, indices_, commands, glm::dmat4{objectData_[index].model}, add)) {
      return {.diagnostic = "The IFC cut exceeds the section geometry limit. Shorten the line or filter the IFC geometry."};
    }
    bool outputLimitExceeded = false;
    contours.emit([&](const glm::dvec3 &a, const glm::dvec3 &b) {
      if (const auto clipped = projection->clip(a, b)) {
        if (drawing.lines.size() == maxOutputLines) {
          outputLimitExceeded = true;
        } else {
          drawing.lines.push_back({.a = (*clipped)[0], .b = (*clipped)[1], .objectIndex = index});
        }
      }
    });
    if (outputLimitExceeded)
      return {.diagnostic = "The IFC cut exceeds the section line limit. Shorten the line or filter the IFC geometry."};
  }
  return drawing;
}

std::vector<BimDrawingExportLine> BimManager::physicalDrawingExportLines(
    BimDrawingExportMode mode, glm::dvec3 towardViewer,
    const BimDrawFilter &filter, bool curvesVisible,
    std::optional<glm::dvec4> sectionPlane,
    const gpu::SceneClipState &boxClip) const {
  std::vector<BimDrawingExportLine> lines;
  const bool cutting = mode == BimDrawingExportMode::Section;
  for (uint32_t objectIndex = 0; objectIndex < elementMetadata_.size(); ++objectIndex) {
    if (elementMetadata_[objectIndex].geometryKind != BimGeometryKind::Mesh ||
        objectIndex >= objectData_.size() ||
        objectIndex >= objectDrawCommandOffsets_.size() ||
        objectIndex >= objectDrawCommandCounts_.size() ||
        !objectMatchesFilter(objectIndex, filter)) {
      continue;
    }
    const glm::dmat4 model{objectData_[objectIndex].model};
    const auto visitTriangles = [&](auto &geometry) {
      const auto first = std::min<std::size_t>(objectDrawCommandOffsets_[objectIndex], objectDrawCommands_.size());
      const auto count = std::min<std::size_t>(objectDrawCommandCounts_[objectIndex], objectDrawCommands_.size() - first);
      visitDrawingTriangles(vertices_, indices_, std::span{objectDrawCommands_}.subspan(first, count), model,
        [&](const bim_drawing::Triangle &triangle) {
          if (std::ranges::all_of(triangle, finiteDrawingPoint)) geometry.addTriangle(triangle);
          return true;
        });
    };
    if (cutting) {
      const double distanceEpsilon = std::max(
          1.0e-9, std::abs(sectionPlane->w) * 8.0 * std::numeric_limits<double>::epsilon());
      bim_drawing::SectionContours section{*sectionPlane, distanceEpsilon};
      visitTriangles(section);
      section.emit([&](const glm::dvec3 &a, const glm::dvec3 &b) {
        appendClippedDrawingLine(lines, a, b, 0.35f, "section-cut", {}, boxClip);
      });
    } else {
      bim_drawing::ElevationEdges elevation{
          towardViewer, glm::determinant(glm::dmat3(model)) < 0.0};
      visitTriangles(elevation);
      elevation.emit([&](const glm::dvec3 &a, const glm::dvec3 &b) {
        appendClippedDrawingLine(lines, a, b, 0.18f, "elevation-edges",
                                 sectionPlane, boxClip);
      });
    }
  }

  if (curvesVisible) {
    // Native line-list indices retain the authored curves without exporting
    // the proxy triangles used by the surface pipelines.
    const auto appendCurves = [&](const std::vector<DrawCommand> &commands) {
      for (const DrawCommand &command : commands) {
        const std::size_t first = command.firstIndex;
        const std::size_t end = std::min(indices_.size(), first + command.indexCount);
        const std::size_t lastObject = std::min(
            objectData_.size(),
            static_cast<std::size_t>(command.objectIndex) + command.instanceCount);
        for (std::size_t object = command.objectIndex; object < lastObject; ++object) {
          if (!objectMatchesFilter(static_cast<uint32_t>(object), filter)) {
            continue;
          }
          const glm::dmat4 model{objectData_[object].model};
          for (std::size_t i = first; i + 1u < end; i += 2u) {
            const glm::dvec3 a = drawingWorldPoint(vertices_, model, indices_[i]);
            const glm::dvec3 b = drawingWorldPoint(vertices_, model, indices_[i + 1u]);
            if (finiteDrawingPoint(a) && finiteDrawingPoint(b)) {
              appendClippedDrawingLine(lines, a, b, 0.18f, "elevation-curves",
                                       sectionPlane, boxClip);
            }
          }
        }
      }
    };
    appendCurves(nativeCurveDrawLists_.opaqueDrawCommands);
    appendCurves(nativeCurveDrawLists_.transparentDrawCommands);
  }
  return lines;
}

bool BimManager::setSemanticColorMode(BimSemanticColorMode mode) {
  if (mode == semanticColorMode_ && !semanticColorIdsDirty_) {
    return false;
  }
  semanticColorMode_ = mode;
  bool objectDataChanged = false;
  for (const BimElementMetadataView &metadata : elementMetadata_) {
    if (metadata.objectIndex >= objectData_.size()) {
      continue;
    }
    const uint32_t semanticId =
        metadataCatalog_->semanticIdForMetadata(metadata, mode);
    container::gpu::ObjectData &object = objectData_[metadata.objectIndex];
    if (object.objectInfo.w == semanticId) {
      continue;
    }
    object.objectInfo.w = semanticId;
    objectDataChanged = true;
  }
  if (objectDataChanged) fullObjectRevision_ = ++objectDataRevision_;
  semanticColorIdsDirty_ = false;
  return objectDataChanged;
}

BimSceneStats BimManager::sceneStats() const {
  std::array<BimDrawCompactionStats, kBimDrawCompactionSlotCount> compaction{};
  for (size_t i = 0; i < compaction.size(); ++i) {
    compaction[i] = visibilityFrame().draws[i].stats;
  }
  return statisticsCache_->sceneStats(meshletResidencyStats_, compaction);
}

void BimManager::rebuildSceneStatisticsCache() {
  const BimSceneStats modelStats{
      .opaqueDrawCount = opaqueDrawCommands_.size(),
      .transparentDrawCount = transparentDrawCommands_.size(),
      .pointOpaqueDrawCount = pointDrawLists_.opaqueDrawCommands.size(),
      .pointTransparentDrawCount =
          pointDrawLists_.transparentDrawCommands.size(),
      .curveOpaqueDrawCount = curveDrawLists_.opaqueDrawCommands.size(),
      .curveTransparentDrawCount =
          curveDrawLists_.transparentDrawCommands.size(),
      .nativePointOpaqueDrawCount =
          nativePointDrawLists_.opaqueDrawCommands.size(),
      .nativePointTransparentDrawCount =
          nativePointDrawLists_.transparentDrawCommands.size(),
      .nativeCurveOpaqueDrawCount =
          nativeCurveDrawLists_.opaqueDrawCommands.size(),
      .nativeCurveTransparentDrawCount =
          nativeCurveDrawLists_.transparentDrawCommands.size(),
      .nativeCurveStrokeOpaqueDrawCount =
          nativeCurveStrokeDrawLists_.opaqueDrawCommands.size(),
      .nativeCurveStrokeTransparentDrawCount =
          nativeCurveStrokeDrawLists_.transparentDrawCommands.size(),
      .meshletClusterCount = meshletClusterCount_,
      .meshletSourceClusterCount =
          optimizedModelMetadata_.sourceMeshletClusterCount,
      .meshletEstimatedClusterCount =
          optimizedModelMetadata_.estimatedMeshletClusterCount,
      .meshletObjectReferenceCount =
          optimizedModelMetadata_.objectClusterReferenceCount,
      .meshletMaxLodLevel = optimizedModelMetadata_.maxLodLevel,
      .optimizedModelMetadataCacheable = optimizedModelMetadata_.cacheable,
      .optimizedModelMetadataCacheHit = optimizedModelMetadata_.cacheHit,
      .optimizedModelMetadataCacheStale = optimizedModelMetadata_.cacheStale,
      .optimizedModelMetadataCacheWriteSucceeded =
          optimizedModelMetadata_.cacheWriteSucceeded,
      .floorPlanDrawCount = floorPlanGround_.drawCommands.size() +
                            floorPlanSourceElevation_.drawCommands.size(),
      .uniqueTypeCount = metadataCatalog_->types().size(),
      .uniqueStoreyCount = metadataCatalog_->storeys().size(),
      .uniqueMaterialCount = metadataCatalog_->materials().size(),
      .uniqueDisciplineCount = metadataCatalog_->disciplines().size(),
      .uniquePhaseCount = metadataCatalog_->phases().size(),
      .uniqueFireRatingCount = metadataCatalog_->fireRatings().size(),
      .uniqueLoadBearingCount = metadataCatalog_->loadBearingValues().size(),
      .uniqueStatusCount = metadataCatalog_->statuses().size(),
  };
  statisticsCache_->rebuild(modelStats, elementMetadata_, objectData_,
                            opaqueDrawCommands_, transparentDrawCommands_);
  ++statisticsRevision_;
}

const container::scene::ImmutableSceneTriangleBatches &
BimManager::sceneProviderTriangleBatches() const {
  return statisticsCache_->triangleBatches();
}

container::scene::SceneProviderBounds BimManager::sceneProviderBounds() const {
  auto bounds = statisticsCache_->sceneProviderBounds(temporalRootTranslation_);
  runtimeObjectTransforms_.extendSceneBounds(bounds);
  return bounds;
}

BimDrawBudgetLodStats
BimManager::drawBudgetLodStats(const BimDrawFilter &filter) const {
  return statisticsCache_->drawBudgetLodStats(
      filter, drawFilterStateInputs(), objectLodMetadata_, statisticsRevision_,
      visibilityFilterRevision_);
}

BimDrawFilterStateInputs BimManager::drawFilterStateInputs() const {
  return BimDrawFilterStateInputs{
      .revision = objectDataRevision_,
      .objectCount = objectData_.size(),
      .metadata = elementMetadata_.view(),
      .phaseOrder = metadataCatalog_->phases(),
      .opaqueDrawCommands = &opaqueDrawCommands_,
      .opaqueSingleSidedDrawCommands = &opaqueSingleSidedDrawCommands_,
      .opaqueWindingFlippedDrawCommands = &opaqueWindingFlippedDrawCommands_,
      .opaqueDoubleSidedDrawCommands = &opaqueDoubleSidedDrawCommands_,
      .transparentDrawCommands = &transparentDrawCommands_,
      .transparentSingleSidedDrawCommands =
          &transparentSingleSidedDrawCommands_,
      .transparentWindingFlippedDrawCommands =
          &transparentWindingFlippedDrawCommands_,
      .transparentDoubleSidedDrawCommands =
          &transparentDoubleSidedDrawCommands_,
      .pointDrawLists = &pointDrawLists_,
      .curveDrawLists = &curveDrawLists_,
      .nativePointDrawLists = &nativePointDrawLists_,
      .nativeCurveDrawLists = &nativeCurveDrawLists_,
      .nativeCurveStrokeDrawLists = &nativeCurveStrokeDrawLists_,
  };
}

bool BimManager::objectMatchesFilter(uint32_t objectIndex,
                                     const BimDrawFilter &filter) const {
  return drawFilterState_->objectMatchesFilter(objectIndex, filter,
                                               drawFilterStateInputs());
}

const BimDrawLists &BimManager::filteredDrawLists(const BimDrawFilter &filter) {
  return drawFilterState_->filteredDrawLists(filter, drawFilterStateInputs());
}

FrameBimServiceRouteDraws BimManager::serviceRouteDraws(
    const BimServiceRouteOverlaySettings &settings, const BimDrawFilter &filter) const {
  FrameBimServiceRouteDraws result;
  if (!settings.enabled || !serviceRouteVertexBuffer_.buffer ||
      !serviceRouteIndexBuffer_.buffer) {
    return result;
  }
  result.vertexSlice = {serviceRouteVertexBuffer_.buffer, 0,
                        serviceRoutePoints_.size() * sizeof(geometry::Vertex)};
  result.indexSlice = {serviceRouteIndexBuffer_.buffer, 0,
                       serviceRoutePoints_.size() * sizeof(uint32_t)};
  for (const auto &route : serviceRouteRanges_) {
    const auto &draw = settings.projection == BimServiceRouteProjection::ProjectedPlan
        ? route.projected : route.source;
    if (draw.indexCount != 0u &&
        serviceRouteDisciplineVisible(route.discipline, settings) &&
        objectMatchesFilter(route.sourceObjectIndex, filter)) {
      result.drawCommands[serviceRouteDisciplineIndex(route.discipline)].push_back(draw);
    }
  }
  return result;
}

std::optional<BimServiceRouteObjectInfo>
BimManager::serviceRouteObjectInfo(uint32_t objectIndex) const {
  if (objectIndex >= serviceRouteObjectInfos_.size() ||
      serviceRouteObjectInfos_[objectIndex].discipline == ServiceRouteDiscipline::None) {
    return std::nullopt;
  }
  return serviceRouteObjectInfos_[objectIndex];
}

BimPickHit BimManager::pickServiceRoute(
    const gpu::CameraData &cameraData, VkExtent2D viewportExtent,
    double cursorX, double cursorY, const BimServiceRouteOverlaySettings &settings,
    const BimDrawFilter &filter, bool sectionPlaneEnabled, glm::vec4 sectionPlane,
    const gpu::SceneClipState &boxClip) const {
  if (!settings.enabled || !serviceRouteVertexBuffer_.buffer ||
      viewportExtent.width == 0u || viewportExtent.height == 0u) {
    return {};
  }
  const auto &viewProjection = cameraData.temporalInfo.w != 0u
      ? cameraData.unjitteredViewProj : cameraData.viewProj;
  const auto ray = makePickRay(cameraData, viewportExtent, cursorX, cursorY);
  if (!ray.valid) {
    return {};
  }
  const glm::vec2 cursor{static_cast<float>(cursorX), static_cast<float>(cursorY)};
  const bool projected = settings.projection == BimServiceRouteProjection::ProjectedPlan;
  float closestPixelDistance = 25.0f;
  size_t pickedDiscipline = 0u;
  BimPickHit result;
  for (const auto &route : serviceRouteRanges_) {
    if (!serviceRouteDisciplineVisible(route.discipline, settings) ||
        !objectMatchesFilter(route.sourceObjectIndex, filter)) {
      continue;
    }
    const size_t discipline = serviceRouteDisciplineIndex(route.discipline);
    const auto &draw = route.source;
    for (size_t i = draw.firstIndex; i < size_t(draw.firstIndex) + draw.indexCount; i += 2u) {
      const auto &sourceA = serviceRoutePoints_[i];
      const auto &sourceB = serviceRoutePoints_[i + 1u];
      const glm::vec3 displayA = projected ? projectServiceRoutePoint(sourceA) : sourceA;
      const glm::vec3 displayB = projected ? projectServiceRoutePoint(sourceB) : sourceB;
      if (displayA == displayB) {
        continue;
      }
      const glm::vec3 a = displayA + temporalRootTranslation_;
      const glm::vec3 b = displayB + temporalRootTranslation_;
      const glm::vec4 clipA = viewProjection * glm::vec4(a, 1.0f);
      const glm::vec4 clipB = viewProjection * glm::vec4(b, 1.0f);
      SegmentInterval visible;
      if (!clipServiceRouteToViewport(clipA, clipB, visible) ||
          (sectionPlaneEnabled && !visible.clip(
              glm::dot(glm::vec3(sectionPlane), a) + sectionPlane.w,
              glm::dot(glm::vec3(sectionPlane), b) + sectionPlane.w))) {
        continue;
      }
      const auto testInterval = [&](SegmentInterval interval) {
        if (interval.begin > interval.end) {
          return;
        }
        const auto p = glm::mix(clipA, clipB, interval.begin);
        const auto q = glm::mix(clipA, clipB, interval.end);
        if (p.w <= 0.0f || q.w <= 0.0f) {
          return;
        }
        const glm::vec2 start = serviceRouteScreenPoint(p, viewportExtent);
        const glm::vec2 delta = serviceRouteScreenPoint(q, viewportExtent) - start;
        const float lengthSquared = glm::dot(delta, delta);
        const float fraction = lengthSquared > 0.0f
            ? std::clamp(glm::dot(cursor - start, delta) / lengthSquared, 0.0f, 1.0f)
            : 0.0f;
        const glm::vec2 offset = start + delta * fraction - cursor;
        const float pixelDistance = glm::dot(offset, offset);
        if (!std::isfinite(pixelDistance) || pixelDistance > closestPixelDistance) {
          return;
        }
        // Recover the segment parameter before perspective projection.
        const float u = (fraction * p.w) / glm::mix(q.w, p.w, fraction);
        const float t = glm::mix(interval.begin, interval.end, u);
        const glm::vec3 displayPoint = glm::mix(a, b, t);
        if (sectionPlaneClips(displayPoint, sectionPlaneEnabled, sectionPlane) ||
            boxClipPlanesClip(displayPoint, boxClip)) {
          return;
        }
        const float depth = glm::mix(p.z / p.w, q.z / q.w, fraction);
        // The overlay draws electrical after plumbing without depth testing.
        // Match that order when projected strokes coincide at the cursor.
        if (pixelDistance == closestPixelDistance && result.hit && discipline < pickedDiscipline) {
          return;
        }
        // The displayed stroke determines the hit, but selection anchors use the authored route.
        glm::vec3 sourcePoint = displayPoint;
        if (projected)
          sourcePoint.y = glm::mix(sourceA.y, sourceB.y, t) + temporalRootTranslation_.y;
        result = {.objectIndex = route.sourceObjectIndex,
                  .distance = glm::length(displayPoint - ray.origin), .depth = depth,
                  .worldPosition = sourcePoint, .hasWorldPosition = true, .hit = true};
        closestPixelDistance = pixelDistance;
        pickedDiscipline = discipline;
      };
      if (!boxClip.boxClipEnabled) {
        testInterval(visible);
        continue;
      }
      auto inside = visible;
      bool intersectsBox = true;
      for (size_t plane = 0; plane < std::min<size_t>(
               boxClip.boxClipPlaneCount, std::size(boxClip.boxClipPlanes)); ++plane) {
        const auto equation = boxClip.boxClipPlanes[plane];
        if (!inside.clip(glm::dot(glm::vec3(equation), a) + equation.w,
                         glm::dot(glm::vec3(equation), b) + equation.w)) {
          intersectsBox = false;
          break;
        }
      }
      if (!boxClip.boxClipInvert) {
        if (intersectsBox) {
          testInterval(inside);
        }
      } else if (!intersectsBox) {
        testInterval(visible);
      } else {
        // The exterior of a convex box can leave two visible pieces.
        if (visible.begin < inside.begin) {
          testInterval({visible.begin, std::nextafter(inside.begin, visible.begin)});
        }
        if (inside.end < visible.end) {
          testInterval({std::nextafter(inside.end, visible.end), visible.end});
        }
      }
    }
  }
  return result;
}

BimPickHit BimManager::pickRenderableObject(
    const container::gpu::CameraData &cameraData, VkExtent2D viewportExtent,
    double cursorX, double cursorY, bool sectionPlaneEnabled,
    glm::vec4 sectionPlane, bool skipNativeCurveStrokes,
    const container::gpu::SceneClipState &boxClip, const BimDrawFilter *filter) const {
  return pickRenderableObjectForDraws(cameraData, viewportExtent, cursorX,
                                      cursorY, true, true, sectionPlaneEnabled,
                                      sectionPlane, skipNativeCurveStrokes, false, filter,
                                      boxClip);
}

BimPickHit BimManager::pickNativeCurveStroke(
    const container::gpu::CameraData &cameraData, VkExtent2D viewportExtent,
    double cursorX, double cursorY, const BimDrawFilter &filter,
    bool sectionPlaneEnabled, glm::vec4 sectionPlane,
    const container::gpu::SceneClipState &boxClip) const {
  if (!hasDrawCommands(nativeCurveStrokeDrawLists_))
    return {};
  return pickRenderableObjectForDraws(cameraData, viewportExtent, cursorX,
                                      cursorY, true, true, sectionPlaneEnabled,
                                      sectionPlane, false, true, &filter, boxClip);
}

BimPickHit BimManager::pickTransparentRenderableObject(
    const container::gpu::CameraData &cameraData, VkExtent2D viewportExtent,
    double cursorX, double cursorY, bool sectionPlaneEnabled,
    glm::vec4 sectionPlane, const container::gpu::SceneClipState &boxClip) const {
  return pickRenderableObjectForDraws(cameraData, viewportExtent, cursorX,
                                      cursorY, false, true, sectionPlaneEnabled,
                                      sectionPlane, false, false, nullptr, boxClip);
}

BimPickHit BimManager::pickMeasurementSurface(
    const container::gpu::CameraData &cameraData, VkExtent2D viewportExtent,
    double cursorX, double cursorY, bool sectionPlaneEnabled,
    glm::vec4 sectionPlane, const container::gpu::SceneClipState &boxClip,
    const BimDrawFilter &filter, std::optional<uint32_t> visibleObjectIndex,
    MeasurementSurfaceHit &surface) const {
  return pickRenderableObjectForDraws(cameraData, viewportExtent, cursorX,
      cursorY, true, true, sectionPlaneEnabled, sectionPlane, true, false,
      &filter, boxClip, visibleObjectIndex, &surface);
}

uint32_t BimManager::measurementSurfaceOccurrenceForObject(uint32_t objectIndex) const {
  const auto metadata = metadataForObject(objectIndex);
  if (!metadata || metadata->geometryKind != BimGeometryKind::Mesh)
    return std::numeric_limits<uint32_t>::max();
  return objectIndex < measurementSurfaceOccurrences_.size()
      ? measurementSurfaceOccurrences_[objectIndex] : objectIndex;
}

std::optional<uint32_t> BimManager::measurementSourceTriangleOrdinal(
    uint32_t objectIndex, uint32_t sourceFirstIndex) const {
  const auto metadata = metadataForObject(objectIndex);
  if (!metadata || metadata->geometryKind != BimGeometryKind::Mesh ||
      objectDrawCommandCounts_[objectIndex] != 1u)
    return std::nullopt;
  // Source meshes have one canonical raw command per material piece. LODs
  // and overlay geometry live in separate draw tables.
  const auto &draw = objectDrawCommands_[objectDrawCommandOffsets_[objectIndex]];
  if (sourceFirstIndex < draw.firstIndex) return std::nullopt;
  const uint32_t offset = sourceFirstIndex - draw.firstIndex;
  if (offset % 3u != 0u || offset / 3u >= draw.indexCount / 3u) return std::nullopt;
  return offset / 3u;
}

std::optional<MeasurementSourceFace> BimManager::measurementSourceFace(
    uint32_t objectIndex, uint32_t triangleOrdinal) const {
  const auto metadata = metadataForObject(objectIndex);
  if (!metadata || metadata->geometryKind != BimGeometryKind::Mesh ||
      objectDrawCommandCounts_[objectIndex] != 1u)
    return std::nullopt;
  const auto &draw = objectDrawCommands_[objectDrawCommandOffsets_[objectIndex]];
  if (triangleOrdinal >= draw.indexCount / 3u) return std::nullopt;
  const size_t firstIndex = draw.firstIndex + size_t(triangleOrdinal) * 3u;
  return ReadMeasurementSourceFace(vertices_, indices_, firstIndex, vertices_, indices_,
      firstIndex, glm::dmat4(objectData_[objectIndex].model));
}

std::vector<MeasurementSurfaceTriangle> BimManager::measurementSurfaceTriangles(
    uint32_t occurrence) const {
  std::vector<MeasurementSurfaceTriangle> triangles;
  if (occurrence == std::numeric_limits<uint32_t>::max() ||
      measurementSurfaceOccurrenceForObject(occurrence) != occurrence)
    return triangles;
  const auto gather = [&](uint32_t object) {
    if (object >= objectData_.size() || object >= objectDrawCommandOffsets_.size() ||
        object >= objectDrawCommandCounts_.size())
      return;
    const size_t first = objectDrawCommandOffsets_[object];
    const size_t end = std::min(first + objectDrawCommandCounts_[object],
                                objectDrawCommands_.size());
    const glm::dmat4 worldFromLocal(objectData_[object].model);
    for (size_t index = first; index < end; ++index) {
      const auto &command = objectDrawCommands_[index];
      AppendMeasurementSurfaceTriangles(triangles, vertices_, indices_, command.firstIndex,
          command.indexCount, command.firstIndex, worldFromLocal, indices_,
          sourceTopologyVertexIds_, object);
    }
  };
  gather(occurrence);
  for (size_t object = size_t(occurrence) + 1; object < measurementSurfaceOccurrences_.size();
       ++object) {
    if (measurementSurfaceOccurrences_[object] == occurrence)
      gather(static_cast<uint32_t>(object));
  }
  return triangles;
}

std::vector<MeasurementRegionFace> BimManager::measurementRegionFaces(
    const BimDrawFilter &filter) const {
  struct Object {
    uint32_t occurrence{std::numeric_limits<uint32_t>::max()};
    bool displayed{};
    bool occurrenceDisplayed{};
  };
  std::vector<Object> objects(elementMetadata_.size());
  for (const auto metadata : elementMetadata_) {
    if (metadata.geometryKind != BimGeometryKind::Mesh) continue;
    const uint32_t object = metadata.objectIndex;
    const uint32_t occurrence = object < measurementSurfaceOccurrences_.size()
        ? measurementSurfaceOccurrences_[object] : object;
    objects[object].occurrence = occurrence;
    objects[object].displayed = objectMatchesFilter(object, filter);
    if (objects[object].displayed) objects[occurrence].occurrenceDisplayed = true;
  }

  std::vector<MeasurementRegionFace> faces;
  const auto gather = [&](const std::vector<DrawCommand> &commands, TriangleCullMode cull) {
    for (const auto &command : commands) {
      for (uint32_t instance = 0; instance < std::max(command.instanceCount, 1u); ++instance) {
        const size_t index = size_t(command.objectIndex) + instance;
        if (index >= objects.size() || index >= objectData_.size()) break;
        const auto &object = objects[index];
        if (object.occurrence >= objects.size() || !objects[object.occurrence].occurrenceDisplayed)
          continue;
        VisitMeasurementSurfaceTriangles(vertices_, indices_, command.firstIndex,
            command.indexCount, command.firstIndex, glm::dmat4(objectData_[index].model), indices_,
            [&](const MeasurementSurfaceTriangle &triangle) {
              faces.push_back({{true, object.occurrence}, triangle.id, triangle.worldPositions,
                               cull, true, object.displayed});
            });
      }
    }
  };
  const bool hasSidedDraws =
      !opaqueSingleSidedDrawCommands_.empty() || !opaqueWindingFlippedDrawCommands_.empty() ||
      !opaqueDoubleSidedDrawCommands_.empty() || !transparentSingleSidedDrawCommands_.empty() ||
      !transparentWindingFlippedDrawCommands_.empty() || !transparentDoubleSidedDrawCommands_.empty();
  if (hasSidedDraws) {
    gather(opaqueSingleSidedDrawCommands_, TriangleCullMode::Back);
    gather(opaqueWindingFlippedDrawCommands_, TriangleCullMode::Front);
    gather(opaqueDoubleSidedDrawCommands_, TriangleCullMode::None);
    gather(transparentSingleSidedDrawCommands_, TriangleCullMode::Back);
    gather(transparentWindingFlippedDrawCommands_, TriangleCullMode::Front);
    gather(transparentDoubleSidedDrawCommands_, TriangleCullMode::None);
  } else {
    gather(opaqueDrawCommands_, TriangleCullMode::None);
    gather(transparentDrawCommands_, TriangleCullMode::None);
  }
  return faces;
}

BimPickHit BimManager::pickRenderableObjectForDraws(
    const container::gpu::CameraData &cameraData, VkExtent2D viewportExtent,
    double cursorX, double cursorY, bool includeOpaque, bool includeTransparent,
    bool sectionPlaneEnabled, glm::vec4 sectionPlane,
    bool skipNativeCurveStrokes, bool nativeCurveStrokesOnly, const BimDrawFilter *filter,
    const container::gpu::SceneClipState &boxClip,
    std::optional<uint32_t> visibleObjectIndex,
    MeasurementSurfaceHit *measurementSurface) const {
  if (objectData_.empty() || vertices_.empty() || indices_.empty()) {
    return {};
  }

  const auto viewProjection = measurementSurface ? glm::dmat4(cameraData.viewProj)
                                                  : glm::dmat4(1.0);
  const glm::dvec2 viewportPixels(viewportExtent.width, viewportExtent.height);
  const auto preciseRay = measurementSurface
      ? MakeMeasurementPickRay(glm::inverse(viewProjection), viewportPixels,
                               {cursorX, cursorY})
      : std::nullopt;
  const PickRay ray = measurementSurface ? PickRay{}
      : makePickRay(cameraData, viewportExtent, cursorX, cursorY);
  if (!preciseRay && !ray.valid) {
    return {};
  }

  // The renderer suppresses section caps when box clipping is inverted.
  const bool allowSectionCap = !measurementSurface && !nativeCurveStrokesOnly && sectionPlaneEnabled &&
      (boxClip.boxClipEnabled == 0u || boxClip.boxClipInvert == 0u);
  BimPickHit nearest{};
  auto testDrawCommands = [&](const std::vector<DrawCommand> &commands,
                              TriangleCullMode cullMode) {
    for (const DrawCommand &command : commands) {
      if (command.firstIndex >= indices_.size() || command.indexCount < 3u) {
        continue;
      }
      const size_t firstIndex = command.firstIndex;
      const size_t indexCount =
          std::min(static_cast<size_t>(command.indexCount),
                   indices_.size() - firstIndex);
      const size_t endIndex = firstIndex + indexCount;
      const uint32_t instanceCount = std::max(command.instanceCount, 1u);

      for (uint32_t instanceOffset = 0u; instanceOffset < instanceCount;
           ++instanceOffset) {
        if (command.objectIndex >
            std::numeric_limits<uint32_t>::max() - instanceOffset) {
          break;
        }
        const uint32_t objectIndex = command.objectIndex + instanceOffset;
        if (objectIndex >= objectData_.size() ||
            (visibleObjectIndex && objectIndex != *visibleObjectIndex)) {
          continue;
        }

        const glm::vec4 sphere = objectData_[objectIndex].boundingSphere;
        float sphereDistance = 0.0f;
        if (preciseRay && !MeasurementRayMayReachSphere(*preciseRay, sphere,
              nearest.hit ? measurementSurface->distance : std::numeric_limits<double>::infinity())) {
          continue;
        }
        if (!preciseRay && sphere.w > 0.0f &&
            (!intersectRaySphere(ray.origin, ray.direction, glm::vec3(sphere), sphere.w,
                                 sphereDistance) || sphereDistance > nearest.distance)) {
          continue;
        }
        if (filter && !objectMatchesFilter(objectIndex, *filter))
          continue;

        const glm::mat4 &model = objectData_[objectIndex].model;
        const glm::dmat4 preciseModel = measurementSurface ? glm::dmat4(model)
                                                           : glm::dmat4(1.0);
        const auto metadata = metadataForObject(objectIndex);
        float sectionCapHitDistance = 0.0f;
        glm::vec3 sectionCapHitPosition{0.0f};
        bool sectionCapCandidate = false;
        bool sectionCapCrossesObject = false;
        if (allowSectionCap && metadata &&
            intersectRaySectionPlane(ray, sectionPlane,
                                     sectionCapHitDistance) &&
            sectionCapHitDistance < nearest.distance) {
          sectionCapHitPosition =
              ray.origin + ray.direction * sectionCapHitDistance;
          sectionCapCandidate =
              !boxClipPlanesClip(sectionCapHitPosition, boxClip) &&
              insideSectionCapBounds(sectionCapHitPosition, metadata->bounds);
        }

        for (size_t index = firstIndex; index + 2u < endIndex; index += 3u) {
          const uint32_t i0 = indices_[index];
          const uint32_t i1 = indices_[index + 1u];
          const uint32_t i2 = indices_[index + 2u];
          if (i0 >= vertices_.size() || i1 >= vertices_.size() ||
              i2 >= vertices_.size()) {
            continue;
          }

          if (preciseRay) {
            const auto hit = IntersectMeasurementTriangle(preciseRay->origin,
                preciseRay->direction,
                {glm::dvec3(vertices_[i0].position), glm::dvec3(vertices_[i1].position),
                 glm::dvec3(vertices_[i2].position)}, preciseModel, cullMode);
            if (!hit || (nearest.hit && hit->distance >= measurementSurface->distance) ||
                !ProjectMeasurementPoint(viewProjection, viewportPixels, hit->worldPosition)) {
              continue;
            }
            const glm::vec3 point(hit->worldPosition);
            if (sectionPlaneClips(point, sectionPlaneEnabled, sectionPlane) ||
                boxClipPlanesClip(point, boxClip)) continue;
            *measurementSurface = *hit;
            if (metadata && metadata->geometryKind == BimGeometryKind::Mesh)
              measurementSurface->firstIndex = static_cast<uint32_t>(index);
            nearest = {objectIndex, static_cast<float>(hit->distance),
                       projectDepth(cameraData, point), point, true, true};
            continue;
          }

          const glm::vec3 v0 =
              glm::vec3(model * glm::vec4(vertices_[i0].position, 1.0f));
          const glm::vec3 v1 =
              glm::vec3(model * glm::vec4(vertices_[i1].position, 1.0f));
          const glm::vec3 v2 =
              glm::vec3(model * glm::vec4(vertices_[i2].position, 1.0f));
          if (sectionCapCandidate && !sectionCapCrossesObject) {
            uint32_t sectionCapCrossings = 0u;
            sectionCapCrossings = accumulateSectionCapCrossing(
                sectionCapCrossings, v0, sectionPlane);
            sectionCapCrossings = accumulateSectionCapCrossing(
                sectionCapCrossings, v1, sectionPlane);
            sectionCapCrossings = accumulateSectionCapCrossing(
                sectionCapCrossings, v2, sectionPlane);
            sectionCapCrossesObject = (sectionCapCrossings & 1u) != 0u &&
                                      (sectionCapCrossings & 2u) != 0u;
          }
          float hitDistance = 0.0f;
          if (intersectRayTriangle(ray.origin, ray.direction, v0, v1, v2,
                                   cullMode, hitDistance) &&
              hitDistance < nearest.distance) {
            const glm::vec3 hitPosition =
                ray.origin + ray.direction * hitDistance;
            if (sectionPlaneClips(hitPosition, sectionPlaneEnabled, sectionPlane) ||
                boxClipPlanesClip(hitPosition, boxClip)) {
              continue;
            }
            nearest.objectIndex = objectIndex;
            nearest.distance = hitDistance;
            nearest.depth = projectDepth(cameraData, hitPosition);
            nearest.worldPosition = hitPosition;
            nearest.hasWorldPosition = true;
            nearest.hit = true;
          }
        }
        if (sectionCapCandidate && sectionCapCrossesObject &&
            sectionCapHitDistance < nearest.distance) {
          nearest.objectIndex = objectIndex;
          nearest.distance = sectionCapHitDistance;
          nearest.depth = projectDepth(cameraData, sectionCapHitPosition);
          nearest.worldPosition = sectionCapHitPosition;
          nearest.hasWorldPosition = true;
          nearest.hit = true;
        }
      }
    }
  };

  if (nativeCurveStrokesOnly) {
    testDrawCommands(nativeCurveStrokeDrawLists_.opaqueDrawCommands,
                     TriangleCullMode::None);
    testDrawCommands(nativeCurveStrokeDrawLists_.transparentDrawCommands,
                     TriangleCullMode::None);
    return nearest;
  }

  auto testDrawListSet =
      [&](const std::vector<DrawCommand> &opaque,
          const std::vector<DrawCommand> &opaqueSingleSided,
          const std::vector<DrawCommand> &opaqueWindingFlipped,
          const std::vector<DrawCommand> &opaqueDoubleSided,
          const std::vector<DrawCommand> &transparent,
          const std::vector<DrawCommand> &transparentSingleSided,
          const std::vector<DrawCommand> &transparentWindingFlipped,
          const std::vector<DrawCommand> &transparentDoubleSided) {
        const bool hasSplitDrawCommands =
            !opaqueSingleSided.empty() || !transparentSingleSided.empty() ||
            !opaqueWindingFlipped.empty() ||
            !transparentWindingFlipped.empty() || !opaqueDoubleSided.empty() ||
            !transparentDoubleSided.empty();
        if (hasSplitDrawCommands) {
          if (includeOpaque) {
            testDrawCommands(opaqueSingleSided, TriangleCullMode::Back);
            testDrawCommands(opaqueWindingFlipped, TriangleCullMode::Front);
            testDrawCommands(opaqueDoubleSided, TriangleCullMode::None);
          }
          if (includeTransparent) {
            testDrawCommands(transparentSingleSided, TriangleCullMode::Back);
            testDrawCommands(transparentWindingFlipped,
                             TriangleCullMode::Front);
            testDrawCommands(transparentDoubleSided, TriangleCullMode::None);
          }
          return;
        }
        if (includeOpaque) {
          testDrawCommands(opaque, TriangleCullMode::None);
        }
        if (includeTransparent) {
          testDrawCommands(transparent, TriangleCullMode::None);
        }
      };
  auto testGeometryDrawLists = [&](const BimGeometryDrawLists &lists) {
    testDrawListSet(
        lists.opaqueDrawCommands, lists.opaqueSingleSidedDrawCommands,
        lists.opaqueWindingFlippedDrawCommands,
        lists.opaqueDoubleSidedDrawCommands, lists.transparentDrawCommands,
        lists.transparentSingleSidedDrawCommands,
        lists.transparentWindingFlippedDrawCommands,
        lists.transparentDoubleSidedDrawCommands);
  };

  testDrawListSet(opaqueDrawCommands_, opaqueSingleSidedDrawCommands_,
                  opaqueWindingFlippedDrawCommands_,
                  opaqueDoubleSidedDrawCommands_, transparentDrawCommands_,
                  transparentSingleSidedDrawCommands_,
                  transparentWindingFlippedDrawCommands_,
                  transparentDoubleSidedDrawCommands_);
  if (measurementSurface) return nearest;
  testGeometryDrawLists(pointDrawLists_);
  testGeometryDrawLists(curveDrawLists_);

  std::vector<DrawCommand> pointCurvePickingCommands;
  pointCurvePickingCommands.reserve(elementMetadata_.size());
  for (const BimElementMetadataView &metadata : elementMetadata_) {
    if (metadata.geometryKind != BimGeometryKind::Points &&
        metadata.geometryKind != BimGeometryKind::Curves) {
      continue;
    }
    if ((metadata.transparent && !includeTransparent) ||
        (!metadata.transparent && !includeOpaque)) {
      continue;
    }
    // Stroke draw lists store one aggregate command per object in object
    // index order. The frontend tests these triangles against its active
    // visibility filter separately from the legacy native proxies.
    if (skipNativeCurveStrokes &&
        metadata.geometryKind == BimGeometryKind::Curves &&
        std::ranges::binary_search(
            metadata.transparent
                ? nativeCurveStrokeDrawLists_.transparentDrawCommands
                : nativeCurveStrokeDrawLists_.opaqueDrawCommands,
            metadata.objectIndex, {}, &DrawCommand::objectIndex))
      continue;
    if (metadata.objectIndex >= objectDrawCommandOffsets_.size() ||
        metadata.objectIndex >= objectDrawCommandCounts_.size()) {
      continue;
    }
    const uint32_t offset = objectDrawCommandOffsets_[metadata.objectIndex];
    const uint32_t count = objectDrawCommandCounts_[metadata.objectIndex];
    if (offset > objectDrawCommands_.size() ||
        count > objectDrawCommands_.size() - offset) {
      continue;
    }
    pointCurvePickingCommands.insert(
        pointCurvePickingCommands.end(), objectDrawCommands_.begin() + offset,
        objectDrawCommands_.begin() + offset + count);
  }
  testDrawCommands(pointCurvePickingCommands, TriangleCullMode::None);

  return nearest;
}

void BimManager::collectDrawCommandsForObject(
    uint32_t objectIndex, std::vector<DrawCommand> &outCommands) const {
  outCommands.clear();
  if (objectIndex == std::numeric_limits<uint32_t>::max()) {
    return;
  }
  const auto selectedMetadata = metadataForObject(objectIndex);
  if (!selectedMetadata) {
    return;
  }

  auto nativePointCurveObjectHasNativeDraw =
      [&](const BimElementMetadataView &metadata) {
        switch (metadata.geometryKind) {
        case BimGeometryKind::Points:
          return geometryDrawListsCoverObject(nativePointDrawLists_,
                                              metadata.objectIndex);
        case BimGeometryKind::Curves:
          return geometryDrawListsCoverObject(nativeCurveDrawLists_,
                                              metadata.objectIndex) ||
                 geometryDrawListsCoverObject(nativeCurveStrokeDrawLists_,
                                              metadata.objectIndex);
        case BimGeometryKind::Mesh:
        default:
          return false;
        }
      };

  auto appendCommandsForObject = [&](uint32_t candidateObjectIndex) {
    const auto candidateMetadata =
        metadataForObject(candidateObjectIndex);
    if (candidateMetadata &&
        nativePointCurveObjectHasNativeDraw(*candidateMetadata)) {
      return;
    }
    if (candidateObjectIndex >= objectDrawCommandOffsets_.size() ||
        candidateObjectIndex >= objectDrawCommandCounts_.size()) {
      return;
    }
    const uint32_t offset = objectDrawCommandOffsets_[candidateObjectIndex];
    const uint32_t count = objectDrawCommandCounts_[candidateObjectIndex];
    if (offset > objectDrawCommands_.size() ||
        count > objectDrawCommands_.size() - offset) {
      return;
    }
    for (uint32_t i = 0u; i < count; ++i) {
      outCommands.push_back(objectDrawCommands_[offset + i]);
    }
  };

  auto appendIndexedCommands = [&](std::span<const uint32_t> objectIndices) {
    for (uint32_t candidateObjectIndex : objectIndices) {
      if (metadataForObject(candidateObjectIndex).has_value()) {
        appendCommandsForObject(candidateObjectIndex);
      }
    }
  };

  if (isFederatedBimSourceId(selectedMetadata->sourceId)) {
    appendIndexedCommands(objectIndicesForSourceId(selectedMetadata->sourceId));
  } else if (!selectedMetadata->guid.empty()) {
    appendIndexedCommands(objectIndicesForGuid(selectedMetadata->guid));
  } else if (!selectedMetadata->sourceId.empty()) {
    appendIndexedCommands(objectIndicesForSourceId(selectedMetadata->sourceId));
  } else {
    appendCommandsForObject(objectIndex);
  }
}

void BimManager::collectNativePointDrawCommandsForObject(
    uint32_t objectIndex, std::vector<DrawCommand> &outCommands) const {
  collectNativeDrawCommandsForObject(objectIndex, BimGeometryKind::Points,
                                     nativePointDrawLists_, outCommands);
}

void BimManager::collectNativeCurveDrawCommandsForObject(
    uint32_t objectIndex, std::vector<DrawCommand> &outCommands) const {
  collectNativeDrawCommandsForObject(objectIndex, BimGeometryKind::Curves,
                                     nativeCurveDrawLists_, outCommands);
}

void BimManager::collectNativeCurveStrokeDrawCommandsForObject(
    uint32_t objectIndex, std::vector<DrawCommand> &outCommands) const {
  collectNativeDrawCommandsForObject(objectIndex, BimGeometryKind::Curves,
                                     nativeCurveStrokeDrawLists_, outCommands);
}

void BimManager::collectNativeDrawCommandsForObject(
    uint32_t objectIndex, BimGeometryKind geometryKind,
    const BimGeometryDrawLists &sourceLists,
    std::vector<DrawCommand> &outCommands) const {
  outCommands.clear();
  if (objectIndex == std::numeric_limits<uint32_t>::max()) {
    return;
  }
  const auto selectedMetadata = metadataForObject(objectIndex);
  if (!selectedMetadata ||
      selectedMetadata->geometryKind != geometryKind) {
    return;
  }

  auto appendCommandsForObject = [&](uint32_t candidateObjectIndex) {
    const auto candidateMetadata =
        metadataForObject(candidateObjectIndex);
    if (!candidateMetadata ||
        candidateMetadata->geometryKind != geometryKind) {
      return;
    }

    const auto appendMatchingCommands =
        [&](const std::vector<DrawCommand> &commands) {
          for (const DrawCommand &command : commands) {
            if (!drawCommandCoversObject(command, candidateObjectIndex)) {
              continue;
            }
            DrawCommand selectedCommand = command;
            selectedCommand.objectIndex = candidateObjectIndex;
            selectedCommand.instanceCount = 1u;
            outCommands.push_back(selectedCommand);
          }
        };
    appendMatchingCommands(sourceLists.opaqueDrawCommands);
    appendMatchingCommands(sourceLists.transparentDrawCommands);
  };

  auto appendIndexedCommands = [&](std::span<const uint32_t> objectIndices) {
    for (uint32_t candidateObjectIndex : objectIndices) {
      appendCommandsForObject(candidateObjectIndex);
    }
  };

  if (isFederatedBimSourceId(selectedMetadata->sourceId)) {
    appendIndexedCommands(objectIndicesForSourceId(selectedMetadata->sourceId));
  } else if (!selectedMetadata->guid.empty()) {
    appendIndexedCommands(objectIndicesForGuid(selectedMetadata->guid));
  } else if (!selectedMetadata->sourceId.empty()) {
    appendIndexedCommands(objectIndicesForSourceId(selectedMetadata->sourceId));
  } else {
    appendCommandsForObject(objectIndex);
  }
}

std::filesystem::path
BimManager::resolveModelPath(const std::string &path) {
  std::filesystem::path resolved = container::util::pathFromUtf8(path);
  if (!resolved.is_relative() || std::filesystem::exists(resolved)) {
    return resolved;
  }

  const std::filesystem::path exeRelative =
      container::util::executableDirectory() / resolved;
  if (std::filesystem::exists(exeRelative)) {
    return exeRelative;
  }
  return resolved;
}

BimManager::PreparedScene BimManager::prepareScene(const std::string &path,
                                                   float importScale,
    std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions,
    std::stop_token stop, const std::function<void(std::string_view)> &progress,
    const std::function<void(std::string_view)> &profileStage,
    bool generateGeometryLods, const std::filesystem::path &derivedCacheDirectory) {
  container::util::checkModelImportCancellation(stop);
  if (profileStage)
    profileStage("parse");
  const auto sourcePath = resolveModelPath(path);
  auto prepared = readSceneSource(path, sourcePath, importScale, std::move(openVdbOptions), stop);
  const auto extension = lowerAscii(sourcePath.extension().string());
  prepareSceneGeometry(prepared, sourcePath, extension, stop, progress, profileStage,
                       generateGeometryLods, derivedCacheDirectory);
  return prepared;
}

BimManager::PreparedScene BimManager::readSceneSource(const std::string& path, const std::filesystem::path& resolved,
    float importScale, std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions,
    std::stop_token stop) {
  PreparedScene prepared;
  prepared.assetPath = resolved;
  prepared.requestedPath = path;
  prepared.openVdbOptions = std::move(openVdbOptions);
  const auto extension = lowerAscii(prepared.assetPath.extension().string());
  util::ContentFingerprint nativeFingerprint;
  auto requireGeometry = [&]() {
    if (!hasRenderableSourceGeometry(prepared.model)) {
      const auto &report = prepared.model.importReport;
      std::string message = modelLoadErrorPrefix(prepared.format, prepared.assetPath);
      if (report.completeness != container::geometry::ImportCompleteness::Unreported)
        message += ": " + report.summary();
      if (!report.diagnostics.empty())
        message += "; " + report.diagnostics.front().reason;
      throw std::runtime_error(message);
    }
  };
  if (extension == ".bim") {
    prepared.format = "dotbim";
    prepared.model = geometry::dotbim::LoadFromFile(prepared.assetPath, importScale, stop, &nativeFingerprint);
    prepared.sourceLayerFingerprints.push_back(std::move(nativeFingerprint));
  } else if (extension == ".ifcx") {
    prepared.format = "IFCX";
    prepared.model = loadIfcxWithSourceFingerprints(
        prepared.assetPath, importScale, prepared.sourceLayerFingerprints, stop);
  } else if (extension == ".ifc") {
    prepared.format = "IFC";
    try {
      prepared.model = geometry::ifc::LoadFromFile(prepared.assetPath, importScale, stop,
          &nativeFingerprint, geometry::ifc::SurfaceRecovery::Display);
      requireGeometry();
      prepared.sourceLayerFingerprints.push_back(std::move(nativeFingerprint));
    } catch (const std::exception &error) {
      container::util::checkModelImportCancellation(stop);
      const auto sidecar = preparedIfcSidecarPath(prepared.assetPath);
      if (!sidecar)
        throw;
      auto originalReport = prepared.model.importReport;
      if (originalReport.completeness == container::geometry::ImportCompleteness::Unreported) {
        originalReport.completeness = container::geometry::ImportCompleteness::Failed;
        originalReport.diagnostics.push_back({"IFC_FILE", 0, 0, {}, error.what()});
        originalReport.representationWarnings["IFC_FILE"] = 1;
      }
      prepared.model = loadIfcxWithSourceFingerprints(
          *sidecar, importScale, prepared.sourceLayerFingerprints, stop);
      originalReport.fallbackSource = sidecar->string();
      prepared.model.importReport = std::move(originalReport);
      prepared.assetPath = *sidecar;
      prepared.format = "IFCX";
    }
  } else if (extension == ".usd" || extension == ".usda" ||
             extension == ".usdc" || extension == ".usdz") {
    prepared.format = "USD";
    prepared.model = container::geometry::usd::LoadFromFile(prepared.assetPath, importScale, stop);
  } else if (extension == ".vdb") {
    prepared.format = "OpenVDB";
    prepared.model = container::geometry::vdb::LoadFromFile(prepared.assetPath, importScale,
        prepared.openVdbOptions ? *prepared.openVdbOptions : container::geometry::vdb::ImportOptions{});
  } else {
    throw std::runtime_error("unsupported auxiliary model format '" + extension + "'");
  }
  container::util::checkModelImportCancellation(stop);
  requireGeometry();
  return prepared;
}

robotics::BimSensorLabelMap BimManager::prepareEquipmentIdentity(const std::string& path, float importScale,
    const std::string& sourceNamespace, std::span<const util::ContentFingerprint> installedLayers) {
  const auto sourcePath = resolveModelPath(path);
  const auto extension = lowerAscii(sourcePath.extension().string());
  if (extension != ".ifc" && extension != ".ifcx" && extension != ".bim")
    throw std::invalid_argument("Equipment bindings need a loaded IFC, IFCX or dotBIM source model");
  if (installedLayers.empty()) throw std::invalid_argument("The loaded BIM model has no verified source fingerprints");
  auto prepared = readSceneSource(path, sourcePath, importScale, {}, {});
  if (!std::ranges::equal(prepared.sourceLayerFingerprints, installedLayers))
    throw std::invalid_argument("The source files changed after the BIM model was loaded. Reload the model to resolve equipment.");
  const auto scene = robotics::buildRoboticsScene(prepared.model, {.sourceNamespace = sourceNamespace});
  auto labels = robotics::buildBimSensorLabels(prepared.model, scene);
  if (scene.frame.metersPerRendererUnit)
    labels.sceneSource = robotics::makeBimSceneSource(std::move(prepared.sourceLayerFingerprints), scene.frame);
  return labels;
}

BimManager::PreparedScene BimManager::prepareIfcFederation(
    geometry::dotbim::Model model, const std::filesystem::path &identity,
    std::vector<util::ContentFingerprint> fingerprints, bool generateGeometryLods,
    std::stop_token stop,
    const std::unordered_map<uint32_t, std::vector<geometry::TriangleLod>> &authoredLods) {
  if (!hasRenderableSourceGeometry(model))
    throw std::runtime_error("The visible IFC sources have no drawable geometry.");
  PreparedScene prepared;
  prepared.model = std::move(model);
  prepared.assetPath = identity;
  prepared.requestedPath = util::pathToUtf8(identity);
  prepared.format = "IFC federation";
  prepared.sourceLayerFingerprints = std::move(fingerprints);
  prepareSceneGeometry(prepared, identity, ".vsrfederation", stop, {}, {}, generateGeometryLods, {}, authoredLods);
  return prepared;
}

void BimManager::prepareSceneGeometry(PreparedScene &prepared, const std::filesystem::path &sourcePath,
    std::string_view extension, std::stop_token stop,
    const std::function<void(std::string_view)> &progress,
    const std::function<void(std::string_view)> &profileStage,
    bool generateGeometryLods, const std::filesystem::path &derivedCacheDirectory,
    const std::unordered_map<uint32_t, std::vector<geometry::TriangleLod>> &authoredLods) {
  container::util::checkModelImportCancellation(stop);
  const auto derivedStart = std::chrono::steady_clock::now();
  if (profileStage)
    profileStage("geometryCopy");
  prepared.uploadVertices = prepared.model.vertices;
  container::util::checkModelImportCancellation(stop);
  prepared.uploadIndices = prepared.model.indices;

  std::vector<BimElementBounds> bounds;
  const bool useCache = !derivedCacheDirectory.empty() && extension != ".vdb";
  if (useCache && profileStage)
    profileStage("derivedCacheRead");
  const bool restored = useCache && restoreBimDerivedCache(
      prepared, derivedCacheDirectory, sourcePath, generateGeometryLods, bounds, stop);
  if (!restored) {
    if (profileStage)
      profileStage("meshlets");
    prepared.meshletClusters = buildMeshletClusterMetadataForModel(prepared.model, stop);
    if (profileStage)
      profileStage("floorPlans");
    appendFloorPlanOverlays(prepared.model, prepared.uploadVertices,
                            prepared.uploadIndices, prepared.floorPlanGround,
                            prepared.floorPlanSourceElevation, stop, progress);
    prepared.sourceIndexCount = prepared.uploadIndices.size();
    if ((generateGeometryLods || !authoredLods.empty()) && extension != ".vdb") {
      if (profileStage)
        profileStage("geometryLods");
      appendGeometryLods(prepared, stop, progress, generateGeometryLods, authoredLods);
    }
  }
  if (profileStage)
    profileStage("optimizedMetadata");
  prepared.optimizedMetadata = buildOptimizedModelMetadata(
      prepared.assetPath, prepared.model, prepared.meshletClusters, stop, derivedCacheDirectory);

  const bool saveCache = !restored && !prepared.derivedCache.file.empty();
  if (saveCache)
    bounds.resize(prepared.model.elements.size());
  prepared.drawData = prepareDrawData(prepared.model, stop, progress, profileStage,
      restored ? std::span<const BimElementBounds>(bounds) : std::span<const BimElementBounds>{},
      saveCache ? &bounds : nullptr);
  if (saveCache) {
    if (profileStage)
      profileStage("derivedCacheWrite");
    saveBimDerivedCache(prepared, bounds, stop);
  }
  if (!derivedCacheDirectory.empty()) {
    if (!useCache)
      prepared.derivedCache.status = util::DerivedAssetCacheStatus::NotCacheable;
    prepared.derivedCache.elapsedMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - derivedStart).count();
  }
  container::util::checkModelImportCancellation(stop);
}

void BimManager::checkPreparedSceneBudget(PreparedScene& prepared,
    bool replacingSceneTextures, VkDeviceSize releasingPrimaryLodBytes,
    const gpu::GeometryUploadResult* stagedGeometry,
    VkDeviceSize releasingTextureTailBytes) const {
  if (!prepared.drawData)
    throw std::invalid_argument("BIM asset admission requires prepared draw data");
  if (stagedGeometry) {
    if (prepared.sourceIndexCount == 0 ||
        prepared.sourceIndexCount > prepared.uploadIndices.size()) {
      throw std::invalid_argument("Prepared BIM scene has an invalid source index range");
    }
    const auto sources = prepared.geometryUploadSources();
    const auto targets = stagedGeometry->targets();
    if (targets.size() != sources.size()) {
      throw std::invalid_argument("BIM geometry upload requires one vertex and one index buffer");
    }
    for (size_t i = 0; i < sources.size(); ++i) {
      if (targets[i].buffer.buffer == VK_NULL_HANDLE ||
          targets[i].logicalSize != sources[i].bytes.size()) {
        throw std::invalid_argument("Staged geometry buffers do not match the prepared BIM scene");
      }
    }
  }
  const auto limits = allocationManager_.sceneAssetBudget().limits;
  if (!limits.residentBytes && !limits.uploadBytes)
    return;
  const auto drawCount = prepared.drawData->opaque.size() +
      prepared.drawData->transparent.size() + 2; // Both floor-plan elevations.
  const auto uploadBytes = (std::max)({
      prepared.meshletClusters.size() * sizeof(BimMeshletGpuCluster),
      drawCount * sizeof(BimMeshletGpuObjectLod),
      drawCount * sizeof(BimMeshletResidencyEntry),
      drawCount * sizeof(decltype(visibilityFilterMetadata_)::value_type)});
  const auto metadataStagingBytes = allocationManager_.memoryManager()
      ->bufferAllocationBytes(uploadBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
  if (stagedGeometry) {
    // The detached buffers already hold their VMA resident reservations.
    allocationManager_.checkSceneAssetAdmission({.uploadBytes = metadataStagingBytes});
    return;
  }
  auto releasingGeometryBytes = releasingPrimaryLodBytes;
  for (const auto *buffer : {&vertexBuffer_, &indexBuffer_,
                             &sectionClipCapVertexBuffer_, &sectionClipCapIndexBuffer_,
                             &coordinationMarkerVertexBuffer_, &coordinationMarkerIndexBuffer_,
                             &sectionPlaneVisualVertexBuffer_, &sectionPlaneVisualIndexBuffer_,
                             &serviceRouteVertexBuffer_, &serviceRouteIndexBuffer_}) {
    const auto bytes = buffer->allocation_info.size;
    if (bytes > (std::numeric_limits<VkDeviceSize>::max)() - releasingGeometryBytes) {
      throw gpu::SceneAssetBudgetExceeded("BIM geometry admission release bytes overflow");
    }
    releasingGeometryBytes += bytes;
  }
  const auto checkIndexCount = [&](size_t indexCount) {
    auto request = allocationManager_.geometryAssetBytes(
        std::span(prepared.uploadVertices).size_bytes(),
        indexCount * sizeof(uint32_t), false);
    request.uploadBytes = (std::max)(request.uploadBytes, metadataStagingBytes);
    allocationManager_.checkSceneAssetAdmission(request, replacingSceneTextures,
                                                 releasingGeometryBytes, releasingTextureTailBytes);
  };
  try {
    checkIndexCount(prepared.uploadIndices.size());
  } catch (const gpu::SceneAssetBudgetExceeded &) {
    if (prepared.geometryLodRanges.empty()) {
      throw;
    }
    checkIndexCount(prepared.sourceIndexCount);
    static_cast<void>(prepared.discardGeometryLods());
    container::log::ContainerLogger::instance().renderer()->info(
        "Discarding generated BIM raster LODs to fit the scene asset budget");
  }
}

void BimManager::loadPreparedScene(PreparedScene &&prepared,
                                    container::scene::SceneManager &sceneManager,
                                    gpu::GeometryUploadResult* stagedGeometry) {
  checkPreparedSceneBudget(prepared, false, 0, stagedGeometry);
  clear();
  loadPreparedModel(prepared.model, prepared.assetPath, prepared.format,
                    sceneManager, &prepared, stagedGeometry);
  modelPath_ = prepared.requestedPath;
  modelSourceFingerprints_ = std::move(prepared.sourceLayerFingerprints);
  openVdbOptions_ = prepared.openVdbOptions;
  derivedCacheReport_ = std::move(prepared.derivedCache);
}

void BimManager::loadModel(const std::string &path, float importScale,
                           container::scene::SceneManager &sceneManager,
    std::shared_ptr<const container::geometry::vdb::ImportOptions> openVdbOptions,
    bool generateGeometryLods, const std::filesystem::path &derivedCacheDirectory) {
  if (path.empty()) {
    clear();
    return;
  }

  const std::filesystem::path resolvedPath = resolveModelPath(path);
  container::log::ContainerLogger::instance().renderer()->info(
      "Loading BIM model: {}", container::util::pathToUtf8(resolvedPath));
  const std::string extension = lowerAscii(resolvedPath.extension().string());
  const auto limits = allocationManager_.sceneAssetBudget().limits;
  if ((limits.residentBytes || limits.uploadBytes || generateGeometryLods ||
       !derivedCacheDirectory.empty() || !sensorLabelNamespace_.empty()) &&
      extension != ".gltf" && extension != ".glb") {
    auto prepared = prepareScene(path, importScale, std::move(openVdbOptions),
                                 {}, {}, {}, generateGeometryLods, derivedCacheDirectory);
    loadPreparedScene(std::move(prepared), sceneManager);
    return;
  }
  clear();
  if (extension == ".bim") {
    loadDotBim(resolvedPath, importScale, sceneManager);
  } else if (extension == ".ifc") {
    loadIfcWithPreparedSidecarFallback(resolvedPath, importScale,
                                       sceneManager);
  } else if (extension == ".ifcx") {
    loadIfcx(resolvedPath, importScale, sceneManager);
  } else if (extension == ".usd" || extension == ".usda" ||
             extension == ".usdc" || extension == ".usdz") {
    loadPreparedModel(
        container::geometry::usd::LoadFromFile(resolvedPath, importScale),
        resolvedPath, "USD", sceneManager);
  } else if (extension == ".vdb") {
    loadPreparedModel(
        container::geometry::vdb::LoadFromFile(resolvedPath, importScale,
            openVdbOptions ? *openVdbOptions : container::geometry::vdb::ImportOptions{}),
        resolvedPath, "OpenVDB", sceneManager);
  } else if (extension == ".gltf" || extension == ".glb") {
    loadGltfFallback(resolvedPath, importScale, sceneManager);
  } else {
    throw std::runtime_error(
        "unsupported BIM model format '" + extension +
        "'; supported BIM sources are .bim, .ifc, .ifcx, .usd, .usda, "
        ".usdc, .usdz, .vdb, .gltf, and .glb");
  }
  modelPath_ = path;
  openVdbOptions_ = std::move(openVdbOptions);
  if (importReport_.completeness !=
      container::geometry::ImportCompleteness::Unreported) {
    const auto logger = container::log::ContainerLogger::instance().renderer();
    if (importReport_.completeness ==
        container::geometry::ImportCompleteness::Complete)
      logger->info("{}: {}", path, importReport_.summary());
    else
      logger->warn("{}: {}", path, importReport_.summary());
    for (const auto &[type, count] : importReport_.representationWarnings)
      logger->warn("  {}: {} affected product/representation pairs", type,
                   count);
  }
}

void BimManager::loadDotBim(const std::filesystem::path &path,
                            float importScale,
                            container::scene::SceneManager &sceneManager) {
  util::ContentFingerprint fingerprint;
  const auto model =
      container::geometry::dotbim::LoadFromFile(path, importScale, {}, &fingerprint);
  loadPreparedModel(model, path, "dotbim", sceneManager);
  modelSourceFingerprints_.push_back(std::move(fingerprint));
}

void BimManager::loadIfc(const std::filesystem::path &path, float importScale,
                         container::scene::SceneManager &sceneManager) {
  util::ContentFingerprint fingerprint;
  const auto model = container::geometry::ifc::LoadFromFile(path, importScale, {}, &fingerprint,
      container::geometry::ifc::SurfaceRecovery::Display);
  loadPreparedModel(model, path, "IFC", sceneManager);
  modelSourceFingerprints_.push_back(std::move(fingerprint));
}

void BimManager::loadIfcx(const std::filesystem::path &path, float importScale,
                          container::scene::SceneManager &sceneManager) {
  std::vector<util::ContentFingerprint> fingerprints;
  const auto model = loadIfcxWithSourceFingerprints(path, importScale, fingerprints);
  loadPreparedModel(model, path, "IFCX", sceneManager);
  modelSourceFingerprints_ = std::move(fingerprints);
}

void BimManager::loadIfcWithPreparedSidecarFallback(
    const std::filesystem::path &path, float importScale,
    container::scene::SceneManager &sceneManager) {
  try {
    loadIfc(path, importScale, sceneManager);
    return;
  } catch (const std::exception &error) {
    const std::optional<std::filesystem::path> sidecar =
        preparedIfcSidecarPath(path);
    if (!sidecar) {
      throw;
    }
    auto originalReport = importReport_;
    if (originalReport.completeness ==
        container::geometry::ImportCompleteness::Unreported) {
      originalReport.completeness =
          container::geometry::ImportCompleteness::Failed;
      originalReport.diagnostics.push_back(
          {"IFC_FILE", 0, 0, {}, error.what()});
      originalReport.representationWarnings["IFC_FILE"] = 1;
    }
    clear();
    loadIfcx(*sidecar, importScale, sceneManager);
    originalReport.fallbackSource = sidecar->string();
    importReport_ = std::move(originalReport);
  }
}

void BimManager::loadPreparedModel(
    const container::geometry::dotbim::Model &model,
    const std::filesystem::path &path, std::string_view format,
    container::scene::SceneManager &sceneManager,
    PreparedScene *prepared, gpu::GeometryUploadResult* stagedGeometry) {
  const auto logger = container::log::ContainerLogger::instance().renderer();
  auto stageStart = std::chrono::steady_clock::now();
  auto logStage = [&](std::string_view stage) {
    const auto now = std::chrono::steady_clock::now();
    logger->debug(
        "BIM {}: {} ms", stage,
        std::chrono::duration_cast<std::chrono::milliseconds>(now - stageStart)
            .count());
    logger->flush();
    stageStart = now;
  };
  logger->debug("BIM parsed: {} elements, {} vertices, {} indices",
                model.elements.size(), model.vertices.size(),
                model.indices.size());
  logger->flush();
  importReport_ = model.importReport;
  spacesWithoutDrawableGeometry_ = model.spacesWithoutDrawableGeometry;
  if (!hasRenderableSourceGeometry(model)) {
    std::string message = modelLoadErrorPrefix(format, path);
    if (importReport_.completeness !=
        container::geometry::ImportCompleteness::Unreported) {
      message += ": " + importReport_.summary();
      if (!importReport_.diagnostics.empty()) {
        const auto &d = importReport_.diagnostics.front();
        message += "; " + d.representationType + " #" +
                   std::to_string(d.entityId) + " (product #" +
                   std::to_string(d.productId) + "): " + d.reason;
      }
    }
    throw std::runtime_error(message);
  }

  std::unique_ptr<robotics::BimSensorLabelMap> labels;
  if (!sensorLabelNamespace_.empty()) {
    const auto scene = robotics::buildRoboticsScene(model, {
        .sourceNamespace = sensorLabelNamespace_,
        .metersPerRendererUnit = sensorLabelMetersPerRendererUnit_,
    });
    labels = std::make_unique<robotics::BimSensorLabelMap>(robotics::buildBimSensorLabels(model, scene));
    if (scene.frame.metersPerRendererUnit) {
      if (!prepared)
        throw std::logic_error("BIM sensor labels require prepared source evidence");
      if (!prepared->sourceLayerFingerprints.empty())
        labels->sceneSource = robotics::makeBimSceneSource(
            prepared->sourceLayerFingerprints, scene.frame);
    }
  }
  notifyLoadProgress("Preparing BIM upload metadata");
  meshletClusters_ = prepared ? std::move(prepared->meshletClusters)
                             : buildMeshletClusterMetadataForModel(model);
  meshletClusterCount_ = meshletClusters_.size();
  optimizedModelMetadata_ = prepared ? std::move(prepared->optimizedMetadata)
      : buildOptimizedModelMetadata(path, model, meshletClusters_);
  logStage("meshlet metadata");
  std::vector<container::geometry::Vertex> localUploadVertices;
  std::vector<uint32_t> localUploadIndices;
  if (prepared) {
    floorPlanGround_ = std::move(prepared->floorPlanGround);
    floorPlanSourceElevation_ = std::move(prepared->floorPlanSourceElevation);
  } else {
    localUploadVertices = model.vertices;
    localUploadIndices = model.indices;
    notifyLoadProgress("Building BIM floor plans");
    appendFloorPlanOverlays(model, localUploadVertices, localUploadIndices,
                            floorPlanGround_, floorPlanSourceElevation_);
    logStage("floor plans");
  }

  notifyLoadProgress(stagedGeometry ? "Installing BIM geometry" : "Uploading BIM geometry");
  if (stagedGeometry) {
    adoptPreparedGeometry(*prepared, *stagedGeometry);
  } else {
    uploadGeometry(prepared ? std::span<const container::geometry::Vertex>(prepared->uploadVertices)
                            : std::span<const container::geometry::Vertex>(localUploadVertices),
                   prepared ? std::span<const uint32_t>(prepared->uploadIndices)
                            : std::span<const uint32_t>(localUploadIndices),
                   prepared ? std::optional{prepared->sourceIndexCount} : std::nullopt);
  }
  logStage("geometry upload");
  if (prepared) {
    geometryLodRanges_ = std::move(prepared->geometryLodRanges);
  }
  auto localDrawData = prepared ? nullptr : prepareDrawData(model, {},
      [this](std::string_view stage) { notifyLoadProgress(stage); });
  auto &drawData = prepared ? *prepared->drawData : *localDrawData;
  notifyLoadProgress("Installing BIM draw metadata");
  installDrawData(model, drawData, sceneManager, format == "IFC federation");
  logStage("draw metadata");
  relationshipGraph_ = std::move(drawData.relationships);
  spatialHierarchy_ = std::move(drawData.spatialHierarchy);
  notifyLoadProgress("Uploading BIM residency data");
  uploadMeshletResidencyBuffers();
  logStage("residency upload");
  if (!hasScene()) {
    clear();
    throw std::runtime_error(modelLoadErrorPrefix(format, path));
  }
  rebuildSceneStatisticsCache();
  loadedSourcePath_ = sourceIdentityPath(path);
  modelMetersPerRendererUnit_ = metersPerImportedUnit(model);
  sensorLabels_ = std::move(labels);
}

std::unique_ptr<BimManager::PreparedDrawData> BimManager::prepareDrawData(
    const container::geometry::dotbim::Model &model,
    std::stop_token stop,
    const std::function<void(std::string_view)> &progress,
    const std::function<void(std::string_view)> &profileStage,
    std::span<const BimElementBounds> cachedBounds,
    std::vector<BimElementBounds>* builtBounds) {
  if (profileStage)
    profileStage("drawMetadata");
  auto result = std::make_unique<PreparedDrawData>();
  result->catalog.setModelUnitMetadata(bimModelUnitMetadata(model.unitMetadata));
  result->catalog.setModelGeoreferenceMetadata(
      bimModelGeoreferenceMetadata(model.georeferenceMetadata));
  std::unordered_map<uint32_t, MeshRange> rangesByMeshId;
  rangesByMeshId.reserve(model.meshRanges.size());
  for (const auto &sourceRange : model.meshRanges) {
    container::util::checkModelImportCancellation(stop);
    rangesByMeshId.emplace(sourceRange.meshId,
                           MeshRange{sourceRange.meshId, sourceRange.firstIndex,
                                     sourceRange.indexCount,
                                     sourceRange.boundsCenter,
                                     sourceRange.boundsRadius});
  }
  std::unordered_map<uint32_t, MeshRange> nativePointRangesByMeshId;
  nativePointRangesByMeshId.reserve(model.nativePointRanges.size());
  for (const auto &sourceRange : model.nativePointRanges) {
    container::util::checkModelImportCancellation(stop);
    nativePointRangesByMeshId.emplace(
        sourceRange.meshId,
        MeshRange{sourceRange.meshId, sourceRange.firstIndex,
                  sourceRange.indexCount, sourceRange.boundsCenter,
                  sourceRange.boundsRadius});
  }
  std::unordered_map<uint32_t, MeshRange> nativeCurveRangesByMeshId;
  nativeCurveRangesByMeshId.reserve(model.nativeCurveRanges.size());
  for (const auto &sourceRange : model.nativeCurveRanges) {
    container::util::checkModelImportCancellation(stop);
    nativeCurveRangesByMeshId.emplace(
        sourceRange.meshId,
        MeshRange{sourceRange.meshId, sourceRange.firstIndex,
                  sourceRange.indexCount, sourceRange.boundsCenter,
                  sourceRange.boundsRadius});
  }
  auto &opaquePendingDraws = result->opaque;
  auto &transparentPendingDraws = result->transparent;
  opaquePendingDraws.reserve(model.elements.size());
  transparentPendingDraws.reserve(model.elements.size());
  result->index.reserve(model.elements.size());
  result->catalog.reserve(model.elements.size());

  auto computeWorldBounds = [&](const MeshRange &range,
                                const glm::mat4 &transform) {
    BimElementBounds bounds{};
    if (range.firstIndex >= model.indices.size()) {
      return bounds;
    }

    glm::vec3 boundsMin{0.0f};
    glm::vec3 boundsMax{0.0f};
    bool hasBounds = false;
    const size_t firstIndex = range.firstIndex;
    const size_t indexCount = std::min(static_cast<size_t>(range.indexCount),
                                       model.indices.size() - firstIndex);
    const size_t endIndex = firstIndex + indexCount;
    for (size_t index = firstIndex; index < endIndex; ++index) {
      if (((index - firstIndex) % 4096u) == 0u) {
        container::util::checkModelImportCancellation(stop);
        if (progress && index != firstIndex && ((index - firstIndex) % 65536u) == 0u)
          progress("Computing BIM object bounds");
      }
      const uint32_t vertexIndex = model.indices[index];
      if (vertexIndex >= model.vertices.size()) {
        continue;
      }
      const glm::vec3 worldPosition = glm::vec3(
          transform * glm::vec4(model.vertices[vertexIndex].position, 1.0f));
      includeBoundsPoint(worldPosition, boundsMin, boundsMax, hasBounds);
    }

    if (!hasBounds) {
      return bounds;
    }
    bounds.valid = true;
    bounds.min = boundsMin;
    bounds.max = boundsMax;
    bounds.center = (boundsMin + boundsMax) * 0.5f;
    bounds.size = boundsMax - boundsMin;
    bounds.radius = glm::length(bounds.size) * 0.5f;
    bounds.floorElevation = boundsMin.y;
    return bounds;
  };

  for (size_t elementIndex = 0; elementIndex < model.elements.size();
       ++elementIndex) {
    container::util::checkModelImportCancellation(stop);
    if (progress && (elementIndex % 128u) == 0u) {
      progress("Building BIM draw metadata");
    }
    const auto &element = model.elements[elementIndex];
    const auto rangeIt = rangesByMeshId.find(element.meshId);
    if (rangeIt == rangesByMeshId.end() || rangeIt->second.indexCount == 0u) {
      continue;
    }

    glm::vec4 color =
        glm::clamp(element.color, glm::vec4(0.0f), glm::vec4(1.0f));
    bool transparent = isTransparentColor(color);
    bool materialDoubleSided = false;
    if (isValidMaterialIndex(element.materialIndex, model)) {
      // The texture bindings assigned during installation do not affect routing.
      const auto &source = model.materials[element.materialIndex].pbr;
      transparent = transparent || source.alphaMode == container::material::AlphaMode::Blend ||
                    source.transmissionFactor > 0.0f;
      materialDoubleSided = source.doubleSided;
    }

    const auto &range = rangeIt->second;
    const BimElementBounds elementBounds = cachedBounds.empty()
        ? computeWorldBounds(range, element.transform) : cachedBounds[elementIndex];
    if (builtBounds)
      (*builtBounds)[elementIndex] = elementBounds;
    const bool doubleSided = element.doubleSided || materialDoubleSided;
    const bool windingFlipped =
        !doubleSided && transformFlipsWinding(element.transform);
    const std::string elementType = normalizedElementType(element.type);
    const uint32_t semanticTypeId = result->catalog.registerType(elementType);
    BimElementMetadata metadataLabelProbe{};
    metadataLabelProbe.storeyName = element.storeyName;
    metadataLabelProbe.storeyId = element.storeyId;
    metadataLabelProbe.materialName = element.materialName;
    metadataLabelProbe.materialCategory = element.materialCategory;
    result->catalog.registerStorey(metadataLabelProbe, elementBounds);
    result->catalog.registerMaterial(metadataLabelProbe);
    result->catalog.registerDiscipline(element.discipline);
    result->catalog.registerPhase(element.phase);
    result->catalog.registerFireRating(element.fireRating);
    result->catalog.registerLoadBearing(element.loadBearing);
    result->catalog.registerStatus(element.status);

    PendingDraw pending{};
    pending.object =
        makeObjectData(element.transform, kInvalidMaterialIndex, doubleSided,
                       range.boundsCenter, range.boundsRadius);
    if (element.isRepresentationOnly && element.geometryKind == geometry::dotbim::GeometryKind::Points &&
        (element.sourceId == kSurveyDeviationPointSourceId || element.sourceId == kSurveyCoverageProbeSourceId))
      pending.object.objectInfo.y |= kBimObjectFlagPointVertexColor;
    pending.object.objectInfo.w = semanticTypeId + 1u;
    pending.metadata = BimElementMetadata{
        .sourceElementIndex = static_cast<uint32_t>(std::min<size_t>(
            elementIndex, std::numeric_limits<uint32_t>::max())),
        .meshId = element.meshId,
        .sourceMaterialIndex = element.materialIndex,
        .semanticTypeId = semanticTypeId,
        .sourceColor = color,
        .guid = element.guid,
        .type = elementType,
        .displayName = element.displayName,
        .objectType = element.objectType,
        .storeyName = element.storeyName,
        .storeyId = element.storeyId,
        .materialName = element.materialName,
        .materialCategory = element.materialCategory,
        .discipline = element.discipline,
        .phase = element.phase,
        .fireRating = element.fireRating,
        .loadBearing = element.loadBearing,
        .status = element.status,
        .sourceId = element.sourceId,
        .properties = bimElementProperties(element.properties, stop),
        .transparent = transparent,
        .doubleSided = doubleSided,
        .bounds = elementBounds,
        .geometryKind = bimGeometryKind(element.geometryKind),
    };
    pending.firstIndex = range.firstIndex;
    pending.indexCount = range.indexCount;
    if (pending.metadata.geometryKind == BimGeometryKind::Points) {
      if (const auto nativeRangeIt =
              nativePointRangesByMeshId.find(element.meshId);
          nativeRangeIt != nativePointRangesByMeshId.end()) {
        pending.nativeFirstIndex = nativeRangeIt->second.firstIndex;
        pending.nativeIndexCount = nativeRangeIt->second.indexCount;
      }
    } else if (pending.metadata.geometryKind == BimGeometryKind::Curves) {
      pending.authoredCurveStroke = element.hasAuthoredCurveWidth;
      if (!pending.authoredCurveStroke) {
        if (const auto nativeRangeIt =
                nativeCurveRangesByMeshId.find(element.meshId);
            nativeRangeIt != nativeCurveRangesByMeshId.end()) {
          pending.nativeFirstIndex = nativeRangeIt->second.firstIndex;
          pending.nativeIndexCount = nativeRangeIt->second.indexCount;
        }
      }
    }
    if (transparent) {
      if (doubleSided) {
        pending.bucket = DrawBucket::TransparentDoubleSided;
      } else if (windingFlipped) {
        pending.bucket = DrawBucket::TransparentWindingFlipped;
      } else {
        pending.bucket = DrawBucket::TransparentSingleSided;
      }
      transparentPendingDraws.push_back(std::move(pending));
    } else {
      if (doubleSided) {
        pending.bucket = DrawBucket::OpaqueDoubleSided;
      } else if (windingFlipped) {
        pending.bucket = DrawBucket::OpaqueWindingFlipped;
      } else {
        pending.bucket = DrawBucket::OpaqueSingleSided;
      }
      opaquePendingDraws.push_back(std::move(pending));
    }
  }

  if (opaquePendingDraws.empty() && transparentPendingDraws.empty()) {
    return result;
  }

  result->catalog.sortStoreyRanges();

  size_t comparisons = 0;
  const auto compareDraws = [&](const PendingDraw &lhs, const PendingDraw &rhs) {
    if ((comparisons++ % 1024u) == 0u)
      container::util::checkModelImportCancellation(stop);
    if (lhs.bucket != rhs.bucket) {
      return bucketSortKey(lhs.bucket) < bucketSortKey(rhs.bucket);
    }
    if (lhs.metadata.geometryKind != rhs.metadata.geometryKind) {
      return geometryKindSortKey(lhs.metadata.geometryKind) <
             geometryKindSortKey(rhs.metadata.geometryKind);
    }
    if (lhs.firstIndex != rhs.firstIndex) {
      return lhs.firstIndex < rhs.firstIndex;
    }
    return lhs.indexCount < rhs.indexCount;
  };
  std::ranges::sort(opaquePendingDraws, compareDraws);
  std::ranges::sort(transparentPendingDraws, compareDraws);

  const size_t totalDraws = opaquePendingDraws.size() + transparentPendingDraws.size();
  result->metadata.reserve(totalDraws);
  std::unordered_map<std::string, uint32_t> productIdentityIds;
  productIdentityIds.reserve(totalDraws);
  auto appendMetadata = [&](PendingDraw &pending) {
    container::util::checkModelImportCancellation(stop);
    auto &metadata = pending.metadata;
    metadata.objectIndex = static_cast<uint32_t>(result->metadata.size());
    pending.objectIndex = metadata.objectIndex;
    std::string productKey;
    if (isFederatedBimSourceId(metadata.sourceId)) {
      productKey = "s:" + metadata.sourceId;
    } else if (!metadata.guid.empty()) {
      productKey = "g:" + metadata.guid;
    } else if (!metadata.sourceId.empty()) {
      productKey = "s:" + metadata.sourceId;
    } else {
      productKey = "o:" + std::to_string(metadata.objectIndex);
    }
    metadata.productIdentityId = productIdentityIds.try_emplace(
        productKey, saturatingUint32(productIdentityIds.size() + 1u)).first->second;
    result->metadata.push_back(std::move(metadata));
    result->index.index(result->metadata.back());
    if (progress && (pending.objectIndex % 128u) == 0u) {
      progress("Indexing BIM objects");
      container::util::checkModelImportCancellation(stop);
    }
  };
  for (auto &draw : opaquePendingDraws)
    appendMetadata(draw);
  for (auto &draw : transparentPendingDraws)
    appendMetadata(draw);
  result->metadata.seal();
  if (profileStage)
    profileStage("relationships");
  result->relationships.build(result->metadata, model.relationships, [&] {
    container::util::checkModelImportCancellation(stop);
    if (progress)
      progress("Building BIM relationships");
  });
  std::vector<BimHierarchyOccurrence> hierarchyOccurrences;
  hierarchyOccurrences.reserve(result->metadata.size());
  for (const auto &row : BimMetadataTableView(result->metadata)) {
    container::util::checkModelImportCancellation(stop);
    hierarchyOccurrences.push_back({row.objectIndex, row.sourceId, row.displayName,
                                    row.type, row.storeyId, row.storeyName});
  }
  result->spatialHierarchy.build(model.semanticProducts, model.semanticRelationships,
                                 hierarchyOccurrences, stop);
  container::util::checkModelImportCancellation(stop);
  return result;
}

void BimManager::installDrawData(const container::geometry::dotbim::Model &model,
                                  PreparedDrawData &prepared,
                                  container::scene::SceneManager &sceneManager,
                                  bool reuseIfcFederationMaterials) {
  const auto &opaquePendingDraws = prepared.opaque;
  const auto &transparentPendingDraws = prepared.transparent;
  *metadataCatalog_ = std::move(prepared.catalog);
  *metadataIndex_ = std::move(prepared.index);
  elementMetadata_ = std::move(prepared.metadata);
  sourceTopologyVertexIds_ = model.topologyVertexIds;
  objectLodMetadata_.clear();
  if (elementMetadata_.empty()) {
    return;
  }
  const bool hasSplitOccurrences = std::ranges::any_of(model.elements,
      [](const auto &element) { return element.surfaceOccurrenceId != 0; });
  if (hasSplitOccurrences) {
    std::unordered_map<uint32_t, uint32_t> occurrenceRepresentatives;
    measurementSurfaceOccurrences_.resize(elementMetadata_.size());
    for (const auto row : elementMetadata_) {
      uint32_t representative = row.objectIndex;
      if (row.geometryKind == BimGeometryKind::Mesh &&
          row.sourceElementIndex < model.elements.size()) {
        const uint32_t sourceOccurrence = model.elements[row.sourceElementIndex].surfaceOccurrenceId;
        if (sourceOccurrence != 0)
          representative = occurrenceRepresentatives.try_emplace(sourceOccurrence, row.objectIndex)
                               .first->second;
      }
      measurementSurfaceOccurrences_[row.objectIndex] = representative;
    }
  }

  BimTextureMipPolicy mipPolicy{};
  mipPolicy.enabled = sceneManager.textureStreamingFallbackExtent() != 0u;
  if (mipPolicy.enabled) {
    for (const auto &material : model.materials) {
      mipPolicy.pin(material.texturePaths.opacity);
      if (material.pbr.alphaMode != container::material::AlphaMode::Opaque) {
        mipPolicy.pin(material.texturePaths.baseColor);
      }
    }
  }

  // Draw order is already fixed. Create materials in source order so their
  // runtime IDs follow the same order as a direct model load.
  std::vector<uint32_t> sourceObjects(model.elements.size(), kInvalidMaterialIndex);
  for (const auto row : elementMetadata_)
    sourceObjects[row.sourceElementIndex] = row.objectIndex;
  std::unordered_map<uint32_t, uint32_t> colorMaterialCache;
  colorMaterialCache.reserve(model.elements.size());
  std::vector<uint32_t> sourceMaterialCache(model.materials.size(), kInvalidMaterialIndex);
  const auto* appearance = sensorAppearance_ && sensorAppearance_->materialVariation > 0.0
      ? &*sensorAppearance_ : nullptr;
  size_t installedMaterials = 0;
  for (const uint32_t objectIndex : sourceObjects) {
    if (objectIndex == kInvalidMaterialIndex)
      continue;
    if ((installedMaterials++ % 128u) == 0u)
      notifyLoadProgress("Installing BIM object materials");
    const auto row = elementMetadata_[objectIndex];
    uint32_t materialIndex;
    if (isValidMaterialIndex(row.sourceMaterialIndex, model)) {
      auto &cached = sourceMaterialCache[row.sourceMaterialIndex];
      if (cached == kInvalidMaterialIndex) {
        auto material = makeSceneMaterial(
            model.materials[row.sourceMaterialIndex], sceneManager, mipPolicy);
        if (appearance)
          material.value.baseColor = tintSensorMaterial(material.value.baseColor, *appearance,
                                                        row.sourceMaterialIndex, true);
        cached = reuseIfcFederationMaterials
            ? sceneManager.createIfcFederationMaterial(material.value, material.textures)
            : sceneManager.createMaterial(material.value, material.textures);
      }
      materialIndex = cached;
    } else {
      const uint32_t key = packColor(row.sourceColor);
      auto material = colorMaterialCache.find(key);
      if (material == colorMaterialCache.end()) {
        const auto alphaMode = row.transparent ? container::material::AlphaMode::Blend
                                               : container::material::AlphaMode::Opaque;
        const auto color = appearance
            ? tintSensorMaterial(row.sourceColor, *appearance, key, false) : row.sourceColor;
        const uint32_t created = reuseIfcFederationMaterials
            ? sceneManager.createIfcFederationSolidMaterial(color, alphaMode)
            : sceneManager.createSolidMaterial(color, false, alphaMode);
        material = colorMaterialCache.emplace(key, created).first;
      }
      materialIndex = material->second;
    }
    elementMetadata_.setMaterialIndex(objectIndex, materialIndex);
  }

  const auto clusterSpansByMeshId = meshletClusterSpansByMeshId(meshletClusters_);

  auto countPendingKind = [&](const std::vector<PendingDraw> &draws,
                             BimGeometryKind kind) {
    return static_cast<size_t>(
        std::ranges::count_if(draws, [&](const PendingDraw &pending) {
          return elementMetadata_[pending.objectIndex].geometryKind == kind;
        }));
  };
  const size_t opaqueMeshDrawCount =
      countPendingKind(opaquePendingDraws, BimGeometryKind::Mesh);
  const size_t transparentMeshDrawCount =
      countPendingKind(transparentPendingDraws, BimGeometryKind::Mesh);
  const size_t opaquePointDrawCount =
      countPendingKind(opaquePendingDraws, BimGeometryKind::Points);
  const size_t transparentPointDrawCount =
      countPendingKind(transparentPendingDraws, BimGeometryKind::Points);
  const size_t opaqueCurveDrawCount =
      countPendingKind(opaquePendingDraws, BimGeometryKind::Curves);
  const size_t transparentCurveDrawCount =
      countPendingKind(transparentPendingDraws, BimGeometryKind::Curves);
  const auto strokeCount = [](const auto &draws) {
    return static_cast<size_t>(
        std::ranges::count_if(draws, &PendingDraw::authoredCurveStroke));
  };
  const size_t opaqueStrokeDrawCount = strokeCount(opaquePendingDraws);
  const size_t transparentStrokeDrawCount =
      strokeCount(transparentPendingDraws);

  const size_t totalDraws =
      opaquePendingDraws.size() + transparentPendingDraws.size();
  const size_t floorPlanDrawCount =
      (floorPlanGround_.indexCount >= 2u ? 1u : 0u) +
      (floorPlanSourceElevation_.indexCount >= 2u ? 1u : 0u);
  objectData_.reserve(totalDraws + floorPlanDrawCount);
  objectDrawCommands_.reserve(totalDraws + floorPlanDrawCount);
  objectDrawCommandOffsets_.reserve(totalDraws + floorPlanDrawCount);
  objectDrawCommandCounts_.reserve(totalDraws + floorPlanDrawCount);
  objectLodMetadata_.reserve(totalDraws);
  opaqueDrawCommands_.reserve(opaqueMeshDrawCount);
  opaqueSingleSidedDrawCommands_.reserve(opaqueMeshDrawCount);
  opaqueWindingFlippedDrawCommands_.reserve(opaqueMeshDrawCount);
  opaqueDoubleSidedDrawCommands_.reserve(opaqueMeshDrawCount);
  transparentDrawCommands_.reserve(transparentMeshDrawCount);
  transparentSingleSidedDrawCommands_.reserve(transparentMeshDrawCount);
  transparentWindingFlippedDrawCommands_.reserve(transparentMeshDrawCount);
  transparentDoubleSidedDrawCommands_.reserve(transparentMeshDrawCount);
  pointDrawLists_.reserve(opaquePointDrawCount, transparentPointDrawCount);
  curveDrawLists_.reserve(opaqueCurveDrawCount - opaqueStrokeDrawCount,
                          transparentCurveDrawCount -
                              transparentStrokeDrawCount);
  nativePointDrawLists_.reserve(opaquePointDrawCount,
                                transparentPointDrawCount);
  nativeCurveDrawLists_.reserve(opaqueCurveDrawCount - opaqueStrokeDrawCount,
                                transparentCurveDrawCount -
                                    transparentStrokeDrawCount);
  nativeCurveStrokeDrawLists_.reserve(opaqueStrokeDrawCount,
                                      transparentStrokeDrawCount);

  auto appendPendingDraw = [this, &clusterSpansByMeshId](
                               const PendingDraw &pending, bool allowMerge) {
    const uint32_t objectIndex = pending.objectIndex;
    if ((objectIndex % 128u) == 0u) {
      notifyLoadProgress("Indexing BIM objects");
    }
    const auto installedMetadata = elementMetadata_[objectIndex];
    auto object = pending.object;
    object.objectInfo.x = installedMetadata.materialIndex;
    const uint64_t temporalIdentity = nextTemporalObjectId_++;
    object.temporalInfo.z = static_cast<uint32_t>(temporalIdentity);
    object.temporalInfo.w = static_cast<uint32_t>(temporalIdentity >> 32u);
    objectData_.push_back(object);
    objectDrawCommandOffsets_.push_back(
        static_cast<uint32_t>(objectDrawCommands_.size()));
    objectDrawCommands_.push_back(DrawCommand{
        .objectIndex = objectIndex,
        .firstIndex = pending.firstIndex,
        .indexCount = pending.indexCount,
        .instanceCount = 1u,
    });
    objectDrawCommandCounts_.push_back(1u);
    BimObjectLodStreamingMetadata lodMetadata{};
    lodMetadata.objectIndex = objectIndex;
    lodMetadata.sourceElementIndex = installedMetadata.sourceElementIndex;
    lodMetadata.meshId = installedMetadata.meshId;
    lodMetadata.geometryKind = installedMetadata.geometryKind;
    if (installedMetadata.geometryKind == BimGeometryKind::Mesh) {
      if (const auto spanIt =
              clusterSpansByMeshId.find(installedMetadata.meshId);
          spanIt != clusterSpansByMeshId.end()) {
        lodMetadata.firstCluster = spanIt->second.firstCluster;
        lodMetadata.clusterCount = spanIt->second.clusterCount;
        lodMetadata.maxLodLevel = spanIt->second.maxLodLevel;
        lodMetadata.triangleCount = spanIt->second.triangleCount;
        lodMetadata.estimatedClusters = spanIt->second.estimatedClusters;
      }
    }
    objectLodMetadata_.push_back(lodMetadata);

    auto appendBucketCommand = [&](std::vector<DrawCommand> &commands) {
      appendDrawCommand(commands, objectIndex, pending.firstIndex,
                        pending.indexCount, allowMerge);
    };
    auto appendAggregateCommand = [&](std::vector<DrawCommand> &commands) {
      appendDrawCommand(commands, objectIndex, pending.firstIndex,
                        pending.indexCount, false);
    };

    switch (installedMetadata.geometryKind) {
    case BimGeometryKind::Points:
      if (pending.nativeIndexCount > 0u) {
        appendDrawCommandToGeometryLists(nativePointDrawLists_, pending.bucket,
                                         objectIndex, pending.nativeFirstIndex,
                                         pending.nativeIndexCount, allowMerge);
      } else {
        appendDrawCommandToGeometryLists(pointDrawLists_, pending.bucket,
                                         objectIndex, pending.firstIndex,
                                         pending.indexCount, allowMerge);
      }
      break;
    case BimGeometryKind::Curves:
      if (pending.authoredCurveStroke) {
        appendDrawCommandToGeometryLists(
            nativeCurveStrokeDrawLists_, pending.bucket, objectIndex,
            pending.firstIndex, pending.indexCount, allowMerge);
      } else if (pending.nativeIndexCount > 0u) {
        appendDrawCommandToGeometryLists(nativeCurveDrawLists_, pending.bucket,
                                         objectIndex, pending.nativeFirstIndex,
                                         pending.nativeIndexCount, allowMerge);
      } else {
        appendDrawCommandToGeometryLists(curveDrawLists_, pending.bucket,
                                         objectIndex, pending.firstIndex,
                                         pending.indexCount, allowMerge);
      }
      break;
    case BimGeometryKind::Mesh:
    default:
      switch (pending.bucket) {
      case DrawBucket::OpaqueSingleSided:
        appendAggregateCommand(opaqueDrawCommands_);
        appendBucketCommand(opaqueSingleSidedDrawCommands_);
        break;
      case DrawBucket::OpaqueWindingFlipped:
        appendAggregateCommand(opaqueDrawCommands_);
        appendBucketCommand(opaqueWindingFlippedDrawCommands_);
        break;
      case DrawBucket::OpaqueDoubleSided:
        appendAggregateCommand(opaqueDrawCommands_);
        appendBucketCommand(opaqueDoubleSidedDrawCommands_);
        break;
      case DrawBucket::TransparentSingleSided:
        appendAggregateCommand(transparentDrawCommands_);
        appendBucketCommand(transparentSingleSidedDrawCommands_);
        break;
      case DrawBucket::TransparentWindingFlipped:
        appendAggregateCommand(transparentDrawCommands_);
        appendBucketCommand(transparentWindingFlippedDrawCommands_);
        break;
      case DrawBucket::TransparentDoubleSided:
        appendAggregateCommand(transparentDrawCommands_);
        appendBucketCommand(transparentDoubleSidedDrawCommands_);
        break;
      }
      break;
    }
  };

  for (const PendingDraw &pending : opaquePendingDraws) {
    appendPendingDraw(pending, true);
  }
  for (const PendingDraw &pending : transparentPendingDraws) {
    appendPendingDraw(pending, false);
  }
  optimizedModelMetadata_.objectClusterReferenceCount = 0u;
  for (const BimObjectLodStreamingMetadata &lod : objectLodMetadata_) {
    if (lod.geometryKind == BimGeometryKind::Mesh) {
      optimizedModelMetadata_.objectClusterReferenceCount += lod.clusterCount;
      optimizedModelMetadata_.maxLodLevel =
          std::max(optimizedModelMetadata_.maxLodLevel, lod.maxLodLevel);
    }
  }
  refreshOptimizedModelMetadataCache(optimizedModelMetadata_,
                                     objectLodMetadata_);

  auto appendFloorPlanOverlay =
      [this, &sceneManager, &sourceObjects](BimFloorPlanOverlayData &overlay) {
        if (overlay.indexCount < 2u) {
          return;
        }
        for (auto &owner : overlay.lineOwnerIndices) {
          owner = owner < sourceObjects.size() ? sourceObjects[owner] : kInvalidMaterialIndex;
        }
        overlay.objectIndex = static_cast<uint32_t>(objectData_.size());
        container::gpu::ObjectData floorPlanObject =
            makeObjectData(glm::mat4(1.0f), sceneManager.defaultMaterialIndex(),
                           true, overlay.boundsCenter, overlay.boundsRadius);
        floorPlanObject.objectInfo.y = container::gpu::kObjectFlagDoubleSided;
        floorPlanObject.objectInfo.w = 0u;
    const uint64_t temporalIdentity = nextTemporalObjectId_++;
    floorPlanObject.temporalInfo.z = static_cast<uint32_t>(temporalIdentity);
    floorPlanObject.temporalInfo.w =
        static_cast<uint32_t>(temporalIdentity >> 32u);
    objectData_.push_back(floorPlanObject);
        DrawCommand floorPlanDrawCommand{
            .objectIndex = overlay.objectIndex,
            .firstIndex = overlay.firstIndex,
            .indexCount = overlay.indexCount,
            .instanceCount = 1u,
        };
        objectDrawCommandOffsets_.push_back(
            static_cast<uint32_t>(objectDrawCommands_.size()));
        objectDrawCommands_.push_back(floorPlanDrawCommand);
        objectDrawCommandCounts_.push_back(1u);
        overlay.drawCommands.push_back(floorPlanDrawCommand);
        const auto installStoreyCommands = [&](auto &byStorey) {
          for (auto &[storey, commands] : byStorey) {
            for (auto &command : commands) {
              command.objectIndex = overlay.objectIndex;
            }
          }
        };
        installStoreyCommands(overlay.storeyDrawCommands);
        installStoreyCommands(overlay.storeyIdDrawCommands);
      };
  appendFloorPlanOverlay(floorPlanGround_);
  appendFloorPlanOverlay(floorPlanSourceElevation_);
  installServiceRouteData(model, sourceObjects, sceneManager.defaultMaterialIndex());

  if (objectData_.empty()) {
    return;
  }
  notifyLoadProgress("Uploading BIM materials");
  sceneManager.uploadMaterialResources();
  notifyLoadProgress("Uploading BIM objects");
  ++objectDataRevision_;
  resizeObjectFrames(objectFrameCount_);
  notifyLoadProgress("Uploading BIM visibility data");
  uploadVisibilityFilterBuffers();
}

void BimManager::loadGltfFallback(
    const std::filesystem::path &path, float importScale,
    container::scene::SceneManager &sceneManager) {
  namespace gltf = container::geometry::gltf;
  // This fallback publishes decoded primitives as one default-material object.
  const auto model = gltf::LoadModelWithSource(container::util::pathToUtf8(path),
      gltf::StaticGeometryLoadOptions()).model;
  if (model.vertices().empty() || model.indices().empty() ||
      model.primitiveRanges().empty()) {
    throw std::runtime_error(modelLoadErrorPrefix("glTF", path));
  }
  metadataCatalog_->setModelUnitMetadata(fallbackUnitMetadata(importScale));
  uploadGeometry(model.vertices(), model.indices());

  const glm::mat4 transform = importScaleTransform(importScale);
  const uint32_t materialIndex = sceneManager.defaultMaterialIndex();
  container::gpu::ObjectData object =
      makeObjectData(transform, materialIndex, false, glm::vec3(0.0f), 0.0f);
  object.objectInfo.w = 1u;
  const uint64_t temporalIdentity = nextTemporalObjectId_++;
  object.temporalInfo.z = static_cast<uint32_t>(temporalIdentity);
  object.temporalInfo.w = static_cast<uint32_t>(temporalIdentity >> 32u);
  objectData_.push_back(object);
  objectDrawCommandOffsets_.push_back(
      static_cast<uint32_t>(objectDrawCommands_.size()));
  metadataCatalog_->clearLabels();
  const uint32_t semanticTypeId = metadataCatalog_->registerType("glTF");
  elementMetadata_.push_back(BimElementMetadata{
      .objectIndex = 0u,
      .sourceElementIndex = 0u,
      .meshId = 0u,
      .materialIndex = materialIndex,
      .semanticTypeId = semanticTypeId,
      .productIdentityId = 1u,
      .type = "glTF",
      .sourceId = container::util::pathToUtf8(path.lexically_normal()),
  });
  metadataIndex_->index(elementMetadata_.back());

  opaqueDrawCommands_.reserve(model.primitiveRanges().size());
  opaqueSingleSidedDrawCommands_.reserve(model.primitiveRanges().size());
  opaqueDoubleSidedDrawCommands_.reserve(model.primitiveRanges().size());
  uint32_t objectDrawCommandCount = 0u;
  for (const auto &primitive : model.primitiveRanges()) {
    if (primitive.indexCount == 0u) {
      continue;
    }

    DrawCommand command{};
    command.objectIndex = 0u;
    command.firstIndex = primitive.firstIndex;
    command.indexCount = primitive.indexCount;
    objectDrawCommands_.push_back(command);
    ++objectDrawCommandCount;
    opaqueDrawCommands_.push_back(command);
    if (primitive.disableBackfaceCulling) {
      opaqueDoubleSidedDrawCommands_.push_back(command);
    } else if (transformFlipsWinding(transform)) {
      opaqueWindingFlippedDrawCommands_.push_back(command);
    } else {
      opaqueSingleSidedDrawCommands_.push_back(command);
    }
  }
  objectDrawCommandCounts_.push_back(objectDrawCommandCount);

  elementMetadata_.seal();
  relationshipGraph_.build(elementMetadata_);
  ++objectDataRevision_;
  resizeObjectFrames(objectFrameCount_);
  uploadVisibilityFilterBuffers();
  if (!hasScene()) {
    clear();
    throw std::runtime_error(modelLoadErrorPrefix("glTF", path));
  }
  rebuildSceneStatisticsCache();
  loadedSourcePath_ = sourceIdentityPath(path);
}

void BimManager::adoptPreparedGeometry(PreparedScene& prepared,
                                        gpu::GeometryUploadResult& stagedGeometry) {
  if (geometryRevision_ == std::numeric_limits<uint64_t>::max())
    throw std::overflow_error("BIM geometry revision exhausted");
  const auto assetId = container::scene::SceneAssetId::mint();
  const auto targets = stagedGeometry.targets();
  const VkDeviceSize vertexBytes = targets[0].logicalSize;
  const VkDeviceSize indexBytes = targets[1].logicalSize;
  prepared.uploadIndices.resize(prepared.sourceIndexCount);
  vertices_ = std::move(prepared.uploadVertices);
  indices_ = std::move(prepared.uploadIndices);
  vertexBuffer_ = stagedGeometry.release(0);
  indexBuffer_ = stagedGeometry.release(1);
  vertexSlice_ = {vertexBuffer_.buffer, 0, vertexBytes};
  indexSlice_ = {indexBuffer_.buffer, 0, indexBytes};
  geometryAssetId_ = assetId;
  ++geometryRevision_;
}

void BimManager::uploadGeometry(
    std::span<const container::geometry::Vertex> vertices,
    std::span<const uint32_t> indices,
    std::optional<size_t> sourceIndexCount) {
  if (geometryRevision_ == std::numeric_limits<uint64_t>::max())
    throw std::overflow_error("BIM geometry revision exhausted");
  ++geometryRevision_;
  geometryAssetId_ = {};
  vertices_.clear();
  indices_.clear();
  if (vertices.empty() || indices.empty()) {
    return;
  }
  const auto assetId = container::scene::SceneAssetId::mint();
  // CPU queries and ray geometry consume the original topology. The raster
  // index buffer also includes generated ranges after the source indices.
  const auto sourceIndices = indices.first(sourceIndexCount.value_or(indices.size()));

  if (loadProgressCallback_) {
    const auto copyWithProgress = [this](auto &destination, auto source) {
      constexpr size_t kCopyChunk = 65536u;
      destination.reserve(source.size());
      for (size_t offset = 0; offset < source.size(); offset += kCopyChunk) {
        const size_t count = std::min(kCopyChunk, source.size() - offset);
        destination.insert(destination.end(), source.begin() + offset,
                            source.begin() + offset + count);
        notifyLoadProgress("Staging BIM geometry");
      }
    };
    copyWithProgress(vertices_, vertices);
    copyWithProgress(indices_, sourceIndices);
  } else {
    vertices_.assign(vertices.begin(), vertices.end());
    indices_.assign(sourceIndices.begin(), sourceIndices.end());
  }

  const VkDeviceSize vertexBufferSize = static_cast<VkDeviceSize>(
      sizeof(container::geometry::Vertex) * vertices.size());
  const VkDeviceSize indexBufferSize =
      static_cast<VkDeviceSize>(sizeof(uint32_t) * indices.size());

  vertexBuffer_ = allocationManager_.uploadBuffer(
      {reinterpret_cast<const std::byte *>(vertices.data()),
       static_cast<size_t>(vertexBufferSize)},
      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
  notifyLoadProgress("Uploading BIM indices");
  indexBuffer_ = allocationManager_.uploadBuffer(
      {reinterpret_cast<const std::byte *>(indices.data()),
       static_cast<size_t>(indexBufferSize)},
      VK_BUFFER_USAGE_INDEX_BUFFER_BIT);

  vertexSlice_ = {vertexBuffer_.buffer, 0, vertexBufferSize};
  indexSlice_ = {indexBuffer_.buffer, 0, indexBufferSize};
  geometryAssetId_ = assetId;
}

void BimManager::destroyMeshletResidencyBuffers() {
  if (meshletClusterBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(meshletClusterBuffer_);
  }
  if (meshletObjectLodBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(meshletObjectLodBuffer_);
  }
  if (meshletResidencyBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(meshletResidencyBuffer_);
  }
  meshletResidencyStats_ = {};
  ++meshletResidencyRevision_;
  for (auto& frame : visibilityFrames_) {
    frame.residencyDescriptorsDirty = true;
    frame.camera = VK_NULL_HANDLE;
    frame.objects = VK_NULL_HANDLE;
  }
  meshletResidencyDispatchPending_ = false;
}

void BimManager::destroyMeshletResidencyComputeResources() {
  pipelineManager_.destroyPipeline(meshletResidencyPipeline_);
  pipelineManager_.destroyPipelineLayout(meshletResidencyPipelineLayout_);
  pipelineManager_.destroyDescriptorSetLayout(meshletResidencySetLayout_);
  meshletResidencyDispatchPending_ = false;
}

void BimManager::destroyVisibilityFilterBuffers() {
  if (visibilityFilterMetadataBuffer_.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(visibilityFilterMetadataBuffer_);
  }
  visibilityFilterMetadata_.clear();
  visibilityFilterStats_ = {};
  visibilityFilterStats_.computeReady = visibilityFilterPipeline_ != VK_NULL_HANDLE;
  visibilityFilterSettings_ = {};
  for (auto& frame : visibilityFrames_) {
    allocationManager_.destroyBuffer(frame.mask);
    frame.filterDescriptorsDirty = true;
    frame.filterDispatchPending = false;
    frame.maskCurrent = false;
    frame.maskAllVisible = false;
  }
}

void BimManager::destroyVisibilityFilterComputeResources() {
  pipelineManager_.destroyPipeline(visibilityFilterPipeline_);
  pipelineManager_.destroyPipelineLayout(visibilityFilterPipelineLayout_);
  pipelineManager_.destroyDescriptorSetLayout(visibilityFilterSetLayout_);
  visibilityFilterStats_.computeReady = false;
  visibilityFilterStats_.dispatchPending = false;
}

void BimManager::createVisibilityFilterResources(
    const std::filesystem::path &shaderDir) {
  if (visibilityFilterPipeline_ != VK_NULL_HANDLE) {
    return;
  }
  if (visibilityFilterSetLayout_ != VK_NULL_HANDLE ||
      visibilityFilterPipelineLayout_ != VK_NULL_HANDLE) {
    destroyVisibilityFilterComputeResources();
  }
  if (!device_) {
    throw std::runtime_error(
        "BimManager::createVisibilityFilterResources requires a device");
  }

  const std::array<VkDescriptorSetLayoutBinding, 2> bindings{{
      {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
  }};
  const std::vector<VkDescriptorBindingFlags> flags(bindings.size(), 0u);
  visibilityFilterSetLayout_ = pipelineManager_.createDescriptorSetLayout(
      {bindings.begin(), bindings.end()}, flags);
  VkPushConstantRange pcRange{};
  pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  pcRange.offset = 0;
  pcRange.size = sizeof(BimVisibilityFilterPushConstants);
  visibilityFilterPipelineLayout_ = pipelineManager_.createPipelineLayout(
      {visibilityFilterSetLayout_}, {pcRange});

  const std::filesystem::path compPath =
      shaderDir / "spv_shaders" / "bim_visibility_filter.comp.spv";
  if (!std::filesystem::exists(compPath)) {
    visibilityFilterStats_.computeReady = false;
    visibilityFrame().filterDescriptorsDirty = true;
    return;
  }

  visibilityFilterPipeline_ = pipelineManager_.createComputePipeline(
      compPath, visibilityFilterPipelineLayout_, "bim_visibility_filter");
  visibilityFilterStats_.computeReady = visibilityFilterPipeline_ != VK_NULL_HANDLE;
}

void BimManager::writeVisibilityFilterDescriptorSet() {
  auto& frame = visibilityFrame();
  if (frame.filterSet == VK_NULL_HANDLE ||
      visibilityFilterMetadataBuffer_.buffer == VK_NULL_HANDLE ||
      frame.mask.buffer == VK_NULL_HANDLE ||
      visibilityFilterStats_.metadataBufferBytes == 0u ||
      visibilityFilterStats_.visibilityMaskBufferBytes == 0u) {
    frame.filterDescriptorsDirty = true;
    frame.filterDispatchPending = false;
    visibilityFilterStats_.dispatchPending = false;
    return;
  }

  const std::array<VkDescriptorBufferInfo, 2> bufferInfos{{
      {visibilityFilterMetadataBuffer_.buffer, 0,
       visibilityFilterStats_.metadataBufferBytes},
      {frame.mask.buffer, 0,
       visibilityFilterStats_.visibilityMaskBufferBytes},
  }};
  std::array<VkWriteDescriptorSet, 2> writes{};
  for (uint32_t binding = 0; binding < writes.size(); ++binding) {
    writes[binding].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[binding].dstSet = frame.filterSet;
    writes[binding].dstBinding = binding;
    writes[binding].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[binding].descriptorCount = 1;
    writes[binding].pBufferInfo = &bufferInfos[binding];
  }
  vkUpdateDescriptorSets(device_->device(),
                         static_cast<uint32_t>(writes.size()), writes.data(), 0,
                         nullptr);
  frame.filterDescriptorsDirty = false;
  visibilityFilterStats_.computeReady =
      visibilityFilterPipeline_ != VK_NULL_HANDLE;
  frame.filterDispatchPending =
      visibilityFilterStats_.computeReady &&
      visibilityFilterStats_.objectCount > 0u &&
      !frame.maskCurrent &&
      (visibilityFilterHasActiveMask(visibilityFilterSettings_) ||
       !frame.maskAllVisible);
  visibilityFilterStats_.dispatchPending = frame.filterDispatchPending;
}

void BimManager::destroyDrawCompactionBuffers(
    BimDrawCompactionSlotResources &slot) {
  if (slot.inputBuffer.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(slot.inputBuffer);
  }
  if (slot.indirectBuffer.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(slot.indirectBuffer);
  }
  if (slot.countBuffer.buffer != VK_NULL_HANDLE) {
    allocationManager_.destroyBuffer(slot.countBuffer);
  }
  slot.uploadScratch.clear();
  slot.stats = {};
  slot.stats.computeReady =
      drawCompactionSupported() && drawCompactionPipeline_ != VK_NULL_HANDLE;
  slot.inputSourceData = nullptr;
  slot.inputSourceSize = 0u;
  slot.inputSourceRevision = 0u;
  slot.descriptorsDirty = true;
  slot.dispatchPending = false;
}

void BimManager::destroyDrawCompactionBuffers() {
  for (auto& frame : visibilityFrames_)
    for (auto& slot : frame.draws) destroyDrawCompactionBuffers(slot);
}

void BimManager::invalidateDrawCompactionOutputs(bool requestDispatch) {
  auto& frame = visibilityFrame();
  for (BimDrawCompactionSlotResources &slot : frame.draws) {
    slot.stats.drawsValid = false;
    const bool canDispatch = requestDispatch && slot.stats.computeReady &&
                             slot.stats.inputDrawCount > 0u &&
                             slot.stats.outputCapacity > 0u;
    slot.dispatchPending = canDispatch;
    slot.stats.dispatchPending = canDispatch;
  }
}

void BimManager::destroyDrawCompactionComputeResources() {
  pipelineManager_.destroyPipeline(drawCompactionPipeline_);
  pipelineManager_.destroyPipelineLayout(drawCompactionPipelineLayout_);
  pipelineManager_.destroyDescriptorSetLayout(drawCompactionSetLayout_);
}

void BimManager::createDrawCompactionResources(
    const std::filesystem::path &shaderDir) {
  if (drawCompactionPipeline_ != VK_NULL_HANDLE) {
    return;
  }
  if (drawCompactionSetLayout_ != VK_NULL_HANDLE ||
      drawCompactionPipelineLayout_ != VK_NULL_HANDLE) {
    destroyDrawCompactionComputeResources();
  }
  if (!device_) {
    throw std::runtime_error(
        "BimManager::createDrawCompactionResources requires a device");
  }

  const std::array<VkDescriptorSetLayoutBinding, 5> bindings{{
      {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
  }};
  const std::vector<VkDescriptorBindingFlags> flags(bindings.size(), 0u);
  drawCompactionSetLayout_ = pipelineManager_.createDescriptorSetLayout(
      {bindings.begin(), bindings.end()}, flags);

  VkPushConstantRange pcRange{};
  pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  pcRange.offset = 0;
  pcRange.size = sizeof(BimDrawCompactionPushConstants);
  drawCompactionPipelineLayout_ = pipelineManager_.createPipelineLayout(
      {drawCompactionSetLayout_}, {pcRange});

  const auto compPath = shaderDir / "spv_shaders" / "bim_draw_compact.comp.spv";
  if (std::filesystem::exists(compPath))
    drawCompactionPipeline_ = pipelineManager_.createComputePipeline(
        compPath, drawCompactionPipelineLayout_, "bim_draw_compact");
}

void BimManager::destroyViewportOcclusionResources() {
  pipelineManager_.destroyPipeline(viewportOcclusionPipeline_);
  pipelineManager_.destroyPipelineLayout(viewportOcclusionPipelineLayout_);
  pipelineManager_.destroyDescriptorSetLayout(viewportOcclusionSetLayout_);
}

void BimManager::createViewportOcclusionResources(const std::filesystem::path &shaderDir) {
  const std::array<VkDescriptorSetLayoutBinding, 4> bindings{{
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
  }};
  viewportOcclusionSetLayout_ = pipelineManager_.createDescriptorSetLayout(
      {bindings.begin(), bindings.end()}, std::vector<VkDescriptorBindingFlags>(bindings.size()));
  const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
  viewportOcclusionPipelineLayout_ = pipelineManager_.createPipelineLayout(
      {viewportOcclusionSetLayout_}, {range});
  const auto path = shaderDir / "spv_shaders" / "bim_viewport_occlusion.comp.spv";
  if (std::filesystem::exists(path)) {
    viewportOcclusionPipeline_ = pipelineManager_.createComputePipeline(
        path, viewportOcclusionPipelineLayout_, "bim_viewport_occlusion");
  }
}

void BimManager::createMeshletResidencyResources(
    const std::filesystem::path &shaderDir) {
  if (visibilityDescriptorPool_ != VK_NULL_HANDLE) return;
  if (meshletResidencySetLayout_ != VK_NULL_HANDLE ||
      meshletResidencyPipelineLayout_ != VK_NULL_HANDLE) {
    destroyMeshletResidencyComputeResources();
    destroyVisibilityFilterComputeResources();
    destroyDrawCompactionComputeResources();
    destroyViewportOcclusionResources();
  }
  const auto imageCount = static_cast<uint32_t>(objectFrameCount_);
  if (!device_) {
    throw std::runtime_error(
        "BimManager::createMeshletResidencyResources requires a device");
  }

  const std::array<VkDescriptorSetLayoutBinding, 5> bindings{{
      {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
      {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
       nullptr},
  }};
  const std::vector<VkDescriptorBindingFlags> flags(bindings.size(), 0u);
  meshletResidencySetLayout_ = pipelineManager_.createDescriptorSetLayout(
      {bindings.begin(), bindings.end()}, flags);

  VkPushConstantRange pcRange{};
  pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  pcRange.offset = 0;
  pcRange.size = sizeof(BimMeshletResidencyPushConstants);
  meshletResidencyPipelineLayout_ = pipelineManager_.createPipelineLayout(
      {meshletResidencySetLayout_}, {pcRange});

  const std::filesystem::path compPath =
      shaderDir / "spv_shaders" / "bim_meshlet_residency.comp.spv";
  if (std::filesystem::exists(compPath))
    meshletResidencyPipeline_ = pipelineManager_.createComputePipeline(
        compPath, meshletResidencyPipelineLayout_, "bim_meshlet_residency");
  meshletResidencyStats_.computeReady = meshletResidencyPipeline_ != VK_NULL_HANDLE;
  createVisibilityFilterResources(shaderDir);
  createDrawCompactionResources(shaderDir);
  createViewportOcclusionResources(shaderDir);
  resizeVisibilityFrames(imageCount);
}

void BimManager::updateMeshletResidencySettings(
    const BimMeshletResidencySettings &settings) {
  meshletResidencySettings_ = settings;
  meshletResidencySettings_.screenErrorPixels =
      std::clamp(meshletResidencySettings_.screenErrorPixels, 0.25f, 64.0f);
  meshletResidencySettings_.viewportHeightPixels =
      std::max(meshletResidencySettings_.viewportHeightPixels, 1.0f);
  meshletResidencyDispatchPending_ = meshletResidencyStats_.gpuResident;
  meshletResidencyStats_.dispatchPending = meshletResidencyDispatchPending_;
}

void BimManager::beginVisibilityFrame(uint32_t imageIndex) {
  if (imageIndex >= visibilityFrames_.size())
    throw std::out_of_range("BIM visibility image is out of range");
  visibilityImage_ = imageIndex;
  if (visibilityFrame().maskRevision != visibilityFilterRevision_)
    visibilityFrame().maskCurrent = false;
}

bool BimManager::beginViewportCulling(bool requested) {
  auto &frame = visibilityFrame();
  frame.viewportCullingRequested = requested && drawCompactionSupported() &&
      meshletResidencyStats_.computeReady && drawCompactionPipeline_ != VK_NULL_HANDLE;
  frame.viewportFrustumCurrent = false;
  frame.viewportOcclusionCurrent = false;
  return frame.viewportCullingRequested;
}

void BimManager::discardViewportCulling(uint32_t imageIndex) noexcept {
  if (imageIndex >= visibilityFrames_.size())
    return;

  auto &frame = visibilityFrames_[imageIndex];
  frame.viewportCullingRequested = false;
  frame.viewportFrustumCurrent = false;
  frame.viewportOcclusionCurrent = false;
  frame.compactionResidencyRevision = 0u;
  if (visibilityFilterPipeline_ != VK_NULL_HANDLE) {
    // The filter may have published readiness while recording its dispatch.
    frame.maskCurrent = false;
    frame.maskAllVisible = false;
  }
  frame.filterDispatchPending = false;
  if (imageIndex == visibilityImage_)
    visibilityFilterStats_.dispatchPending = false;
  for (auto &slot : frame.draws) {
    slot.stats.drawsValid = false;
    slot.dispatchPending = false;
    slot.stats.dispatchPending = false;
  }
  meshletResidencyDispatchPending_ = meshletResidencyStats_.computeReady;
  meshletResidencyStats_.dispatchPending = meshletResidencyDispatchPending_;
}

bool BimManager::viewportFrustumReady(uint32_t imageIndex) const {
  if (imageIndex >= visibilityFrames_.size() || !visibilityFrames_[imageIndex].viewportFrustumCurrent) {
    return false;
  }
  return std::ranges::any_of(kViewportOpaqueSlots, [this, imageIndex](BimDrawCompactionSlot slot) {
    return drawCompactionReady(slot, imageIndex);
  });
}

bool BimManager::viewportOcclusionReady(uint32_t imageIndex) const {
  return viewportFrustumReady(imageIndex) && visibilityFrames_[imageIndex].viewportOcclusionCurrent;
}

void BimManager::releaseVisibilityFrames(std::vector<VisibilityFrame>& frames) noexcept {
  for (auto& frame : frames) {
    allocationManager_.destroyBuffer(frame.mask);
    for (auto& slot : frame.draws) destroyDrawCompactionBuffers(slot);
  }
}

void BimManager::destroyVisibilityFrames() noexcept {
  if (visibilityDescriptorPool_)
    destroyOwnedDescriptorPool(device_->device(), std::exchange(visibilityDescriptorPool_, VK_NULL_HANDLE), nullptr);
  releaseVisibilityFrames(visibilityFrames_);
}

void BimManager::resizeVisibilityFrames(uint32_t imageCount) {
  if (visibilityDescriptorPool_ && visibilityFrames_.size() == imageCount) return;
  constexpr uint32_t setCount = 3 + static_cast<uint32_t>(kBimDrawCompactionSlotCount);
  constexpr uint32_t storageCount = 8 + 5 * static_cast<uint32_t>(kBimDrawCompactionSlotCount);
  if (!imageCount || imageCount > std::numeric_limits<uint32_t>::max() / storageCount)
    throw std::invalid_argument("Invalid BIM visibility image count");
  const auto device = device_->device();
  const std::array<VkDescriptorPoolSize, 3> sizes{{
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, storageCount * imageCount},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * imageCount},
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, imageCount}}};
  const VkDescriptorPoolCreateInfo poolInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = setCount * imageCount,
      .poolSizeCount = static_cast<uint32_t>(sizes.size()),
      .pPoolSizes = sizes.data()};
  std::vector<VisibilityFrame> frames(imageCount);
  VkDescriptorPool pool{};
  if (createOwnedDescriptorPool(device, &poolInfo, nullptr, &pool) != VK_SUCCESS)
    throw std::runtime_error("Failed to allocate BIM visibility frame pool");
  try {
    std::array<VkDescriptorSetLayout, setCount> layouts{};
    layouts.fill(drawCompactionSetLayout_);
    layouts[0] = meshletResidencySetLayout_;
    layouts[1] = visibilityFilterSetLayout_;
    layouts[2] = viewportOcclusionSetLayout_;
    const VkDescriptorSetAllocateInfo allocate{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool,
        .descriptorSetCount = setCount,
        .pSetLayouts = layouts.data()};
    const std::vector<uint32_t> mask(visibilityFilterMetadata_.size(), 1u);
    for (auto& frame : frames) {
      std::array<VkDescriptorSet, setCount> sets{};
      if (vkAllocateDescriptorSets(device, &allocate, sets.data()) != VK_SUCCESS)
        throw std::runtime_error("Failed to allocate BIM visibility frame sets");
      frame.residencySet = sets[0];
      frame.filterSet = sets[1];
      frame.viewportOcclusionSet = sets[2];
      std::copy(sets.begin() + 3, sets.end(), frame.drawSets.begin());
      if (!mask.empty()) {
        frame.mask = allocationManager_.uploadBuffer(std::as_bytes(std::span(mask)),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        frame.maskAllVisible = true;
        frame.maskCurrent = !visibilityFilterHasActiveMask(visibilityFilterSettings_);
        if (frame.maskCurrent) frame.maskRevision = visibilityFilterRevision_;
      }
    }
  } catch (...) {
    destroyOwnedDescriptorPool(device, pool, nullptr);
    releaseVisibilityFrames(frames);
    throw;
  }

  destroyOwnedDescriptorPool(device, std::exchange(visibilityDescriptorPool_, pool), nullptr);
  visibilityFrames_.swap(frames);
  visibilityImage_ = 0;
  releaseVisibilityFrames(frames);
}

void BimManager::updateVisibilityFilterSettings(const BimDrawFilter &filter, uint32_t imageIndex) {
  beginVisibilityFrame(imageIndex);
  auto& frame = visibilityFrame();
  BimVisibilityFilterPushConstants settings{};
  settings.objectCount = static_cast<uint32_t>(
      std::min<size_t>(visibilityFilterStats_.objectCount,
                       std::numeric_limits<uint32_t>::max()));
  settings.selectedObjectIndex = filter.selectedObjectIndex;
  settings.drawBudgetMaxObjects = filter.drawBudgetMaxObjects;

  auto setLabelFilter = [&](bool enabled, const std::string &label,
                            BimMetadataSemanticCategory category, uint32_t flag,
                            uint32_t &targetId) {
    if (!enabled || label.empty()) {
      return;
    }
    settings.flags |= flag;
    targetId = metadataCatalog_->semanticIdForCategory(category, label);
  };

  setLabelFilter(filter.typeFilterEnabled, filter.type,
                 BimMetadataSemanticCategory::Type, kBimVisibilityFilterType,
                 settings.typeId);
  if (filter.storeyFilterEnabled && !filter.storeyId.empty()) {
    settings.flags |= kBimVisibilityFilterStorey | kBimVisibilityFilterStoreyIdentity;
    settings.storeyId = metadataCatalog_->storeyIdentityId(filter.storeyId);
  } else {
    setLabelFilter(filter.storeyFilterEnabled, filter.storey,
                   BimMetadataSemanticCategory::Storey,
                   kBimVisibilityFilterStorey, settings.storeyId);
  }
  setLabelFilter(filter.materialFilterEnabled, filter.material,
                 BimMetadataSemanticCategory::Material,
                 kBimVisibilityFilterMaterial, settings.materialId);
  setLabelFilter(filter.disciplineFilterEnabled, filter.discipline,
                 BimMetadataSemanticCategory::Discipline,
                 kBimVisibilityFilterDiscipline, settings.disciplineId);
  setLabelFilter(filter.phaseFilterEnabled, filter.phase,
                 BimMetadataSemanticCategory::Phase, kBimVisibilityFilterPhase,
                 settings.phaseId);
  setLabelFilter(filter.fireRatingFilterEnabled, filter.fireRating,
                 BimMetadataSemanticCategory::FireRating,
                 kBimVisibilityFilterFireRating, settings.fireRatingId);
  setLabelFilter(filter.loadBearingFilterEnabled, filter.loadBearing,
                 BimMetadataSemanticCategory::LoadBearing,
                 kBimVisibilityFilterLoadBearing, settings.loadBearingId);
  setLabelFilter(filter.statusFilterEnabled, filter.status,
                 BimMetadataSemanticCategory::Status,
                 kBimVisibilityFilterStatus, settings.statusId);

  if (filter.drawBudgetEnabled && filter.drawBudgetMaxObjects > 0u) {
    settings.flags |= kBimVisibilityFilterDrawBudget;
  }
  if (filter.isolateSelection &&
      filter.selectedObjectIndex != std::numeric_limits<uint32_t>::max()) {
    settings.flags |= kBimVisibilityFilterIsolateSelection;
  }
  if (filter.hideSelection &&
      filter.selectedObjectIndex != std::numeric_limits<uint32_t>::max()) {
    settings.flags |= kBimVisibilityFilterHideSelection;
  }
  if (const auto selected =
          metadataForObject(filter.selectedObjectIndex)) {
    settings.selectedProductId = selected->productIdentityId;
  }

  const bool settingsChanged =
      !sameVisibilityFilterSettings(visibilityFilterSettings_, settings);
  if (settingsChanged) ++visibilityFilterRevision_;
  const bool activeMask = visibilityFilterHasActiveMask(settings);
  const bool rowSettingsChanged = frame.maskRevision != visibilityFilterRevision_;
  visibilityFilterSettings_ = settings;

  if (!visibilityFilterStats_.gpuResident ||
      visibilityFilterStats_.objectCount == 0u) {
    frame.maskCurrent = false;
    frame.maskAllVisible = false;
    frame.filterDispatchPending = false;
    visibilityFilterStats_.dispatchPending = false;
    invalidateDrawCompactionOutputs(false);
    return;
  }

  // The upload path seeds an all-visible mask, so inactive filters can reuse it
  // instead of redispatching a full object-count compute pass every frame.
  if (!activeMask && frame.maskAllVisible) {
    frame.maskCurrent = true;
    frame.maskRevision = visibilityFilterRevision_;
    frame.filterDispatchPending = false;
  } else if (!rowSettingsChanged && frame.maskCurrent) {
    frame.filterDispatchPending = false;
  } else if (visibilityFilterStats_.computeReady &&
             frame.filterSet != VK_NULL_HANDLE) {
    frame.maskCurrent = false;
    frame.filterDispatchPending = true;
  } else {
    frame.maskCurrent = false;
    frame.filterDispatchPending = false;
  }

  visibilityFilterStats_.dispatchPending = frame.filterDispatchPending;
  if (rowSettingsChanged || frame.filterDispatchPending) {
    invalidateDrawCompactionOutputs(visibilityMaskReadyForDrawCompaction());
  }
}

bool BimManager::visibilityMaskReadyForDrawCompaction() const {
  return visibilityMaskReadyForDrawCompaction(visibilityImage_);
}

bool BimManager::visibilityMaskReadyForDrawCompaction(uint32_t imageIndex) const {
  if (imageIndex >= visibilityFrames_.size()) return false;
  const auto& frame = visibilityFrames_[imageIndex];
  if (!visibilityFilterStats_.gpuResident ||
      visibilityFilterStats_.objectCount == 0u ||
      frame.mask.buffer == VK_NULL_HANDLE ||
      visibilityFilterStats_.visibilityMaskBufferBytes == 0u) {
    return false;
  }
  if (!visibilityFilterHasActiveMask(visibilityFilterSettings_)) {
    return frame.maskAllVisible;
  }
  // Active filters require a completed compute pass. A resident all-visible
  // mask alone is not enough, otherwise missing filter shaders would bypass
  // CPU-filtered BIM draw lists.
  return visibilityFilterStats_.computeReady &&
         !frame.filterDescriptorsDirty && !frame.filterDispatchPending &&
         frame.maskCurrent && frame.maskRevision == visibilityFilterRevision_;
}

bool BimManager::drawCompactionSupported() const {
  return device_ != nullptr &&
         device_->enabledFeatures().drawIndirectFirstInstance == VK_TRUE &&
         device_->enabledFeatures().multiDrawIndirect == VK_TRUE &&
         device_->enabledVulkan12Features().drawIndirectCount == VK_TRUE;
}

void BimManager::writeMeshletResidencyDescriptorSet(
    VkBuffer cameraBuffer, VkDeviceSize cameraBufferSize, VkBuffer objectBuffer,
    VkDeviceSize objectBufferSize) {
  auto& frame = visibilityFrame();
  if (cameraBuffer != VK_NULL_HANDLE && cameraBufferSize > 0u) {
    frame.camera = cameraBuffer;
    frame.cameraBytes = cameraBufferSize;
  }
  if (objectBuffer != VK_NULL_HANDLE && objectBufferSize > 0u) {
    frame.objects = objectBuffer;
    frame.objectBytes = objectBufferSize;
  }

  if (frame.residencySet == VK_NULL_HANDLE ||
      meshletClusterBuffer_.buffer == VK_NULL_HANDLE ||
      meshletObjectLodBuffer_.buffer == VK_NULL_HANDLE ||
      meshletResidencyBuffer_.buffer == VK_NULL_HANDLE ||
      frame.camera == VK_NULL_HANDLE ||
      frame.objects == VK_NULL_HANDLE ||
      meshletResidencyStats_.clusterBufferBytes == 0u ||
      meshletResidencyStats_.objectLodBufferBytes == 0u ||
      meshletResidencyStats_.residencyBufferBytes == 0u ||
      frame.cameraBytes == 0u ||
      frame.objectBytes == 0u) {
    frame.residencyDescriptorsDirty = true;
    meshletResidencyDispatchPending_ = false;
    meshletResidencyStats_.dispatchPending = false;
    return;
  }

  const std::array<VkDescriptorBufferInfo, 5> bufferInfos{{
      {meshletClusterBuffer_.buffer, 0,
       meshletResidencyStats_.clusterBufferBytes},
      {meshletObjectLodBuffer_.buffer, 0,
       meshletResidencyStats_.objectLodBufferBytes},
      {meshletResidencyBuffer_.buffer, 0,
       meshletResidencyStats_.residencyBufferBytes},
      {frame.camera, 0, frame.cameraBytes},
      {frame.objects, 0, frame.objectBytes},
  }};
  std::array<VkWriteDescriptorSet, 5> writes{};
  for (uint32_t binding = 0; binding < writes.size(); ++binding) {
    writes[binding].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[binding].dstSet = frame.residencySet;
    writes[binding].dstBinding = binding;
    writes[binding].descriptorType = binding == 3u
                                         ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                         : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[binding].descriptorCount = 1;
    writes[binding].pBufferInfo = &bufferInfos[binding];
  }
  vkUpdateDescriptorSets(device_->device(),
                         static_cast<uint32_t>(writes.size()), writes.data(), 0,
                         nullptr);
  frame.residencyDescriptorsDirty = false;
  meshletResidencyStats_.computeReady =
      meshletResidencyPipeline_ != VK_NULL_HANDLE;
  meshletResidencyDispatchPending_ = meshletResidencyStats_.computeReady;
  meshletResidencyStats_.dispatchPending = meshletResidencyDispatchPending_;
}

void BimManager::recordVisibilityFilterUpdate(VkCommandBuffer cmd) {
  auto& frame = visibilityFrame();
  if (cmd == VK_NULL_HANDLE || visibilityFilterPipeline_ == VK_NULL_HANDLE ||
      visibilityFilterPipelineLayout_ == VK_NULL_HANDLE ||
      frame.filterSet == VK_NULL_HANDLE ||
      visibilityFilterStats_.objectCount == 0u) {
    return;
  }
  if (frame.filterDescriptorsDirty) {
    writeVisibilityFilterDescriptorSet();
  }
  if (frame.filterDescriptorsDirty || !frame.filterDispatchPending) {
    return;
  }

  BimVisibilityFilterPushConstants pushConstants = visibilityFilterSettings_;
  pushConstants.objectCount = static_cast<uint32_t>(
      std::min<size_t>(visibilityFilterStats_.objectCount,
                       std::numeric_limits<uint32_t>::max()));

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    visibilityFilterPipeline_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          visibilityFilterPipelineLayout_, 0, 1,
                          &frame.filterSet, 0, nullptr);
  vkCmdPushConstants(cmd, visibilityFilterPipelineLayout_,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0,
                     sizeof(BimVisibilityFilterPushConstants), &pushConstants);
  const uint32_t groupCount = (pushConstants.objectCount + 63u) / 64u;
  vkCmdDispatch(cmd, groupCount, 1, 1);

  VkMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0,
                       nullptr, 0, nullptr);

  frame.filterDispatchPending = false;
  visibilityFilterStats_.dispatchPending = false;
  frame.maskCurrent = true;
  frame.maskRevision = visibilityFilterRevision_;
  frame.maskAllVisible =
      !visibilityFilterHasActiveMask(pushConstants);
  invalidateDrawCompactionOutputs(true);
}

void BimManager::recordMeshletResidencyUpdate(VkCommandBuffer cmd,
                                              VkBuffer cameraBuffer,
                                              VkDeviceSize cameraBufferSize,
                                              VkBuffer objectBuffer,
                                              VkDeviceSize objectBufferSize) {
  auto& frame = visibilityFrame();
  if (cmd == VK_NULL_HANDLE || meshletResidencyPipeline_ == VK_NULL_HANDLE ||
      meshletResidencyPipelineLayout_ == VK_NULL_HANDLE ||
      frame.residencySet == VK_NULL_HANDLE ||
      meshletResidencyStats_.objectCount == 0u) {
    return;
  }
  if (meshletResidencySettings_.pauseStreaming) {
    meshletResidencyStats_.dispatchPending = meshletResidencyDispatchPending_;
    return;
  }
  if (frame.residencyDescriptorsDirty ||
      frame.camera != cameraBuffer ||
      frame.cameraBytes != cameraBufferSize ||
      frame.objects != objectBuffer ||
      frame.objectBytes != objectBufferSize) {
    writeMeshletResidencyDescriptorSet(cameraBuffer, cameraBufferSize,
                                       objectBuffer, objectBufferSize);
  }
  if (frame.residencyDescriptorsDirty || !meshletResidencyDispatchPending_) {
    return;
  }

  BimMeshletResidencyPushConstants pushConstants{};
  pushConstants.objectCount = static_cast<uint32_t>(
      std::min<size_t>(meshletResidencyStats_.objectCount,
                       std::numeric_limits<uint32_t>::max()));
  pushConstants.forceResident =
      meshletResidencySettings_.forceResident ? 1u : 0u;
  pushConstants.drawBudgetMaxObjects =
      meshletResidencySettings_.drawBudgetEnabled
          ? meshletResidencySettings_.drawBudgetMaxObjects
          : 0u;
  pushConstants.selectedObjectIndex =
      meshletResidencySettings_.selectedObjectIndex;
  pushConstants.lodBias = meshletResidencySettings_.lodBias;
  pushConstants.screenErrorPixels = meshletResidencySettings_.screenErrorPixels;
  pushConstants.viewportHeightPixels =
      meshletResidencySettings_.viewportHeightPixels;
  pushConstants.flags =
      (meshletResidencySettings_.autoLod ? 1u : 0u) |
      (meshletResidencySettings_.drawBudgetEnabled ? 2u : 0u) |
      (meshletResidencySettings_.keepSelectedResident ? 4u : 0u) |
      (meshletResidencySettings_.pauseStreaming ? 8u : 0u) |
      (frame.viewportCullingRequested ? kBimResidencyComputeViewportFrustum : 0u);

  const VkBufferMemoryBarrier2 beforeWrite{
      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = meshletResidencyBuffer_.buffer,
      .size = VK_WHOLE_SIZE};
  const VkDependencyInfo dependency{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .bufferMemoryBarrierCount = 1,
      .pBufferMemoryBarriers = &beforeWrite};
  vkCmdPipelineBarrier2(cmd, &dependency);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    meshletResidencyPipeline_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          meshletResidencyPipelineLayout_, 0, 1,
                          &frame.residencySet, 0, nullptr);
  vkCmdPushConstants(cmd, meshletResidencyPipelineLayout_,
                     VK_SHADER_STAGE_COMPUTE_BIT, 0,
                     sizeof(BimMeshletResidencyPushConstants), &pushConstants);
  const uint32_t groupCount = (pushConstants.objectCount + 63u) / 64u;
  vkCmdDispatch(cmd, groupCount, 1, 1);

  VkMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask =
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                       0, 1, &barrier, 0, nullptr, 0, nullptr);

  meshletResidencyDispatchPending_ =
      meshletResidencySettings_.autoLod ||
      meshletResidencySettings_.drawBudgetEnabled;
  meshletResidencyStats_.dispatchPending = meshletResidencyDispatchPending_;
  frame.viewportFrustumCurrent = frame.viewportCullingRequested;
  frame.compactionResidencyRevision = ++meshletResidencyRevision_;
  invalidateDrawCompactionOutputs(visibilityMaskReadyForDrawCompaction());
}

void BimManager::ensureDrawCompactionCapacity(BimDrawCompactionSlot slotId,
                                              size_t inputDrawCount,
                                              size_t outputCapacity) {
  if (inputDrawCount == 0u || outputCapacity == 0u) {
    return;
  }
  BimDrawCompactionSlotResources &slot =
      visibilityFrame().draws[drawCompactionSlotIndex(slotId)];
  const size_t clampedInputCount =
      std::min(inputDrawCount,
               static_cast<size_t>(std::numeric_limits<uint32_t>::max()));
  const size_t clampedOutputCapacity =
      std::min(outputCapacity,
               static_cast<size_t>(std::numeric_limits<uint32_t>::max()));
  const size_t requiredInputCapacity = std::max<size_t>(64u, clampedInputCount);
  const size_t requiredOutputCapacity =
      std::max<size_t>(64u, clampedOutputCapacity);
  const size_t currentInputCapacity =
      slot.stats.inputBufferBytes /
      sizeof(container::gpu::GpuDrawIndexedIndirectCommand);
  const size_t currentOutputCapacity =
      slot.stats.outputBufferBytes /
      sizeof(container::gpu::GpuDrawIndexedIndirectCommand);
  if (slot.inputBuffer.buffer != VK_NULL_HANDLE &&
      slot.indirectBuffer.buffer != VK_NULL_HANDLE &&
      slot.countBuffer.buffer != VK_NULL_HANDLE &&
      currentInputCapacity >= requiredInputCapacity &&
      currentOutputCapacity >= requiredOutputCapacity) {
    return;
  }

  destroyDrawCompactionBuffers(slot);

  slot.inputBuffer = allocationManager_.createBuffer(
      sizeof(container::gpu::GpuDrawIndexedIndirectCommand) *
          requiredInputCapacity,
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
          VMA_ALLOCATION_CREATE_MAPPED_BIT);
  slot.indirectBuffer = allocationManager_.createBuffer(
      sizeof(container::gpu::GpuDrawIndexedIndirectCommand) *
          requiredOutputCapacity,
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
          VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
  slot.countBuffer = allocationManager_.createBuffer(
      sizeof(uint32_t),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
          VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);

  slot.stats.gpuResident = slot.inputBuffer.buffer != VK_NULL_HANDLE &&
                           slot.indirectBuffer.buffer != VK_NULL_HANDLE &&
                           slot.countBuffer.buffer != VK_NULL_HANDLE;
  slot.stats.inputBufferBytes = static_cast<VkDeviceSize>(
      sizeof(container::gpu::GpuDrawIndexedIndirectCommand) *
      requiredInputCapacity);
  slot.stats.outputBufferBytes = static_cast<VkDeviceSize>(
      sizeof(container::gpu::GpuDrawIndexedIndirectCommand) *
      requiredOutputCapacity);
  slot.stats.countBufferBytes = sizeof(uint32_t);
  slot.stats.outputCapacity = requiredOutputCapacity;
  slot.stats.computeReady =
      drawCompactionSupported() &&
      drawCompactionPipeline_ != VK_NULL_HANDLE &&
      visibilityFrame().drawSets[drawCompactionSlotIndex(slotId)] !=
          VK_NULL_HANDLE;
  slot.stats.drawsValid = false;
  slot.descriptorsDirty = true;
  writeDrawCompactionDescriptorSet(slotId);
}

void BimManager::writeDrawCompactionDescriptorSet(
    BimDrawCompactionSlot slotId) {
  auto& frame = visibilityFrame();
  const size_t slotIndex = drawCompactionSlotIndex(slotId);
  BimDrawCompactionSlotResources &slot = frame.draws[slotIndex];
  if (frame.drawSets[slotIndex] == VK_NULL_HANDLE ||
      slot.inputBuffer.buffer == VK_NULL_HANDLE ||
      meshletResidencyBuffer_.buffer == VK_NULL_HANDLE ||
      slot.indirectBuffer.buffer == VK_NULL_HANDLE ||
      slot.countBuffer.buffer == VK_NULL_HANDLE ||
      frame.mask.buffer == VK_NULL_HANDLE ||
      slot.stats.inputBufferBytes == 0u ||
      meshletResidencyStats_.residencyBufferBytes == 0u ||
      slot.stats.outputBufferBytes == 0u || slot.stats.countBufferBytes == 0u ||
      visibilityFilterStats_.visibilityMaskBufferBytes == 0u) {
    slot.descriptorsDirty = true;
    slot.dispatchPending = false;
    slot.stats.dispatchPending = false;
    return;
  }

  const std::array<VkDescriptorBufferInfo, 5> bufferInfos{{
      {slot.inputBuffer.buffer, 0, slot.stats.inputBufferBytes},
      {meshletResidencyBuffer_.buffer, 0,
       meshletResidencyStats_.residencyBufferBytes},
      {slot.indirectBuffer.buffer, 0, slot.stats.outputBufferBytes},
      {slot.countBuffer.buffer, 0, slot.stats.countBufferBytes},
      {frame.mask.buffer, 0,
       visibilityFilterStats_.visibilityMaskBufferBytes},
  }};
  std::array<VkWriteDescriptorSet, 5> writes{};
  for (uint32_t binding = 0; binding < writes.size(); ++binding) {
    writes[binding].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[binding].dstSet = frame.drawSets[slotIndex];
    writes[binding].dstBinding = binding;
    writes[binding].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[binding].descriptorCount = 1;
    writes[binding].pBufferInfo = &bufferInfos[binding];
  }
  vkUpdateDescriptorSets(device_->device(),
                         static_cast<uint32_t>(writes.size()), writes.data(), 0,
                         nullptr);
  slot.descriptorsDirty = false;
  slot.stats.computeReady =
      drawCompactionSupported() && drawCompactionPipeline_ != VK_NULL_HANDLE;
  slot.dispatchPending =
      slot.stats.computeReady && slot.stats.inputDrawCount > 0u &&
      !slot.stats.drawsValid && visibilityMaskReadyForDrawCompaction();
  slot.stats.dispatchPending = slot.dispatchPending;
}

BimFrameMeshDrawLists BimManager::renderGeometryLods(
    const BimFrameMeshDrawLists &source, uint32_t imageIndex,
    const geometry::GeometryLodView &view, float pixelLimit,
    uint32_t selectedObjectIndex) {
  if (imageIndex >= visibilityFrames_.size()) {
    selectedGeometryLods_.clear();
    return source;
  }
  auto &frame = visibilityFrames_[imageIndex];
  frame.hasCoarseGeometryLods = false;
  if (geometryLodRanges_.empty() || !(pixelLimit > 0.0f)) {
    selectedGeometryLods_.clear();
    return source;
  }

  selectedGeometryLods_.resize(objectLodMetadata_.size());
  const auto selectedMetadata = metadataForObject(selectedObjectIndex);
  bool selectionChanged = false;
  for (const auto &object : objectLodMetadata_) {
    if (object.geometryKind != BimGeometryKind::Mesh) {
      continue;
    }
    const auto levels = geometryLodRanges_.find(object.meshId);
    if (levels == geometryLodRanges_.end()) {
      continue;
    }
    uint32_t &selectedLevel = selectedGeometryLods_[object.objectIndex];
    const auto &objectMetadata = elementMetadata_[object.objectIndex];
    const auto &objectData = objectData_[object.objectIndex];
    const bool selectedProduct = selectedMetadata &&
        selectedMetadata->productIdentityId == objectMetadata.productIdentityId;
    const auto bounds = runtimeObjectTransforms_.boundsForObject(
        object.objectIndex, objectMetadata.bounds, temporalRootTranslation_);
    const uint32_t nextLevel = selectedProduct || !bounds.valid
        ? 0u
        : geometry::selectGeometryLod(
              levels->second, view, glm::vec4(bounds.center, bounds.radius),
              objectData.model, pixelLimit, selectedLevel);
    selectionChanged |= selectedLevel != nextLevel;
    selectedLevel = nextLevel;
    frame.hasCoarseGeometryLods |= selectedLevel > 0u;
  }
  if (selectionChanged) {
    ++geometryLodSelectionRevision_;
  }
  if (!frame.hasCoarseGeometryLods) {
    return source;
  }

  auto &draws = frame.geometryLodDraws;
  const auto remap = [&](const std::vector<DrawCommand> *commands,
                         std::vector<DrawCommand> &output, bool allowMerge)
      -> const std::vector<DrawCommand> * {
    if (commands == nullptr || commands->empty()) {
      return commands;
    }
    output.clear();
    output.reserve(commands->size());
    for (const DrawCommand &command : *commands) {
      const uint32_t instanceCount = std::max(command.instanceCount, 1u);
      for (uint32_t instance = 0; instance < instanceCount; ++instance) {
        const uint32_t objectIndex = command.objectIndex + instance;
        uint32_t firstIndex = command.firstIndex;
        uint32_t indexCount = command.indexCount;
        if (objectIndex < selectedGeometryLods_.size() &&
            selectedGeometryLods_[objectIndex] > 0u) {
          const auto &base = objectDrawCommands_[objectDrawCommandOffsets_[objectIndex]];
          if (base.firstIndex == firstIndex && base.indexCount == indexCount) {
            const auto &object = objectLodMetadata_[objectIndex];
            const auto &levels = geometryLodRanges_.at(object.meshId);
            const auto &range = levels[selectedGeometryLods_[objectIndex] - 1u];
            firstIndex = range.firstIndex;
            indexCount = range.indexCount;
          }
        }
        appendDrawCommand(output, objectIndex, firstIndex, indexCount, allowMerge);
      }
    }
    return &output;
  };

  return {
      .opaqueDrawCommands = remap(source.opaqueDrawCommands, draws.opaqueDrawCommands, false),
      .opaqueSingleSidedDrawCommands = remap(source.opaqueSingleSidedDrawCommands,
                                            draws.opaqueSingleSidedDrawCommands, true),
      .opaqueWindingFlippedDrawCommands = remap(source.opaqueWindingFlippedDrawCommands,
                                               draws.opaqueWindingFlippedDrawCommands, true),
      .opaqueDoubleSidedDrawCommands = remap(source.opaqueDoubleSidedDrawCommands,
                                            draws.opaqueDoubleSidedDrawCommands, true),
      .transparentDrawCommands = remap(source.transparentDrawCommands,
                                       draws.transparentDrawCommands, false),
      .transparentSingleSidedDrawCommands = remap(source.transparentSingleSidedDrawCommands,
                                                 draws.transparentSingleSidedDrawCommands, false),
      .transparentWindingFlippedDrawCommands = remap(source.transparentWindingFlippedDrawCommands,
                                                    draws.transparentWindingFlippedDrawCommands, false),
      .transparentDoubleSidedDrawCommands = remap(source.transparentDoubleSidedDrawCommands,
                                                 draws.transparentDoubleSidedDrawCommands, false),
      .sourceRevision = geometryLodSelectionRevision_,
  };
}

bool BimManager::hasCoarseGeometryLodSelections(uint32_t imageIndex) const noexcept {
  return imageIndex < visibilityFrames_.size() &&
         visibilityFrames_[imageIndex].hasCoarseGeometryLods;
}

std::optional<BimGeometryLodDrawInfo>
BimManager::geometryLodDrawInfo(uint32_t objectIndex) const {
  if (objectIndex >= objectLodMetadata_.size() ||
      objectLodMetadata_[objectIndex].geometryKind != BimGeometryKind::Mesh) {
    return std::nullopt;
  }
  const auto &base = objectDrawCommands_[objectDrawCommandOffsets_[objectIndex]];
  BimGeometryLodDrawInfo info{.levelCount = 1u,
                             .sourceFirstIndex = base.firstIndex,
                             .sourceIndexCount = base.indexCount,
                             .firstIndex = base.firstIndex,
                             .indexCount = base.indexCount};
  const auto levels = geometryLodRanges_.find(objectLodMetadata_[objectIndex].meshId);
  if (levels != geometryLodRanges_.end()) {
    info.levelCount += static_cast<uint32_t>(levels->second.size());
    if (objectIndex < selectedGeometryLods_.size()) {
      info.level = selectedGeometryLods_[objectIndex];
    }
    if (info.level > 0u) {
      const auto &range = levels->second[info.level - 1u];
      info.firstIndex = range.firstIndex;
      info.indexCount = range.indexCount;
    }
  }
  return info;
}

BimGeometryLodStats BimManager::geometryLodStats(const BimDrawFilter &filter) {
  BimGeometryLodStats stats{};
  const VkDeviceSize sourceBytes = indices().size_bytes();
  if (indexSlice_.size > sourceBytes) {
    stats.extraIndexBytes = indexSlice_.size - sourceBytes;
  }
  stats.opaqueCompactionReady = filter.active() && !filter.requiresCpuFiltering() &&
      (drawCompactionReady(BimDrawCompactionSlot::OpaqueSingleSided) ||
       drawCompactionReady(BimDrawCompactionSlot::OpaqueWindingFlipped) ||
       drawCompactionReady(BimDrawCompactionSlot::OpaqueDoubleSided));
  stats.viewportFrustumReady = viewportFrustumReady(visibilityImage_);
  stats.viewportOcclusionReady = viewportOcclusionReady(visibilityImage_);
  const auto *filtered = filter.active() ? &filteredDrawLists(filter) : nullptr;
  const auto accumulate = [this, &stats](std::span<const DrawCommand> commands) {
    for (const auto &command : commands) {
      const uint32_t instanceCount = std::max(command.instanceCount, 1u);
      for (uint32_t instance = 0; instance < instanceCount; ++instance) {
        const auto info = geometryLodDrawInfo(command.objectIndex + instance);
        uint32_t level = 0u;
        uint32_t indexCount = command.indexCount;
        if (info && info->sourceFirstIndex == command.firstIndex &&
            info->sourceIndexCount == command.indexCount) {
          if (stats.levels.size() < info->levelCount) {
            stats.levels.resize(info->levelCount);
          }
          level = info->level;
          indexCount = info->indexCount;
        }
        stats.baseTriangles += command.indexCount / 3u;
        stats.triangles += indexCount / 3u;
        ++stats.levels[level];
      }
    }
  };
  accumulate(filtered ? filtered->opaqueDrawCommands : opaqueDrawCommands_);
  accumulate(filtered ? filtered->transparentDrawCommands : transparentDrawCommands_);
  return stats;
}

void BimManager::prepareDrawCompaction(
    BimDrawCompactionSlot slotId, const std::vector<DrawCommand> &commands,
    bool dynamicSource) {
  BimDrawCompactionSlotResources &slot =
      visibilityFrame().draws[drawCompactionSlotIndex(slotId)];
  if (!drawCompactionSupported() || commands.empty() ||
      meshletResidencyBuffer_.buffer == VK_NULL_HANDLE ||
      meshletResidencyStats_.objectCount == 0u) {
    slot.stats.drawsValid = false;
    slot.stats.inputDrawCount = 0u;
    slot.stats.computeReady = false;
    slot.inputSourceData = nullptr;
    slot.inputSourceSize = 0u;
    slot.inputSourceRevision = 0u;
    slot.dispatchPending = false;
    slot.stats.dispatchPending = false;
    return;
  }

  const bool sourceUnchanged =
      !dynamicSource && slot.inputSourceData == commands.data() &&
      slot.inputSourceSize == commands.size() &&
      slot.inputSourceRevision == geometryRevision_ &&
      slot.stats.inputDrawCount == commands.size() &&
      slot.inputBuffer.buffer != VK_NULL_HANDLE &&
      slot.stats.inputBufferBytes >=
          sizeof(container::gpu::GpuDrawIndexedIndirectCommand) *
              commands.size();
  if (sourceUnchanged) {
    if (slot.descriptorsDirty) {
      writeDrawCompactionDescriptorSet(slotId);
    }
    // Static draw streams keep their uploaded GPU input. Residency or filter
    // changes invalidate only the compacted output, which is cheap to rebuild.
    if (!slot.stats.drawsValid && visibilityMaskReadyForDrawCompaction()) {
      slot.dispatchPending = slot.stats.computeReady &&
                             slot.stats.inputDrawCount > 0u &&
                             slot.stats.outputCapacity > 0u;
      slot.stats.dispatchPending = slot.dispatchPending;
    }
    return;
  }

  slot.stats.drawsValid = false;
  slot.stats.inputDrawCount = 0u;
  slot.dispatchPending = false;
  slot.stats.dispatchPending = false;

  const size_t outputCapacity = bimDrawCompactionOutputCapacity(commands);
  if (outputCapacity == 0u) {
    return;
  }

  ensureDrawCompactionCapacity(slotId, commands.size(), outputCapacity);
  if (!slot.stats.gpuResident || slot.inputBuffer.buffer == VK_NULL_HANDLE) {
    return;
  }

  slot.inputSourceData = commands.data();
  slot.inputSourceSize = commands.size();
  slot.inputSourceRevision = geometryRevision_;
  const uint32_t inputDrawCount = static_cast<uint32_t>(std::min<size_t>(
      commands.size(),
      slot.stats.inputBufferBytes /
          sizeof(container::gpu::GpuDrawIndexedIndirectCommand)));
  slot.uploadScratch.resize(inputDrawCount);
  for (uint32_t index = 0; index < inputDrawCount; ++index) {
    const DrawCommand &command = commands[index];
    container::gpu::GpuDrawIndexedIndirectCommand gpuCommand{};
    gpuCommand.indexCount = command.indexCount;
    gpuCommand.instanceCount = std::max(command.instanceCount, 1u);
    gpuCommand.firstIndex = command.firstIndex;
    gpuCommand.vertexOffset = 0;
    gpuCommand.firstInstance = command.objectIndex;
    slot.uploadScratch[index] = gpuCommand;
  }

  scene_buffer::writeToBuffer(
      allocationManager_, slot.inputBuffer, slot.uploadScratch.data(),
      sizeof(container::gpu::GpuDrawIndexedIndirectCommand) * inputDrawCount);

  slot.stats.inputDrawCount = inputDrawCount;
  slot.stats.outputCapacity =
      std::max(slot.stats.outputCapacity, outputCapacity);
  if (slot.descriptorsDirty) {
    writeDrawCompactionDescriptorSet(slotId);
  }
  slot.dispatchPending = slot.stats.computeReady && !slot.descriptorsDirty &&
                         visibilityMaskReadyForDrawCompaction();
  slot.stats.dispatchPending = slot.dispatchPending;
}

void BimManager::prepareDrawCompaction(
    const std::vector<DrawCommand> &commands) {
  prepareDrawCompaction(BimDrawCompactionSlot::OpaqueSingleSided, commands);
}

void BimManager::recordDrawCompactionUpdate(VkCommandBuffer cmd) {
  recordDrawCompactionUpdate(cmd, false);
}

void BimManager::recordDrawCompactionUpdate(VkCommandBuffer cmd, bool viewportOcclusion) {
  auto& frame = visibilityFrame();
  if (frame.compactionResidencyRevision != meshletResidencyRevision_) {
    invalidateDrawCompactionOutputs(visibilityMaskReadyForDrawCompaction());
    frame.compactionResidencyRevision = meshletResidencyRevision_;
  }
  if (!drawCompactionSupported() || cmd == VK_NULL_HANDLE ||
      drawCompactionPipeline_ == VK_NULL_HANDLE ||
      drawCompactionPipelineLayout_ == VK_NULL_HANDLE ||
      meshletResidencyStats_.objectCount == 0u ||
      !visibilityMaskReadyForDrawCompaction()) {
    return;
  }

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                    drawCompactionPipeline_);
  for (size_t index = 0; index < frame.draws.size(); ++index) {
    BimDrawCompactionSlotResources &slot = frame.draws[index];
    const BimDrawCompactionSlot slotId =
        static_cast<BimDrawCompactionSlot>(index);
    const bool viewport = isBimViewportCompactionSlot(slotId);
    if ((viewportOcclusion && !viewport) || (viewport && !frame.viewportFrustumCurrent)) {
      continue;
    }
    if (slot.stats.inputDrawCount == 0u || slot.stats.outputCapacity == 0u ||
        frame.drawSets[index] == VK_NULL_HANDLE) {
      continue;
    }
    if (slot.descriptorsDirty) {
      writeDrawCompactionDescriptorSet(slotId);
    }
    if (slot.descriptorsDirty || (!slot.dispatchPending && !viewportOcclusion)) {
      continue;
    }

    vkCmdFillBuffer(cmd, slot.countBuffer.buffer, 0, sizeof(uint32_t), 0);

    VkMemoryBarrier fillBarrier{};
    fillBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    fillBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    fillBarrier.dstAccessMask =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                         &fillBarrier, 0, nullptr, 0, nullptr);

    BimDrawCompactionPushConstants pushConstants{};
    pushConstants.inputDrawCount = static_cast<uint32_t>(std::min<size_t>(
        slot.stats.inputDrawCount, std::numeric_limits<uint32_t>::max()));
    pushConstants.outputCapacity = static_cast<uint32_t>(std::min<size_t>(
        slot.stats.outputCapacity, std::numeric_limits<uint32_t>::max()));
    pushConstants.objectCount = static_cast<uint32_t>(
        std::min<size_t>(meshletResidencyStats_.objectCount,
                         std::numeric_limits<uint32_t>::max()));
    pushConstants.flags = !viewport ? 0u : viewportOcclusion
        ? kBimResidencyVisibleAfterHiZ : kBimResidencyInViewportFrustum;

    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                            drawCompactionPipelineLayout_, 0, 1,
                            &frame.drawSets[index], 0, nullptr);
    vkCmdPushConstants(cmd, drawCompactionPipelineLayout_,
                       VK_SHADER_STAGE_COMPUTE_BIT, 0,
                       sizeof(BimDrawCompactionPushConstants), &pushConstants);
    const uint32_t groupCount = (pushConstants.inputDrawCount + 63u) / 64u;
    vkCmdDispatch(cmd, groupCount, 1, 1);

    VkMemoryBarrier drawBarrier{};
    drawBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    drawBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    drawBarrier.dstAccessMask =
        VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 1, &drawBarrier, 0, nullptr, 0, nullptr);

    slot.dispatchPending = false;
    slot.stats.dispatchPending = false;
    slot.stats.drawsValid = true;
  }
}

void BimManager::recordViewportOcclusionCull(
    VkCommandBuffer cmd, uint32_t imageIndex, VkImageView depthPyramid) {
  if (cmd == VK_NULL_HANDLE || imageIndex != visibilityImage_ ||
      depthPyramid == VK_NULL_HANDLE || viewportOcclusionPipeline_ == VK_NULL_HANDLE ||
      !viewportFrustumReady(imageIndex)) {
    return;
  }
  auto &frame = visibilityFrame();
  const std::array<VkDescriptorBufferInfo, 3> buffers{{
      {frame.camera, 0, frame.cameraBytes},
      {frame.objects, 0, frame.objectBytes},
      {meshletResidencyBuffer_.buffer, 0, meshletResidencyStats_.residencyBufferBytes},
  }};
  const VkDescriptorImageInfo depthInfo{
      .imageView = depthPyramid,
      .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  const VkDescriptorSet set = frame.viewportOcclusionSet;
  const std::array<VkWriteDescriptorSet, 4> writes{{
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
       .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
       .pBufferInfo = &buffers[0]},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
       .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
       .pBufferInfo = &buffers[1]},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
       .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
       .pBufferInfo = &buffers[2]},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
       .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
       .pImageInfo = &depthInfo},
  }};
  vkUpdateDescriptorSets(device_->device(), static_cast<uint32_t>(writes.size()),
                         writes.data(), 0, nullptr);

  // Depth and motion-vector passes already consumed the camera-frustum indirect
  // streams. Retire their reads before the viewport compactor reuses those buffers.
  const VkMemoryBarrier2 reuseBarrier{
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
                       VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT |
                       VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
  const VkDependencyInfo before{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1, .pMemoryBarriers = &reuseBarrier};
  vkCmdPipelineBarrier2(cmd, &before);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, viewportOcclusionPipeline_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                         viewportOcclusionPipelineLayout_, 0, 1, &set, 0, nullptr);
  const uint32_t objectCount = static_cast<uint32_t>(meshletResidencyStats_.objectCount);
  vkCmdPushConstants(cmd, viewportOcclusionPipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT,
                     0, sizeof(objectCount), &objectCount);
  vkCmdDispatch(cmd, (objectCount + 63u) / 64u, 1, 1);

  const VkMemoryBarrier2 maskBarrier{
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
  const VkDependencyInfo after{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1, .pMemoryBarriers = &maskBarrier};
  vkCmdPipelineBarrier2(cmd, &after);
  recordDrawCompactionUpdate(cmd, true);
  frame.viewportOcclusionCurrent = true;
}

const BimDrawCompactionStats &
BimManager::drawCompactionStats(BimDrawCompactionSlot slot) const {
  return visibilityFrame().draws[drawCompactionSlotIndex(slot)].stats;
}

bool BimManager::drawCompactionReady(BimDrawCompactionSlot slotId) const {
  return drawCompactionReady(slotId, visibilityImage_);
}

bool BimManager::drawCompactionReady(BimDrawCompactionSlot slotId, uint32_t imageIndex) const {
  if (!drawCompactionSupported() || !visibilityMaskReadyForDrawCompaction(imageIndex)) return false;
  const auto& frame = visibilityFrames_[imageIndex];
  const size_t slotIndex = drawCompactionSlotIndex(slotId);
  const BimDrawCompactionSlotResources &slot = frame.draws[slotIndex];
  return (!isBimViewportCompactionSlot(slotId) || frame.viewportFrustumCurrent) &&
         frame.compactionResidencyRevision == meshletResidencyRevision_ && slot.stats.drawsValid &&
         slot.indirectBuffer.buffer != VK_NULL_HANDLE &&
         slot.countBuffer.buffer != VK_NULL_HANDLE;
}

void BimManager::drawCompacted(BimDrawCompactionSlot slotId,
                               VkCommandBuffer cmd) const {
  drawCompacted(slotId, cmd, visibilityImage_);
}

void BimManager::drawCompacted(BimDrawCompactionSlot slotId, VkCommandBuffer cmd, uint32_t imageIndex) const {
  const size_t slotIndex = drawCompactionSlotIndex(slotId);
  if (cmd == VK_NULL_HANDLE || !drawCompactionReady(slotId, imageIndex)) {
    return;
  }
  const auto& slot = visibilityFrames_[imageIndex].draws[slotIndex];
  const uint32_t maxDrawCount = static_cast<uint32_t>(std::min<size_t>(
      slot.stats.outputCapacity, std::numeric_limits<uint32_t>::max()));
  if (maxDrawCount == 0u) {
    return;
  }
  vkCmdDrawIndexedIndirectCount(
      cmd, slot.indirectBuffer.buffer, 0, slot.countBuffer.buffer, 0,
      maxDrawCount, sizeof(container::gpu::GpuDrawIndexedIndirectCommand));
}

void BimManager::drawCompactedOpaqueSingleSided(VkCommandBuffer cmd) const {
  drawCompacted(BimDrawCompactionSlot::OpaqueSingleSided, cmd);
}

void BimManager::uploadVisibilityFilterBuffers() {
  destroyVisibilityFilterBuffers();
  if (elementMetadata_.empty()) {
    return;
  }

  visibilityFilterMetadata_.reserve(elementMetadata_.size());
  for (const BimElementMetadataView &metadata : elementMetadata_) {
    visibilityFilterMetadata_.push_back(
        metadataCatalog_->visibilityGpuMetadata(metadata));
  }

  auto asBytes = [](const auto &values) {
    return std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(values.data()),
        sizeof(typename std::decay_t<decltype(values)>::value_type) *
            values.size());
  };

  visibilityFilterMetadataBuffer_ = allocationManager_.uploadBuffer(
      asBytes(visibilityFilterMetadata_), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  const std::vector<uint32_t> mask(elementMetadata_.size(), 1u);
  for (auto& frame : visibilityFrames_) {
    frame.mask = allocationManager_.uploadBuffer(
        asBytes(mask), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    frame.maskAllVisible = true;
    frame.maskCurrent = !visibilityFilterHasActiveMask(visibilityFilterSettings_);
    frame.maskRevision = visibilityFilterRevision_;
    for (auto& slot : frame.draws) slot.descriptorsDirty = true;
  }
  visibilityFilterStats_.gpuResident = visibilityFilterMetadataBuffer_.buffer != VK_NULL_HANDLE;
  visibilityFilterStats_.objectCount = visibilityFilterMetadata_.size();
  visibilityFilterStats_.metadataBufferBytes = sizeof(BimVisibilityGpuObjectMetadata) * visibilityFilterMetadata_.size();
  visibilityFilterStats_.visibilityMaskBufferBytes = sizeof(uint32_t) * mask.size();
  visibilityFilterStats_.computeReady = visibilityFilterPipeline_ != VK_NULL_HANDLE;
}

void BimManager::uploadMeshletResidencyBuffers() {
  destroyMeshletResidencyBuffers();
  if (meshletClusters_.empty() || objectLodMetadata_.empty()) {
    return;
  }

  std::vector<BimMeshletGpuCluster> gpuClusters;
  gpuClusters.reserve(meshletClusters_.size());
  for (const BimMeshletClusterMetadata &cluster : meshletClusters_) {
    BimMeshletGpuCluster gpuCluster{};
    gpuCluster.drawRange = {
        cluster.meshId,
        cluster.firstIndex,
        cluster.indexCount,
        cluster.triangleCount,
    };
    gpuCluster.lodInfo = {
        cluster.lodLevel,
        cluster.estimated ? 1u : 0u,
        0u,
        0u,
    };
    gpuCluster.boundsCenterRadius =
        glm::vec4(cluster.boundsCenter, cluster.boundsRadius);
    gpuClusters.push_back(gpuCluster);
  }

  std::vector<BimMeshletGpuObjectLod> gpuObjectLods;
  std::vector<BimMeshletResidencyEntry> residencyEntries;
  gpuObjectLods.reserve(objectLodMetadata_.size());
  residencyEntries.reserve(objectLodMetadata_.size());

  size_t residentObjectCount = 0;
  size_t residentClusterCount = 0;
  for (const BimObjectLodStreamingMetadata &lod : objectLodMetadata_) {
    BimMeshletGpuObjectLod gpuObject{};
    gpuObject.objectInfo = {
        lod.objectIndex,
        lod.sourceElementIndex,
        lod.meshId,
        static_cast<uint32_t>(lod.geometryKind),
    };
    gpuObject.clusterInfo = {
        lod.firstCluster,
        lod.clusterCount,
        lod.maxLodLevel,
        lod.estimatedClusters ? 1u : 0u,
    };
    gpuObjectLods.push_back(gpuObject);

    BimMeshletResidencyEntry residency{};
    residency.flags = lod.clusterCount > 0u ? 1u : 0u;
    residency.selectedLod = 0u;
    residency.firstCluster = lod.firstCluster;
    residency.clusterCount = lod.clusterCount;
    residencyEntries.push_back(residency);

    if (lod.clusterCount > 0u) {
      ++residentObjectCount;
      residentClusterCount += lod.clusterCount;
    }
  }

  auto asBytes = [](const auto &values) {
    return std::span<const std::byte>(
        reinterpret_cast<const std::byte *>(values.data()),
        sizeof(typename std::decay_t<decltype(values)>::value_type) *
            values.size());
  };

  meshletClusterBuffer_ = allocationManager_.uploadBuffer(
      asBytes(gpuClusters), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  meshletObjectLodBuffer_ = allocationManager_.uploadBuffer(
      asBytes(gpuObjectLods), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  meshletResidencyBuffer_ = allocationManager_.uploadBuffer(
      asBytes(residencyEntries),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);

  meshletResidencyStats_.gpuResident =
      meshletClusterBuffer_.buffer != VK_NULL_HANDLE &&
      meshletObjectLodBuffer_.buffer != VK_NULL_HANDLE &&
      meshletResidencyBuffer_.buffer != VK_NULL_HANDLE;
  meshletResidencyStats_.objectCount = objectLodMetadata_.size();
  meshletResidencyStats_.clusterCount = meshletClusters_.size();
  meshletResidencyStats_.residentObjectCount = residentObjectCount;
  meshletResidencyStats_.residentClusterCount = residentClusterCount;
  meshletResidencyStats_.clusterBufferBytes = static_cast<VkDeviceSize>(
      sizeof(BimMeshletGpuCluster) * gpuClusters.size());
  meshletResidencyStats_.objectLodBufferBytes = static_cast<VkDeviceSize>(
      sizeof(BimMeshletGpuObjectLod) * gpuObjectLods.size());
  meshletResidencyStats_.residencyBufferBytes = static_cast<VkDeviceSize>(
      sizeof(BimMeshletResidencyEntry) * residencyEntries.size());
  meshletResidencyStats_.computeReady = meshletResidencyPipeline_ != VK_NULL_HANDLE;
  meshletResidencyDispatchPending_ = meshletResidencyStats_.computeReady;
  for (auto& frame : visibilityFrames_) frame.residencyDescriptorsDirty = true;
}

std::vector<uint32_t> BimManager::changedTransformObjects(
    std::span<const container::gpu::ObjectTransformUpdate> updates) const {
  std::vector<uint32_t> changed;
  changed.reserve(updates.size());
  for (const auto &update : updates)
    if (update.objectIndex < objectData_.size() &&
        update.model != objectData_[update.objectIndex].model)
      changed.push_back(update.objectIndex);
  return changed;
}

void BimManager::validateObjectTransforms(
    std::span<const container::gpu::ObjectTransformUpdate> updates) const {
  runtimeObjectTransforms_.validate(objectData_, elementMetadata_, updates,
                                    temporalRootTranslation_);
}

bool BimManager::setObjectTransforms(
    std::span<const container::gpu::ObjectTransformUpdate> updates) {
  const auto changed = changedTransformObjects(updates);
  if (!changed.empty() && objectRowRevisions_.size() != objectData_.size())
    throw std::runtime_error("BIM object buffer is not ready for transform publication");
  if (!runtimeObjectTransforms_.apply(objectData_, elementMetadata_, updates,
                                      temporalRootTranslation_))
    return false;
  sectionClipCapCacheValid_ = false;
  ++transformRevision_;
  ++objectDataRevision_;
  for (const auto index : changed) objectRowRevisions_[index] = objectDataRevision_;
  return true;
}

void BimManager::setRootTranslation(glm::vec3 translation) {
  if (!isFiniteVec3(translation))
    throw std::invalid_argument("BIM root translation must be finite");
  const glm::vec3 delta = translation - temporalRootTranslation_;
  if (delta == glm::vec3(0))
    return;
  if (!isFiniteVec3(delta))
    throw std::invalid_argument("BIM root translation delta must be finite");
  const auto translatedSceneBounds = statisticsCache_->sceneProviderBounds(translation);
  if (translatedSceneBounds.valid &&
      (!isFiniteVec3(translatedSceneBounds.min) || !isFiniteVec3(translatedSceneBounds.max)))
    throw std::invalid_argument("BIM root translation bounds exceed the supported range");
  // Check every object before changing overlays or the live publication.
  for (const auto &object : objectData_) {
    if (!isFiniteVec3(glm::vec3(object.model[3]) + delta) ||
        !isFiniteVec3(glm::vec3(object.boundingSphere) + delta))
      throw std::invalid_argument("BIM root translation exceeds the supported range");
  }
  runtimeObjectTransforms_.translate(delta);
  for (auto &object : objectData_) {
    object.model[3] += glm::vec4(delta, 0);
    object.boundingSphere += glm::vec4(delta, 0);
  }
  temporalRootTranslation_ = translation;
  sectionClipCapCacheValid_ = false;
  ++transformRevision_;
  fullObjectRevision_ = ++objectDataRevision_;
}

void BimManager::resizeObjectFrames(uint32_t imageCount) {
  if (imageCount == 0)
    throw std::invalid_argument("BIM object snapshots need a graphics image");
  if (objectData_.empty()) {
    if (visibilityDescriptorPool_) resizeVisibilityFrames(imageCount);
    objectFrameCount_ = imageCount;
    return;
  }
  if (objectBuffers_.size() == imageCount && objectBufferCapacity_ >= objectData_.size())
    return;

  std::vector<container::gpu::AllocatedBuffer> buffers(imageCount);
  std::vector<ObjectSnapshot> snapshots(imageCount);
  std::vector<uint64_t> rowRevisions(objectData_.size());
  try {
    for (auto& buffer : buffers) {
      size_t capacity = 0;
      scene_buffer::ensureObjectBufferCapacity(allocationManager_, buffer, capacity, objectData_.size());
      scene_buffer::writeToBuffer(allocationManager_, buffer,
          objectData_.data(), sizeof(container::gpu::ObjectData) * objectData_.size());
    }
    if (visibilityDescriptorPool_) resizeVisibilityFrames(imageCount);
  } catch (...) {
    for (auto& buffer : buffers) allocationManager_.destroyBuffer(buffer);
    throw;
  }

  for (auto& snapshot : snapshots) snapshot.revision = objectDataRevision_;
  objectBuffers_.swap(buffers);
  objectSnapshots_.swap(snapshots);
  objectRowRevisions_.swap(rowRevisions);
  objectFrameCount_ = imageCount;
  objectBufferCapacity_ = objectData_.size();
  for (auto& buffer : buffers) allocationManager_.destroyBuffer(buffer);
}

void BimManager::uploadObjectFrame(uint32_t imageIndex,
    std::span<const container::gpu::ObjectData> temporalObjects) {
  if (imageIndex >= objectBuffers_.size() || objectData_.empty())
    throw std::out_of_range("BIM object snapshot image is out of range");
  if (!temporalObjects.empty() && temporalObjects.size() != objectData_.size())
    throw std::invalid_argument("BIM temporal snapshot must cover all objects");

  auto& snapshot = objectSnapshots_[imageIndex];
  const bool temporal = !temporalObjects.empty();
  if (!temporal && !snapshot.temporal && snapshot.revision == objectDataRevision_)
    return;

  const auto& buffer = objectBuffers_[imageIndex];
  auto* mapped = static_cast<std::byte*>(buffer.allocation_info.pMappedData);
  if (temporal || snapshot.temporal || snapshot.revision < fullObjectRevision_ || !mapped) {
    const auto objects = temporal ? temporalObjects : std::span<const container::gpu::ObjectData>(objectData_);
    scene_buffer::writeToBuffer(allocationManager_, buffer, objects.data(), objects.size_bytes());
  } else {
    // Physics edits typically change only a few product fragments. Flush the
    // contiguous records that changed since this image's last acquire.
    const auto allocator = allocationManager_.memoryManager()->allocator();
    constexpr size_t stride = sizeof(container::gpu::ObjectData);
    for (size_t begin = 0; begin < objectRowRevisions_.size();) {
      if (objectRowRevisions_[begin] <= snapshot.revision) {
        ++begin;
        continue;
      }
      size_t end = begin + 1;
      while (end < objectRowRevisions_.size() && objectRowRevisions_[end] > snapshot.revision) ++end;
      const auto offset = begin * stride;
      const auto bytes = (end - begin) * stride;
      std::memcpy(mapped + offset, objectData_.data() + begin, bytes);
      if (vmaFlushAllocation(allocator, buffer.allocation, offset, bytes) != VK_SUCCESS)
        throw std::runtime_error("Failed to flush BIM object transforms");
      begin = end;
    }
  }
  snapshot = {.revision = objectDataRevision_, .temporal = temporal};
}

} // namespace container::renderer
