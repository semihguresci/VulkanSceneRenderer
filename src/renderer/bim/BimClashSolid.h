#pragma once

#include "Container/renderer/bim/BimHardClash.h"
#include "Container/renderer/bim/BimSolidBounds.h"

#include <manifold/manifold.h>
#if __has_include(<manifold/version.h>)
#include <manifold/version.h>
#if MANIFOLD_VERSION >= MANIFOLD_VERSION_NUMBER(3, 5, 4)
#define CONTAINER_MANIFOLD_EXECUTION_CONTEXT 1
#endif
#endif

#include <functional>

namespace container::renderer::detail {

struct BimClashSolid {
  uint32_t objectIndex;
  uint8_t groups;
  BimSolidBounds bounds;
  glm::dvec3 origin;
  manifold::Manifold mesh;
};

// The vcpkg baseline's Manifold 3.0 checks cancellation between operations.
// Newer Manifold builds can also observe the token during import and CSG.
class BimClashBooleanOperations {
public:
  explicit BimClashBooleanOperations([[maybe_unused]] std::stop_token stop)
#ifdef CONTAINER_MANIFOLD_EXECUTION_CONTEXT
      : cancel_(stop, [this] { context_.Cancel(); })
#endif
  {}

  manifold::Manifold FromMesh(const manifold::MeshGL64& mesh) {
#ifdef CONTAINER_MANIFOLD_EXECUTION_CONTEXT
    return context_.FromMeshGL(mesh);
#else
    return manifold::Manifold(mesh);
#endif
  }

  manifold::Manifold Intersection(const manifold::Manifold& left,
                                  const manifold::Manifold& right) {
    auto intersection = left ^ right;
#ifdef CONTAINER_MANIFOLD_EXECUTION_CONTEXT
    return intersection.WithContext(context_);
#else
    return intersection;
#endif
  }

private:
#ifdef CONTAINER_MANIFOLD_EXECUTION_CONTEXT
  manifold::ExecutionContext context_;
  std::stop_callback<std::function<void()>> cancel_;
#endif
};

struct BimClashIntersection {
  double volume{};
  glm::dvec3 position{};
};

std::string BuildBimClashSolid(const BimHardClashElement&, std::stop_token,
                              BimClashBooleanOperations&, BimClashSolid&);
std::optional<BimClashIntersection> IntersectBimClashSolids(const BimClashSolid&, const BimClashSolid&,
                                                          glm::dvec3 origin, BimClashBooleanOperations&);

}  // namespace container::renderer::detail
