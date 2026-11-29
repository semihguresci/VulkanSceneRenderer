#pragma once

#include <glm/vec3.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace container::renderer {

// One occurrence's unmodified source triangle after its world transform.
// Vertex IDs are source indices or explicit shared indices from the importer.
struct MeasurementSurfaceTriangle {
  uint32_t id{};
  std::array<uint32_t, 3> vertexIds{};
  std::array<glm::dvec3, 3> worldPositions{};
  // Runtime primitive/object within the selected occurrence. Resolve this to
  // authored identity before persisting a witness.
  uint32_t rawDrawIndex{std::numeric_limits<uint32_t>::max()};
};

// An exact selected triangle with this occurrence's canonical topology IDs,
// including any unambiguous seam repair. Edge i joins corners i and (i+1)%3.
struct MeasurementSelectedSurfaceFace {
  uint32_t id{};
  std::array<glm::dvec3, 3> worldPositions{};
  std::array<size_t, 3> vertexIds{};
  std::array<size_t, 3> edgeIds{};
};

struct MeasurementSurfaceBoundaryCorner {
  uint32_t face{};
  uint8_t corner{};
  uint8_t nextCorner{};
};

struct MeasurementSurfaceBoundaryLoops {
  std::vector<std::vector<MeasurementSurfaceBoundaryCorner>> loops;
  bool truncated{};
};

enum class MeasurementSurfacePickMode { Triangle, Patch, Shell };
enum class MeasurementSurfaceFilter { All, OpenOnly, ClosedOnly };

struct MeasurementSurfaceReport {
  size_t selectedFaces{};
  size_t selectedComponents{};
  size_t boundaryLoops{};
  size_t selectedOpenComponents{};
  size_t selectedClosedComponents{};
  size_t selectedNonManifoldComponents{};
  size_t sourceOpenComponents{};
  size_t sourceClosedComponents{};
  size_t sourceNonManifoldComponents{};
  std::vector<std::array<glm::dvec3, 2>> boundaryEdges;
  // Every touched source edge with more than two incident triangles.
  std::vector<std::array<glm::dvec3, 2>> nonManifoldEdges;
  // Triangle areas in squared renderer units. The projected sums are XY, XZ,
  // and YZ, counting each selected triangle even when projections overlap.
  double surfaceArea{};
  std::array<double, 3> projectedAreas{};
  // Closed, unbranched boundary loops in linear renderer units.
  std::vector<double> boundaryLoopLengths;
};

// Topology is local to one occurrence. Seam repair pairs only a unique pair of
// exact, oppositely directed boundary edges inside an indexed component. A
// closed component has two faces per edge; this does not certify solid validity.
class MeasurementSurfaceTopology {
public:
  explicit MeasurementSurfaceTopology(std::vector<MeasurementSurfaceTriangle> triangles);

  [[nodiscard]] const MeasurementSurfaceTriangle *triangle(uint32_t id) const;
  [[nodiscard]] std::vector<uint32_t> allFaceIds() const;

  // Filters describe the source component, even when picking just one face.
  // Patch and grow cross a two-face edge only within the world-space crease.
  // Pick, grow and shrink return sorted, unique source triangle IDs.
  [[nodiscard]] std::vector<uint32_t> pick(uint32_t seed, MeasurementSurfacePickMode mode,
                                           MeasurementSurfaceFilter filter,
                                           double creaseDegrees) const;
  [[nodiscard]] std::vector<uint32_t> grow(std::span<const uint32_t> faces,
                                           double creaseDegrees) const;
  [[nodiscard]] std::vector<uint32_t> shrink(std::span<const uint32_t> faces) const;
  [[nodiscard]] MeasurementSurfaceReport analyze(std::span<const uint32_t> faces) const;
  [[nodiscard]] std::vector<MeasurementSelectedSurfaceFace>
  selectedTopologyFaces(std::span<const uint32_t> faces) const;
  // Deterministic walks over complete unbranched boundaries of the selection.
  // Each sample gives the authored triangle's start and end corners of the
  // outgoing edge in walk order, which can reverse the triangle winding.
  // Loops omit the repeated closing vertex and reject any nonmanifold edge they touch.
  // When a limit is exceeded, the entire affected loop is omitted.
  [[nodiscard]] MeasurementSurfaceBoundaryLoops boundaryLoops(
      std::span<const uint32_t> faces, size_t maxLoops, size_t maxVerticesPerLoop) const;

private:
  enum class ComponentKind : uint8_t { Closed, Open, NonManifold };

  struct Edge {
    size_t firstFace{};
    size_t faceCount{};
    std::array<size_t, 2> vertices{};
    size_t corner{};
  };

  [[nodiscard]] std::optional<size_t> faceIndex(uint32_t id) const;
  [[nodiscard]] std::vector<size_t> faceIndices(std::span<const uint32_t> ids) const;
  [[nodiscard]] std::vector<uint32_t> faceIds(std::vector<size_t> indices) const;
  [[nodiscard]] std::span<const size_t> incidentFaces(const Edge &edge) const;
  [[nodiscard]] std::array<glm::dvec3, 2> worldSegment(const Edge &edge) const;
  [[nodiscard]] bool allowsCrease(size_t from, size_t to, double cosine) const;
  [[nodiscard]] static ComponentKind edgeComponentKind(size_t faceCount);

  std::vector<MeasurementSurfaceTriangle> triangles_;
  std::vector<glm::dvec3> normals_;
  std::vector<std::array<size_t, 3>> triangleEdges_;
  std::vector<Edge> edges_;
  std::vector<size_t> edgeFaces_;
  std::vector<size_t> sourceComponents_;
  std::vector<ComponentKind> sourceKinds_;
};

} // namespace container::renderer
